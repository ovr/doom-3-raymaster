// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../include/bindless.hlsli"
#include "../include/hdr10.hlsli"

// Scene → back buffer. Memory row 0 of the scene is the bottom of the screen, row 0 of a back buffer its top.
// GAMMA=1 looks each channel's byte up in its channel of the LUT; alpha stays, the swap chain ignores it.
// HDR10=1 is for an R10G10B10A2 back buffer in ST 2084 over Rec.2020: the float scene's nits, cut at the peak.
cbuffer BlitParms : register( b1 ) {
	int4 sceneSize;		// x = width, y = height
	float4 hdr10;		// x = the nits of the scene's 1.0 (UI white), y = the display's peak in nits
};

TEXTURE2D( Texture2D<float4>, scene, 0 );
#if GAMMA
TEXTURE2D( Texture2D<float4>, gammaLut, 1 );
#endif

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	int2 pixel = int2( position.xy );
	float4 texel = scene.Load( int3( pixel.x, sceneSize.y - 1 - pixel.y, 0 ) );
#if GAMMA
	int3 index = int3( saturate( texel.rgb ) * 255.0 + 0.5 );	// a float scene has values above 1
	texel.rgb = float3( gammaLut.Load( int3( index.r, 0, 0 ) ).r, gammaLut.Load( int3( index.g, 0, 0 ) ).g, gammaLut.Load( int3( index.b, 0, 0 ) ).b );
#endif
#if HDR10
	const float3 nits = min( OutputToNits( texel.rgb, hdr10.x ), hdr10.y );
	// half a step of 10 bits at most: a code that is exact stays, a dark gradient loses its bands
	const float noise = frac( 52.9829189 * frac( dot( position.xy, float2( 0.06711056, 0.00583715 ) ) ) ) - 0.5;
	texel.rgb = NitsToPQ( Rec709ToRec2020( nits ) ) + noise * ( 0.999 / 1023.0 );
#endif
	return texel;
}
