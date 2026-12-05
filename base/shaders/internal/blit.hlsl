// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../include/bindless.hlsli"

// Scene → back buffer. Memory row 0 of the scene is the bottom of the screen, row 0 of a back buffer its top.
// GAMMA=1 looks each channel's byte up in its channel of the LUT; alpha stays, the swap chain ignores it.
cbuffer BlitParms : register( b1 ) {
	int4 sceneSize;		// x = width, y = height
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
	return texel;
}
