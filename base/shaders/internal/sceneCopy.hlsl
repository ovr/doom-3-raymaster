// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../include/bindless.hlsli"
#include "../include/srgb.hlsli"

// A float copy of the HDR scene while it holds the gamma composite (R13): inside rect each sample decoded to
// linear, then the samples averaged, as the decode pass and a resolve would leave them. Target row r is scene
// row y + r, as glCopyTexImage2D lays the rows of its box out.
cbuffer SceneCopyParms : register( b1 ) {
	int4 origin;		// x, y of the box in the scene; z the samples
	int4 rect;			// the gamma composite's pixels: left, top, right, bottom (exclusive)
};

#if MULTISAMPLED
TEXTURE2D( Texture2DMS<float4>, sceneColor, 0 );
#else
TEXTURE2D( Texture2D<float4>, sceneColor, 0 );
#endif

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	const int2 pixel = int2( position.xy ) + origin.xy;
	const bool encoded = all( pixel >= rect.xy ) && all( pixel < rect.zw );
#if MULTISAMPLED
	float4 sum = float4( 0.0, 0.0, 0.0, 0.0 );
	for ( int i = 0; i < origin.z; i++ ) {
		float4 c = sceneColor.Load( pixel, i );
		c.rgb = encoded ? SRGBToLinear( c.rgb ) : c.rgb;
		sum += c;
	}
	return sum / float( origin.z );
#else
	float4 c = sceneColor.Load( int3( pixel, 0 ) );
	c.rgb = encoded ? SRGBToLinear( c.rgb ) : c.rgb;
	return c;
#endif
}
