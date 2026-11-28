// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// R14 when the G-buffer is multisampled (no programmable sample positions): sample 0 of its targets into the
// one-sample textures the passes read. The sRGB targets are read and written through UNORM views, so every value
// keeps its bits.

cbuffer Sample0Parms : register( b0 ) {
	uint4 sources;		// Texture2DMS: normal, material, motion, albedo
	uint4 targets;		// RWTexture2D of the same
	uint x0;			// the viewport
	uint y0;
	uint width;
	uint height;
};

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( id.x >= width || id.y >= height ) {
		return;
	}
	const int2 pixel = int2( x0 + id.x, y0 + id.y );
	Texture2DMS<float2> normal = ResourceDescriptorHeap[sources.x];
	RWTexture2D<float2> normalOut = ResourceDescriptorHeap[targets.x];
	normalOut[pixel] = normal.Load( pixel, 0 );
	Texture2DMS<float4> material = ResourceDescriptorHeap[sources.y];
	RWTexture2D<float4> materialOut = ResourceDescriptorHeap[targets.y];
	materialOut[pixel] = material.Load( pixel, 0 );
	Texture2DMS<float2> motion = ResourceDescriptorHeap[sources.z];
	RWTexture2D<float2> motionOut = ResourceDescriptorHeap[targets.z];
	motionOut[pixel] = motion.Load( pixel, 0 );
	Texture2DMS<float4> albedo = ResourceDescriptorHeap[sources.w];
	RWTexture2D<float4> albedoOut = ResourceDescriptorHeap[targets.w];
	albedoOut[pixel] = albedo.Load( pixel, 0 );
}
