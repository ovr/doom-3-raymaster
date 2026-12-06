// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	The lights of a view by cluster (R22, GpuScene.h's lightClusterGrid_t): tiles of LIGHT_CLUSTER_TILE pixels of
	the viewport by LIGHT_CLUSTER_SLICES of the view's depth. Slice i begins at near × ( FAR / near )^( i / SLICES );
	the first begins at the eye and the last has no end. A cluster is `words` uint of bits, bit b of word w the
	light w × 32 + b of the GPU scene's table (include/rtLighting.hlsli), so a walk of the bits goes in the
	table's order:

	  ( ( slice × tiles.y + tile.y ) × tiles.x + tile.x ) × words × 4    the cluster's first word, in bytes
*/

#ifndef LIGHTCLUSTERS_HLSLI
#define LIGHTCLUSTERS_HLSLI

static const uint LIGHT_CLUSTER_TILE = 64;
static const uint LIGHT_CLUSTER_SLICES = 24;
static const float LIGHT_CLUSTER_FAR = 8192.0;

// The view depth at which a slice begins.
float LightClusterDepth( uint slice, float nearDepth ) {
	return nearDepth * pow( LIGHT_CLUSTER_FAR / nearDepth, float( slice ) / float( LIGHT_CLUSTER_SLICES ) );
}

uint LightClusterSlice( float viewDepth, float nearDepth ) {
	const float slice = log2( max( viewDepth, nearDepth ) / nearDepth ) * float( LIGHT_CLUSTER_SLICES ) / log2( LIGHT_CLUSTER_FAR / nearDepth );
	return uint( clamp( slice, 0.0, float( LIGHT_CLUSTER_SLICES - 1 ) ) );
}

// The view depth of a value of the depth buffer; projection: GL's [10] and [14]. The far plane gives a depth past FAR.
float LightClusterViewDepth( float depth, float2 projection ) {
	const float denominator = depth * 2.0 - 1.0 + projection.x;
	return ( denominator < -1e-7 ) ? projection.y / denominator : 2.0 * LIGHT_CLUSTER_FAR;
}

// pixel: from the viewport's first. The offset in bytes of the cluster's first word.
uint LightClusterOffset( int2 pixel, float viewDepth, float nearDepth, uint2 tiles, uint words ) {
	const uint2 tile = min( uint2( max( pixel, 0 ) ) / LIGHT_CLUSTER_TILE, tiles - 1 );
	const uint slice = LightClusterSlice( viewDepth, nearDepth );
	return ( ( slice * tiles.y + tile.y ) * tiles.x + tile.x ) * words * 4;
}

#endif
