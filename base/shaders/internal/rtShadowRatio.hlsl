// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	include/rtShadowRatio.hlsli per pixel of the viewport, rows from the bottom: what a frame without NRD, the
	reference's means and r_rtDebug 6 read (NRD's pack works it out itself).
*/

#include "../include/rtShadowRatio.hlsli"

cbuffer RatioParms : register( b1 ) {
	int2 first;				// the viewport's first pixel in the scene
	uint sceneSrv;			// RGBA16F, the scene
	uint lightsSrv;			// the same of the light target
};

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	const int2 pixel = int2( position.xy ) + first;
	Texture2D<float4> scene = ResourceDescriptorHeap[sceneSrv];
	Texture2D<float4> lights = ResourceDescriptorHeap[lightsSrv];
	const float3 sum = max( scene.Load( int3( pixel, 0 ) ).rgb, 0.0 );
	const float3 taken = max( lights.Load( int3( pixel, 0 ) ).rgb, 0.0 );
	return RtShadowRatio( sum, taken );
}
