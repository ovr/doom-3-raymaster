// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_Output.h"
#include "d3d12_ScreenFog.h"
#include "d3d12_StateMap.h"
#include "d3d12_Textures.h"

namespace {

// b1 of internal/screenFog.hlsl.
struct screenFogParms_t {
	float clipToWorld[4][4];
	float origin[4];
	float viewport[4];
	float texGen[4][4];
	float volume[4][4];
	float color[4];
	float preExposure;
	uint32 depthSrv;
	uint32 idSrv;
	uint32 image0Srv;
	uint32 image1Srv;
	uint32 image0Sampler;
	uint32 image1Sampler;
	uint32 blendLight;
};
static_assert( sizeof( screenFogParms_t ) == 272 );

[[nodiscard]] d3d12PassBlend_t PassBlend( screenFog_t::blend_t blend ) {
	switch ( blend ) {
		case screenFog_t::blend_t::ADD:
			return d3d12PassBlend_t::ADD;
		case screenFog_t::blend_t::MULTIPLY:
			return d3d12PassBlend_t::MULTIPLY;
		case screenFog_t::blend_t::ALPHA:
			break;
	}
	return d3d12PassBlend_t::OVER;
}

} // namespace

idD3D12ScreenFog::idD3D12ScreenFog( const idD3D12Device & owner, idD3D12InternalPasses & internalPasses, idD3D12TextureStore & textureStore ) : device( owner ),
																																				passes( internalPasses ),
																																				textures( textureStore ) {
}

bool idD3D12ScreenFog::Draw( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const screenFog_t & fog, const rtView_t & view,
	const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups ) {
	idD3D12SceneTarget::surface_t & color = scene.Color( true );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & ids = scene.GBuffer( idD3D12SceneTarget::GBUFFER_ID );
	const int x0 = Max( fog.rect.x, 0 );
	const int y0 = Max( fog.rect.y, 0 );
	const renderRect_t rect = { x0, y0, Min( fog.rect.x + fog.rect.width, scene.Width() ) - x0, Min( fog.rect.y + fog.rect.height, scene.Height() ) - y0 };
	const d3d12Texture_t * maps[2] = { textures.Find( fog.images[0] ), textures.Find( fog.images[1] ) };
	if ( device.IsLost() || !color.resource || !depth.resource || !ids.resource || rect.width <= 0 || rect.height <= 0
		|| maps[0] == nullptr || maps[1] == nullptr || maps[0]->kind != textureKind_t::TEX_2D || maps[1]->kind != textureKind_t::TEX_2D ) {
		return false;
	}
	idComPtr<ID3D12PipelineState> & pso = pipelines[static_cast<size_t>( fog.blend )];
	if ( !pso ) {
		pso = passes.CreatePipeline( passes.Stage( "internal_screenFog" ).code, d3d12TargetId_t::HDR_FORMAT,
			static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"doom3 screen fog", PassBlend( fog.blend ) );
	}
	if ( !pso ) {
		return false;
	}

	screenFogParms_t base = {};
	memcpy( base.clipToWorld, view.clipToWorld, sizeof( base.clipToWorld ) );
	base.origin[0] = view.origin[0];
	base.origin[1] = view.origin[1];
	base.origin[2] = view.origin[2];
	base.viewport[0] = static_cast<float>( viewport.x );
	base.viewport[1] = static_cast<float>( viewport.y );
	base.viewport[2] = static_cast<float>( viewport.width );
	base.viewport[3] = static_cast<float>( viewport.height );
	memcpy( base.texGen, fog.texGen, sizeof( base.texGen ) );
	memcpy( base.volume, fog.volume, sizeof( base.volume ) );
	memcpy( base.color, fog.color, sizeof( base.color ) );
	base.preExposure = preExposure;
	base.image0Srv = textures.SampledView( fog.images[0], textureKind_t::TEX_2D ).index;
	base.image1Srv = textures.SampledView( fog.images[1], textureKind_t::TEX_2D ).index;
	base.image0Sampler = maps[0]->samplerSlot;
	base.image1Sampler = maps[1]->samplerSlot;
	base.blendLight = fog.blendLight ? 1u : 0u;

	const uint32 width = static_cast<uint32>( scene.Width() );
	const uint32 height = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t target = graph.Import( "SceneColor", { color.resource.Get(), &color.state, color.srv, {}, scene.Rtv( false, true ), width, height } );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, width, height } );
	const d3d12GraphResource_t idUse = graph.Import( "GBuffer id", { ids.resource.Get(), &ids.state, ids.srv, {}, {}, width, height } );
	ID3D12PipelineState * state = pso.Get();
	std::vector<d3d12GraphUse_t> uses = { { target, d3d12GraphAccess_t::RTV, 0 }, { depthUse, d3d12GraphAccess_t::DEPTH_READ }, { idUse, d3d12GraphAccess_t::SRV } };
	for ( const textureHandle_t image : fog.images ) {
		// what the uploads before the pass left to transition
		if ( const std::optional<d3d12GraphRead_t> read = textures.Read( image ) ) {
			const d3d12GraphResource_t resource = graph.Import( read->name, read->import );
			if ( std::ranges::none_of( uses, [resource]( const d3d12GraphUse_t & use ) { return use.resource == resource; } ) ) {
				uses.push_back( { resource, read->access } );
			}
		}
	}
	graph.AddPass( "screen fog", d3d12GraphPass_t::RASTER, uses,
		[state, base, target, depthUse, idUse, rect]( idD3D12GraphContext & context ) {
			screenFogParms_t parms = base;
			parms.depthSrv = context.Srv( depthUse );
			parms.idSrv = context.Srv( idUse );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Draw( *state, target, 0, rect, span );
		} );
	graph.FlushPoint( groups );
	return true;
}
