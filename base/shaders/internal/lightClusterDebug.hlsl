// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// r_lightClusterDebug: the lights of each pixel's cluster (include/lightClusters.hlsli) as a colour, from blue for
// one to red for 64 and more, nearly black for none; a line along the tiles' edges, every other slice a little darker.

#include "../include/lightClusters.hlsli"

cbuffer DebugParms : register( b1 ) {
	float2 first;			// the viewport's first pixel in the target
	float2 projection;		// GL's [10] and [14]
	float nearDepth;
	uint depthSrv;
	uint clustersSrv;
	uint words;
	uint2 tiles;
	uint numLights;
	uint unused;
};

float3 Hue( float h ) {
	const float3 rgb = abs( frac( h + float3( 0.0, 2.0 / 3.0, 1.0 / 3.0 ) ) * 6.0 - 3.0 ) - 1.0;
	return saturate( rgb );
}

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	const int2 p = int2( position.xy );
	const int2 pixel = p - int2( first );
	Texture2D<float> depthMap = ResourceDescriptorHeap[depthSrv];
	const float viewDepth = LightClusterViewDepth( depthMap.Load( int3( p, 0 ) ), projection );
	uint count = 0;
	if ( numLights > 0 ) {
		ByteAddressBuffer clusters = ResourceDescriptorHeap[clustersSrv];
		const uint offset = LightClusterOffset( pixel, viewDepth, nearDepth, tiles, words );
		for ( uint word = 0; word < words; word++ ) {
			count += countbits( clusters.Load( offset + word * 4 ) );
		}
	}
	float3 c = float3( 0.02, 0.02, 0.04 );
	if ( count > 0 ) {
		c = Hue( ( 1.0 - saturate( log2( float( count ) ) / 6.0 ) ) * ( 2.0 / 3.0 ) );
	}
	c *= ( ( LightClusterSlice( viewDepth, nearDepth ) & 1 ) != 0 ) ? 0.8 : 1.0;
	if ( pixel.x % int( LIGHT_CLUSTER_TILE ) == 0 || pixel.y % int( LIGHT_CLUSTER_TILE ) == 0 ) {
		c *= 0.6;
	}
	return float4( c, 1.0 );
}
