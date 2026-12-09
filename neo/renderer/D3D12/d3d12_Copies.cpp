// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Copies.h"

idD3D12ScreenCopies::idD3D12ScreenCopies( idD3D12Submitter & submit, idD3D12Barriers & batch, idD3D12SceneTarget & target,
	idD3D12TextureStore & store, idD3D12InternalPasses & internalPasses, idD3D12DescriptorPool & rtvs ) : submitter( submit ),
																										  barriers( batch ),
																										  scene( target ),
																										  textures( store ),
																										  passes( internalPasses ),
																										  rtvPool( rtvs ) {
}

// Only the part of the box inside the scene is copied; it lands at its offset in the texture.
void idD3D12ScreenCopies::Color( textureHandle_t texture, int x, int y, int width, int height, bool hdr, std::optional<D3D12_RECT> gamma ) {
	const d3d12CopyColor_t color = hdr ? d3d12CopyColor_t::FLOAT_LINEAR
		: scene.OutputFloat()		   ? d3d12CopyColor_t::FLOAT_GAMMA
									   : d3d12CopyColor_t::BYTES;
	d3d12TextureSurface_t * target = textures.PrepareCopyTarget( texture, d3d12CopyKind_t::COLOR, width, height, color );
	if ( target == nullptr ) {
		return;
	}
	stats.color++;
	const int x0 = Max( x, 0 );
	const int y0 = Max( y, 0 );
	const int x1 = Min( x + width, scene.Width() );
	const int y1 = Min( y + height, scene.Height() );
	if ( x1 <= x0 || y1 <= y0 ) {
		return;
	}
	// the passes keep the resources and views they had here: a later copy of the frame may swap the target's surface
	ID3D12Resource * const targetResource = target->resource.Get();
	if ( hdr && gamma ) {
		idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvPool.Cpu( target->rtv );
		const renderRect_t viewport = { x0 - x, y0 - y, x1 - x0, y1 - y0 };
		const auto record = [this, sceneSrv = sceneColor.srv, rtv, viewport, x, y, encoded = *gamma] {
			passes.CopyDecodedScene( sceneSrv, rtv, viewport, x, y, encoded );
		};
		if ( graph == nullptr ) {
			const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
			barriers.Transition( *sceneColor.resource.Get(), sceneColor.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
			barriers.Transition( *targetResource, target->state, D3D12_RESOURCE_STATE_RENDER_TARGET );
			record();
			return;
		}
		D3D12_RecordPass( graph, groups, "copy decoded scene", d3d12GraphPass_t::RASTER,
			{ { Import( "SceneColor", sceneColor ), d3d12GraphAccess_t::SRV }, { Import( *target ), d3d12GraphAccess_t::RTV, 0 } }, record );
		return;
	}
	idD3D12SceneTarget::surface_t & source = scene.Color( hdr );
	const D3D12_BOX box = { static_cast<UINT>( x0 ), static_cast<UINT>( y0 ), 0, static_cast<UINT>( x1 ), static_cast<UINT>( y1 ), 1 };
	const auto record = [this, sourceResource = source.resource.Get(), targetResource, box, x, y] {
		barriers.Flush();
		D3D12_TEXTURE_COPY_LOCATION to = {};
		to.pResource = targetResource;
		to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		to.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION from = {};
		from.pResource = sourceResource;
		from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		from.SubresourceIndex = 0;
		submitter.List().CopyTextureRegion( &to, box.left - static_cast<UINT>( x ), box.top - static_cast<UINT>( y ), 0, &from, &box );
	};
	if ( graph == nullptr ) {
		const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
		barriers.Transition( *source.resource.Get(), source.state, D3D12_RESOURCE_STATE_COPY_SOURCE );
		barriers.Transition( *targetResource, target->state, D3D12_RESOURCE_STATE_COPY_DEST );
		record();
		return;
	}
	D3D12_RecordPass( graph, groups, "copy scene", d3d12GraphPass_t::COPY,
		{ { Import( hdr ? "SceneColor" : "Output", source ), d3d12GraphAccess_t::COPY_SOURCE }, { Import( *target ), d3d12GraphAccess_t::COPY_DEST } }, record );
}

// As the recorder's passes import it, so the frame keeps one node of it.
d3d12GraphResource_t idD3D12ScreenCopies::Import( const char * name, idD3D12SceneTarget::surface_t & surface ) {
	return graph->Import( name, { surface.resource.Get(), &surface.state, surface.srv, {}, {}, static_cast<uint32>( scene.Width() ), static_cast<uint32>( scene.Height() ) } );
}

void idD3D12ScreenCopies::Depth( textureHandle_t texture, int x, int y, int width, int height ) {
	d3d12TextureSurface_t * target = textures.PrepareCopyTarget( texture, d3d12CopyKind_t::DEPTH, width, height );
	if ( target == nullptr ) {
		return;
	}
	stats.depth++;
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvPool.Cpu( target->rtv );
	const auto record = [this, depthSrv = depth.srv, rtv, x, y, width, height] { passes.CopyDepth( depthSrv, rtv, x, y, width, height ); };
	if ( graph == nullptr ) {
		const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
		barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
		barriers.Transition( *target->resource.Get(), target->state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		record();
		return;
	}
	D3D12_RecordPass( graph, groups, "copy depth", d3d12GraphPass_t::RASTER,
		{ { Import( "Depth", depth ), d3d12GraphAccess_t::DEPTH_READ }, { Import( *target ), d3d12GraphAccess_t::RTV, 0 } }, record );
}

idD3D12ScreenCopies::stats_t idD3D12ScreenCopies::TakeStats() {
	const stats_t taken = stats;
	stats = {};
	return taken;
}
