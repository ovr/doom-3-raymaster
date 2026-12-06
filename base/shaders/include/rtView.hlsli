// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The main view's depth as a ray traced pass reads it: the point a pixel shows and the plane it lies in. The
	scene's rows count up from the bottom as GL's.
*/

struct RtView {
	float4	clipToWorld[4];	// rows: GL's clip space to world
	float3	eye;
	float4	viewport;		// x, y, width, height in the scene
	uint	depthSrv;
};

float RtDepthAt( RtView view, int2 pixel ) {
	Texture2D<float> depth = ResourceDescriptorHeap[view.depthSrv];
	return depth.Load( int3( pixel, 0 ) );
}

float3 RtPositionAt( RtView view, int2 pixel, float depth ) {
	const float2 ndc = ( float2( pixel ) + 0.5 - view.viewport.xy ) / view.viewport.zw * 2.0 - 1.0;
	const float4 clip = float4( ndc, depth * 2.0 - 1.0, 1.0 );
	const float4 p = float4( dot( view.clipToWorld[0], clip ), dot( view.clipToWorld[1], clip ), dot( view.clipToWorld[2], clip ),
		dot( view.clipToWorld[3], clip ) );
	return p.xyz / p.w;
}

// The world steps of a pixel along x and y on the surface the depth holds at pixel: on each axis the neighbour
// nearer in depth, as across an edge the other side is farther.
void RtDepthSteps( RtView view, int2 pixel, float depth, float3 position, out float3 alongX, out float3 alongY ) {
	const int2 first = int2( view.viewport.xy );
	const int2 last = first + int2( view.viewport.zw ) - 1;
	float3 axes[2];
	[unroll]
	for ( uint a = 0; a < 2; a++ ) {
		const int2 step = ( a == 0 ) ? int2( 1, 0 ) : int2( 0, 1 );
		const int2 plus = min( pixel + step, last );
		const int2 minus = max( pixel - step, first );
		const float plusDepth = RtDepthAt( view, plus );
		const float minusDepth = RtDepthAt( view, minus );
		const bool hasPlus = any( plus != pixel );
		const bool takePlus = hasPlus && ( all( minus == pixel ) || abs( plusDepth - depth ) <= abs( minusDepth - depth ) );
		axes[a] = takePlus ? RtPositionAt( view, plus, plusDepth ) - position : position - RtPositionAt( view, minus, minusDepth );
	}
	alongX = axes[0];
	alongY = axes[1];
}

// The plane the depth holds at pixel, toward the eye.
float3 RtDepthNormal( RtView view, int2 pixel, float depth, float3 position ) {
	float3 alongX, alongY;
	RtDepthSteps( view, pixel, depth, position, alongX, alongY );
	const float3 n = cross( alongX, alongY );
	const float size = length( n );
	if ( size <= 0.0 ) {
		return normalize( view.eye - position );
	}
	return ( dot( n, view.eye - position ) < 0.0 ) ? -n / size : n / size;
}
