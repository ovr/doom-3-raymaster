// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// RG6: the depth as R32F for the traces on the compute queue, where a depth cannot be read. The 24-bit depth is
// exact in a float, so they load what they loaded from the depth.
cbuffer RtDepthParms : register( b0 ) {
	uint2 size;					// texels
	uint depthSrv;
	uint outputUav;
};

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( id.xy >= size ) ) {
		return;
	}
	Texture2D<float> depth = ResourceDescriptorHeap[depthSrv];
	RWTexture2D<float> output = ResourceDescriptorHeap[outputUav];
	output[id.xy] = depth.Load( int3( id.xy, 0 ) );
}
