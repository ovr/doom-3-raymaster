// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Output.h"
#include "d3d12_Taa.h"

namespace {

constexpr uint32 BYTES_PER_TEXEL = 8;

[[nodiscard]] idRenderMatrix FromRows( const float rows[4][4] ) {
	idRenderMatrix m;
	for ( int row = 0; row < 4; row++ ) {
		for ( int column = 0; column < 4; column++ ) {
			m[row][column] = rows[row][column];
		}
	}
	return m;
}

}	// namespace

std::array<float, 16> d3d12Taa::Reprojection( const rtView_t & view ) {
	std::array<float, 16> rows = {};
	if ( memcmp( view.worldToClip, view.prevWorldToClip, sizeof( view.worldToClip ) ) == 0 ) {
		for ( int i = 0; i < 4; i++ ) {
			rows[i * 5] = 1.0f;
		}
		return rows;
	}
	idRenderMatrix inverse;
	if ( !idRenderMatrix::InverseByDoubles( FromRows( view.worldToClip ), inverse ) ) {
		for ( int i = 0; i < 4; i++ ) {
			rows[i * 5] = 1.0f;
		}
		return rows;
	}
	idRenderMatrix product;
	idRenderMatrix::Multiply( FromRows( view.prevWorldToClip ), inverse, product );
	for ( int row = 0; row < 4; row++ ) {
		for ( int column = 0; column < 4; column++ ) {
			rows[row * 4 + column] = product[row][column];
		}
	}
	return rows;
}

idD3D12TaaHistory::idD3D12TaaHistory( const idD3D12Device & owner, idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs ) :
	device( owner ),
	graveyard( graves ),
	srvPool( srvs ) {
}

idD3D12TaaHistory::use_t idD3D12TaaHistory::Use( const rtView_t & view, uint32 width, uint32 height ) {
	pair_t & pair = eyes[view.eye & 1];
	if ( !pair.surfaces[0].resource || !pair.surfaces[1].resource || pair.width != width || pair.height != height ) {
		Bury( pair );
		pair.width = width;
		pair.height = height;
		if ( width == 0 || height == 0 || device.IsLost() || !Create( pair ) ) {
			Bury( pair );
			return {};
		}
	}
	int current = -1;
	int previous = -1;
	for ( int i = 0; i < 2; i++ ) {
		const surface_t & surface = pair.surfaces[i];
		if ( !surface.held || surface.epoch != view.taaEpoch ) {
			continue;
		}
		if ( surface.sequence == view.taaSequence ) {
			current = i;
		} else if ( view.taaSequence > 0 && surface.sequence == view.taaSequence - 1 ) {
			previous = i;
		}
	}
	// the same sequence again writes the surface it wrote
	pair.next = ( current >= 0 ) ? current : ( ( previous >= 0 ) ? 1 - previous : 0 );
	use_t use;
	use.previous = ( previous >= 0 ) ? &pair.surfaces[previous] : nullptr;
	use.next = &pair.surfaces[pair.next];
	return use;
}

void idD3D12TaaHistory::Written( const rtView_t & view, const renderRect_t & rect, float preExposure ) {
	pair_t & pair = eyes[view.eye & 1];
	surface_t & surface = pair.surfaces[pair.next];
	if ( surface.resource ) {
		surface.held = true;
		surface.epoch = view.taaEpoch;
		surface.sequence = view.taaSequence;
		surface.rect = rect;
		surface.preExposure = preExposure;
		pair.latest = pair.next;
	}
}

idD3D12TaaHistory::surface_t * idD3D12TaaHistory::Latest( int eye ) {
	pair_t & pair = eyes[eye & 1];
	return ( pair.latest >= 0 && pair.surfaces[pair.latest].held ) ? &pair.surfaces[pair.latest] : nullptr;
}

void idD3D12TaaHistory::Drop() {
	for ( pair_t & pair : eyes ) {
		Bury( pair );
	}
}

// A submitted list may still read the views: they go through the graveyard with their resources.
void idD3D12TaaHistory::Bury( pair_t & pair ) {
	for ( surface_t & surface : pair.surfaces ) {
		if ( surface.resource ) {
			bytes -= static_cast<uint64>( pair.width ) * pair.height * BYTES_PER_TEXEL;
			graveyard.Bury( std::move( surface.resource ) );
		}
		for ( d3d12Descriptor_t * view : { &surface.srv, &surface.uav } ) {
			if ( view->IsValid() ) {
				graveyard.Bury( srvPool, *view );
				*view = {};
			}
		}
		surface.state = {};
		surface.held = false;
	}
	pair.latest = -1;
}

bool idD3D12TaaHistory::Create( pair_t & pair ) {
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = pair.width;
	desc.Height = pair.height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = d3d12TargetId_t::HDR_FORMAT;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = desc.Format;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Texture2D.MipLevels = 1;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
	uav.Format = desc.Format;
	uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	for ( surface_t & surface : pair.surfaces ) {
		surface.state.current = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		if ( !device.Check( device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, surface.state.current, nullptr,
				IID_PPV_ARGS( &surface.resource ) ), "CreateCommittedResource (taa history)" ) ) {
			return false;
		}
		surface.resource->SetName( L"doom3 taa history" );
		surface.srv = srvPool.Allocate();
		srvPool.CreateSrv( surface.srv, *surface.resource.Get(), srv );
		surface.uav = srvPool.Allocate();
		srvPool.CreateUav( surface.uav, *surface.resource.Get(), uav );
		bytes += static_cast<uint64>( pair.width ) * pair.height * BYTES_PER_TEXEL;
	}
	return true;
}
