// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	FSR's output back into the scene's terms (d3d12_Fsr.h): a thread per pixel of the output's rectangle, whose rows
	count up from the bottom (GL's), reads FFX's output, whose rows go top down from (0, 0). The alpha is the scene's
	at the nearest sample, as under TAA: the copies of the frame blend with it.
*/

cbuffer FsrOutputParms : register( b0 ) {
	int4 outputRect;	// x, y, width, height in the scene
	int4 inputRect;
	uint inputSrv;
	uint outputUav;
	uint sceneSrv;
	uint unused;
};

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( id.xy >= uint2( outputRect.zw ) ) ) {
		return;
	}
	Texture2D<float4> input = ResourceDescriptorHeap[inputSrv];
	const float3 c = input.Load( int3( id.x, outputRect.w - 1 - int( id.y ), 0 ) ).rgb;
	Texture2D<float4> scene = ResourceDescriptorHeap[sceneSrv];
	const float2 position = float2( inputRect.xy ) + ( float2( id.xy ) + 0.5 ) * float2( inputRect.zw ) / float2( outputRect.zw );
	const int2 nearest = clamp( int2( floor( position ) ), inputRect.xy, inputRect.xy + inputRect.zw - 1 );
	const float alpha = scene.Load( int3( nearest, 0 ) ).a;
	RWTexture2D<float4> output = ResourceDescriptorHeap[outputUav];
	output[outputRect.xy + int2( id.xy )] = float4( select( isfinite( c ), c, float3( 0.0, 0.0, 0.0 ) ), isfinite( alpha ) ? alpha : 0.0 );
}
