// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Output.h"
#include "d3d12_Taa.h"

namespace {

constexpr uint32 BYTES_PER_TEXEL = 8;
constexpr uint32 WEIGHT_BYTES_PER_TEXEL = 4;

[[nodiscard]] idRenderMatrix FromRows( const float rows[4][4] ) {
	idRenderMatrix m;
	for ( int row = 0; row < 4; row++ ) {
		for ( int column = 0; column < 4; column++ ) {
			m[row][column] = rows[row][column];
		}
	}
	return m;
}

} // namespace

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

idD3D12TaaHistory::use_t idD3D12TaaHistory::Use( idD3D12RenderGraph & graph, const rtView_t & view, uint32 width, uint32 height, bool weighted ) {
	eye_t & eye = eyes[view.eye & 1];
	const bool again = eye.graph == &graph && eye.generation == graph.Generation() && eye.epoch == view.taaEpoch && eye.sequence == view.taaSequence
		&& eye.store == view.store && eye.weighted == weighted && graph.Live( eye.use.next )
		&& ( !eye.use.previous.IsValid() || graph.Live( eye.use.previous ) ) && ( !eye.use.previousWeight.IsValid() || graph.Live( eye.use.previousWeight ) );
	if ( again ) {
		return eye.use;
	}
	latest_t & latest = eye.latest;
	use_t use;
	if ( latest.held && latest.width == width && latest.height == height && latest.epoch == view.taaEpoch && view.taaSequence > 0
		&& latest.sequence == view.taaSequence - 1 ) {
		use.previous = graph.Adopt( "TAA history before", latest.color );
		use.previousRect = latest.rect;
		use.previousPreExposure = latest.preExposure;
		// without its weights a frame blends as before, and the next reads its history as converged
		if ( use.previous.IsValid() && weighted && latest.weightHeld ) {
			use.previousWeight = graph.Adopt( "TAA weight before", latest.weight );
		}
	}
	d3d12PoolDesc_t desc;
	desc.format = d3d12TargetId_t::HDR_FORMAT;
	desc.width = width;
	desc.height = height;
	desc.unorderedAccess = true;
	use.next = graph.Create( view.store ? "TAA history" : "TAA output", desc );
	if ( view.store ) {
		graph.Keep( use.next, latest.color );
		latest.held = false;
		latest.width = width;
		latest.height = height;
		if ( weighted ) {
			desc.format = d3d12Taa::WEIGHT_FORMAT;
			use.nextWeight = graph.Create( "TAA weight", desc );
			graph.Keep( use.nextWeight, latest.weight );
		} else {
			latest.weight.Drop();
		}
		latest.weightHeld = false;
	} else {
		// a screenshot leaves the history as it is
		if ( use.previous.IsValid() ) {
			graph.Keep( use.previous, latest.color );
		}
		if ( use.previousWeight.IsValid() ) {
			graph.Keep( use.previousWeight, latest.weight );
		}
	}
	eye.graph = &graph;
	eye.generation = graph.Generation();
	eye.epoch = view.taaEpoch;
	eye.sequence = view.taaSequence;
	eye.store = view.store;
	eye.weighted = weighted;
	eye.use = use;
	return use;
}

void idD3D12TaaHistory::Written( const rtView_t & view, const renderRect_t & rect, float preExposure, bool weighted ) {
	latest_t & latest = eyes[view.eye & 1].latest;
	latest.held = true;
	latest.weightHeld = weighted;
	latest.epoch = view.taaEpoch;
	latest.sequence = view.taaSequence;
	latest.rect = rect;
	latest.preExposure = preExposure;
}

idD3D12TaaHistory::latest_t * idD3D12TaaHistory::Latest( int eye ) {
	latest_t & latest = eyes[eye & 1].latest;
	return ( latest.held && latest.color.pooled != nullptr ) ? &latest : nullptr;
}

uint64 idD3D12TaaHistory::Bytes() const {
	uint64 sum = 0;
	for ( const eye_t & eye : eyes ) {
		const uint64 texels = static_cast<uint64>( eye.latest.width ) * eye.latest.height;
		sum += eye.latest.held ? texels * BYTES_PER_TEXEL : 0;
		sum += eye.latest.weightHeld ? texels * WEIGHT_BYTES_PER_TEXEL : 0;
	}
	return sum;
}

void idD3D12TaaHistory::Drop() {
	for ( eye_t & eye : eyes ) {
		eye.latest.color.Drop();
		eye.latest.weight.Drop();
		eye = {};
	}
}
