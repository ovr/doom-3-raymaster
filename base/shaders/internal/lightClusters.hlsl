// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R22: the bits of a view's clusters (include/lightClusters.hlsli), a thread per cluster. A light is in a cluster
	when its bounds meet the world box of the cluster's eight corners: a pixel wider than its tile a side (the
	jitter) and a thousandth deeper than its slice (the pow here against the log of a reader).
*/

#include "../include/lightClusters.hlsli"

cbuffer ClusterParms : register( b0 ) {
	float4 viewToWorld[3];	// rows
	float4 unproject;		// GL's projection: 1 / [0], 1 / [5], [8], [9]
	float2 viewSize;		// the viewport's, in pixels
	float nearDepth;
	uint lightsSrv;			// gpuSceneLight_t, raw
	uint numLights;
	uint clustersUav;
	uint2 tiles;
	uint words;
	uint3 unused;
};

static const uint LIGHT_BYTES = 144;
static const uint LIGHT_BOUNDS = 96;		// boundsMin, then boundsMax 16 bytes on
static const float LAST_SLICE_END = 1048576.0;

float3 CornerToWorld( float2 ndc, float depth ) {
	const float4 view = float4( depth * ( ndc + unproject.zw ) * unproject.xy, -depth, 1.0 );
	return float3( dot( viewToWorld[0], view ), dot( viewToWorld[1], view ), dot( viewToWorld[2], view ) );
}

[numthreads( 64, 1, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	const uint perSlice = tiles.x * tiles.y;
	if ( id.x >= perSlice * LIGHT_CLUSTER_SLICES ) {
		return;
	}
	const uint slice = id.x / perSlice;
	const uint2 tile = uint2( ( id.x % perSlice ) % tiles.x, ( id.x % perSlice ) / tiles.x );
	const float2 ndc0 = ( float2( tile * LIGHT_CLUSTER_TILE ) - 1.0 ) / viewSize * 2.0 - 1.0;
	const float2 ndc1 = ( float2( ( tile + 1 ) * LIGHT_CLUSTER_TILE ) + 1.0 ) / viewSize * 2.0 - 1.0;
	const float depth0 = ( slice == 0 ) ? 0.0 : LightClusterDepth( slice, nearDepth ) / 1.001;
	const float depth1 = ( slice == LIGHT_CLUSTER_SLICES - 1 ) ? LAST_SLICE_END : LightClusterDepth( slice + 1, nearDepth ) * 1.001;

	float3 boxMin = float3( 1e30, 1e30, 1e30 );
	float3 boxMax = -boxMin;
	for ( uint corner = 0; corner < 8; corner++ ) {
		const float2 ndc = float2( ( corner & 1 ) ? ndc1.x : ndc0.x, ( corner & 2 ) ? ndc1.y : ndc0.y );
		const float3 world = CornerToWorld( ndc, ( corner & 4 ) ? depth1 : depth0 );
		boxMin = min( boxMin, world );
		boxMax = max( boxMax, world );
	}

	ByteAddressBuffer lights = ResourceDescriptorHeap[lightsSrv];
	RWByteAddressBuffer clusters = ResourceDescriptorHeap[clustersUav];
	for ( uint word = 0; word < words; word++ ) {
		uint bits = 0;
		const uint end = min( numLights, ( word + 1 ) * 32 );
		for ( uint light = word * 32; light < end; light++ ) {
			const float3 lightMin = asfloat( lights.Load3( light * LIGHT_BYTES + LIGHT_BOUNDS ) );
			const float3 lightMax = asfloat( lights.Load3( light * LIGHT_BYTES + LIGHT_BOUNDS + 16 ) );
			if ( all( lightMin <= boxMax ) && all( lightMax >= boxMin ) ) {
				bits |= 1u << ( light & 31 );
			}
		}
		clusters.Store( ( id.x * words + word ) * 4, bits );
	}
}
