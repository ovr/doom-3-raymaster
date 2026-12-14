// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R30: the lights of the GPU scene by cell of a grid of the world around the eye (d3d12_RtWorld.h's d3d12LightGridUse_t),
	for the hits of the rays, which the clusters of a view (R22) do not reach. LIGHT_GRID_DIMS cells of
	LIGHT_GRID_CELL units from origin, x fastest; a cell is `words` uint32 of bits, one per light of the table in its
	order, set where the light's bounds meet the cell grown by a unit. A point outside the grid takes every light.
*/

static const uint3 LIGHT_GRID_DIMS = uint3( 64, 64, 32 );
static const float LIGHT_GRID_CELL = 64.0;

struct RtLightGrid {
	uint	srv;		// raw; 0: no grid, every light
	uint	words;		// per cell
	float3	origin;		// the corner of cell 0
};

// The byte of the first word of the cell that holds position; false outside the grid.
bool LightGridCell( RtLightGrid grid, float3 position, out uint at ) {
	at = 0;
	const float3 cell = floor( ( position - grid.origin ) * ( 1.0 / LIGHT_GRID_CELL ) );
	if ( grid.srv == 0 || any( cell < 0.0 ) || any( cell >= float3( LIGHT_GRID_DIMS ) ) ) {
		return false;
	}
	const uint3 c = uint3( cell );
	at = ( ( c.z * LIGHT_GRID_DIMS.y + c.y ) * LIGHT_GRID_DIMS.x + c.x ) * grid.words * 4;
	return true;
}

// The bits of every light of word, for a point outside the grid.
uint LightGridAll( uint word, uint numLights ) {
	const uint first = word * 32;
	return ( numLights >= first + 32 ) ? 0xFFFFFFFFu : ( ( 1u << ( numLights - first ) ) - 1u );
}
