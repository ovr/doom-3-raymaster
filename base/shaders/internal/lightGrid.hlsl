// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R30: the bits of the world grid's cells (include/lightGrid.hlsli), a thread per word of a cell. A cell grown by a
	unit a side, so that a point a hair past its face, by the float error of the reader's floor, still finds the
	lights that hold it.
*/

#include "../include/lightGrid.hlsli"

cbuffer LightGridParms : register( b0 ) {
	float4 origin;		// xyz the corner of cell 0
	uint lightsSrv;		// gpuSceneLight_t, raw
	uint numLights;
	uint gridUav;
	uint words;
};

static const uint LIGHT_BYTES = 144;
static const uint LIGHT_BOUNDS = 96;		// boundsMin, then boundsMax 16 bytes on

// Rows of GRID_ROW threads: a dispatch has at most 65535 groups a side.
static const uint GRID_ROW = 65536;

[numthreads( 64, 1, 1 )]
void CSMain( uint3 dispatch : SV_DispatchThreadID ) {
	const uint thread = dispatch.y * GRID_ROW + dispatch.x;
	const uint cells = LIGHT_GRID_DIMS.x * LIGHT_GRID_DIMS.y * LIGHT_GRID_DIMS.z;
	if ( dispatch.x >= GRID_ROW || thread >= cells * words ) {
		return;
	}
	const uint cell = thread / words;
	const uint word = thread % words;
	const uint3 c = uint3( cell % LIGHT_GRID_DIMS.x, ( cell / LIGHT_GRID_DIMS.x ) % LIGHT_GRID_DIMS.y, cell / ( LIGHT_GRID_DIMS.x * LIGHT_GRID_DIMS.y ) );
	const float3 boxMin = origin.xyz + float3( c ) * LIGHT_GRID_CELL - 1.0;
	const float3 boxMax = boxMin + LIGHT_GRID_CELL + 2.0;

	ByteAddressBuffer lights = ResourceDescriptorHeap[lightsSrv];
	RWByteAddressBuffer grid = ResourceDescriptorHeap[gridUav];
	uint bits = 0;
	const uint end = min( numLights, ( word + 1 ) * 32 );
	for ( uint light = word * 32; light < end; light++ ) {
		const float3 lightMin = asfloat( lights.Load3( light * LIGHT_BYTES + LIGHT_BOUNDS ) );
		const float3 lightMax = asfloat( lights.Load3( light * LIGHT_BYTES + LIGHT_BOUNDS + 16 ) );
		if ( all( lightMin <= boxMax ) && all( lightMax >= boxMin ) ) {
			bits |= 1u << ( light & 31 );
		}
	}
	grid.Store( thread * 4, bits );
}
