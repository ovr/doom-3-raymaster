// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// Fog: the fog by distance times its fade at the entering plane, times rpColor (renderprogs/fog).

#include "include/common.hlsli"

cbuffer VertexParms : register( b0 ) {
	float4 rpMVPmatrixX;
	float4 rpMVPmatrixY;
	float4 rpMVPmatrixZ;
	float4 rpMVPmatrixW;
	float4 rpTexGen0S;
	float4 rpTexGen0T;
	float4 rpTexGen1S;
	float4 rpTexGen1T;
};

cbuffer PixelParms : register( b1 ) {
	float4 rpColor;
};

TEXTURE2D( Texture2D, fogMap, 0 );
TEXTURE2D( Texture2D, fogEnterMap, 1 );
SAMPLER( fogSampler, 0 );
SAMPLER( fogEnterSampler, 1 );

struct VSInput {
	float4 position : POSITION;
};

struct VSOutput {
	float4 position : SV_Position;
	float2 fogUV : TEXCOORD0;
	float2 fogEnterUV : TEXCOORD1;
};

VSOutput VSMain( VSInput input ) {
	VSOutput output;
	const float4 modelPosition = input.position;

	float4 glPosition;
	glPosition.x = dot4( modelPosition, rpMVPmatrixX );
	glPosition.y = dot4( modelPosition, rpMVPmatrixY );
	glPosition.z = dot4( modelPosition, rpMVPmatrixZ );
	glPosition.w = dot4( modelPosition, rpMVPmatrixW );
	precise float4 position = GLClipToD3D( glPosition );
	output.position = position;

	output.fogUV.x = dot4( modelPosition, rpTexGen0S );
	output.fogUV.y = dot4( modelPosition, rpTexGen0T );

	output.fogEnterUV.x = dot4( modelPosition, rpTexGen1S );
	output.fogEnterUV.y = dot4( modelPosition, rpTexGen1T );
	return output;
}

float4 PSMain( VSOutput input ) : SV_Target {
	return SceneOutput( fogMap.Sample( fogSampler, input.fogUV ) * fogEnterMap.Sample( fogEnterSampler, input.fogEnterUV ) * rpColor );
}
