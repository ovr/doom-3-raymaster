// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	heatHazeWithMaskAndVertex that knows the scene's depth (the view's copy, as the soft particles'):

	  no leak     a displaced read that lands on something nearer than the haze takes the pixel's own colour:
	              a pillar in front of a fire does not smear into the air beside it
	  soft edge   the distortion fades out where the quad meets the scene (rpSoftParticle.x = 1 / fade depth)
*/

#include "include/common.hlsli"
#include "include/skinning.hlsli"
#include "include/heatHaze.hlsli"

cbuffer VertexParms : register( b0 ) {
	float4 rpMVPmatrixX;
	float4 rpMVPmatrixY;
	float4 rpMVPmatrixZ;
	float4 rpMVPmatrixW;
	float4 rpProjectionMatrixY;
	float4 rpProjectionMatrixW;
	float4 rpModelViewMatrixZ;
	float4 rpEnableSkinning;
	float4 rpUser0;		// the scroll
	float4 rpUser1;		// the deform magnitude
};

cbuffer PixelParms : register( b1 ) {
	float4 rpWindowCoord;
	float4 rpProjectionMatrixZ;
	float4 rpSoftParticle;		// 1 / fade depth, unused, the viewport's origin (texel 0 of the depth copy)
};

TEXTURE2D( Texture2D, currentRenderMap, 0 );
TEXTURE2D( Texture2D, bumpMap, 1 );
// the view's depth copy (GL window z), bound by the backend. It has no sampler, and a unit past the last sampler
// is not bound: the mask takes the unit after it
TEXTURE2D( Texture2D, viewDepthMap, 2 );
TEXTURE2D( Texture2D, maskMap, 3 );
SAMPLER( currentRenderSampler, 0 );
SAMPLER( bumpSampler, 1 );
SAMPLER( maskSampler, 3 );

// how much nearer than the haze, in units, a displaced read may be
static const float LEAK_SLACK = 2.0;

// as particle.hlsl
float ViewDepth( float windowZ ) {
	const float denominator = -rpProjectionMatrixZ.z - ( windowZ * 2.0 - 1.0 );
	return ( denominator > 0.0 ) ? -rpProjectionMatrixZ.w / denominator : 1e30;
}

struct VSInput {
	float4 position : POSITION;
	float2 texcoord : TEXCOORD0;
	float4 color : COLOR0;
	float4 color2 : COLOR1;
};

VSOutput VSMain( VSInput input ) {
	VSOutput output;
	float4 modelPosition = input.position;
	if ( rpEnableSkinning.x > 0.0 ) {
		const SkinMatrix skin = SkinningMatrix( input.color, input.color2 );
		modelPosition = SkinPosition( skin, input.position );
	}

	float4 glPosition;
	glPosition.x = dot4( modelPosition, rpMVPmatrixX );
	glPosition.y = dot4( modelPosition, rpMVPmatrixY );
	glPosition.z = dot4( modelPosition, rpMVPmatrixZ );
	glPosition.w = dot4( modelPosition, rpMVPmatrixW );
	precise float4 position = GLClipToD3D( glPosition );
	output.position = position;

	output.texcoord0 = float4( input.texcoord, 0, 0 );
	output.texcoord1 = float4( input.texcoord, 0, 0 ) + rpUser0;

	// the deform magnitude by the distance, as heatHazeWithMaskAndVertex
	float4 vec = float4( 0, 1, 0, 1 );
	vec.z = dot4( modelPosition, rpModelViewMatrixZ );
	float x = dot4( vec, rpProjectionMatrixY ) * 0.43;
	const float w = max( dot4( vec, rpProjectionMatrixW ), 1.0 );
	x = min( x / w, 0.02 );

	output.texcoord2 = x * rpUser1;
	output.color = saturate( input.color );
	return output;
}

float4 PSMain( VSOutput input ) : SV_Target {
	float4 mask = maskMap.Sample( maskSampler, input.texcoord0.xy );
	mask.xy *= input.color.xy;
	mask.xy -= 0.01;
	clip( mask );

	const int2 texel = int2( input.position.xy ) - int2( rpSoftParticle.zw );
	const float ownDepth = ViewDepth( input.position.z );
	const float fade = saturate( ( ViewDepth( viewDepthMap.Load( int3( texel, 0 ) ).x ) - ownDepth ) * rpSoftParticle.x );

	const float4 bump = ( bumpMap.Sample( bumpSampler, input.texcoord1.xy ) * 2.0 ) - 1.0;
	const float2 localNormal = bump.wy * mask.xy * fade;

	const float2 ownTexCoord = ( FragCoord( input.position ).xy - rpWindowCoord.zw ) * rpWindowCoord.xy;
	float2 screenTexCoord = saturate( ownTexCoord + localNormal * input.texcoord2.xy );

	const int2 there = int2( screenTexCoord / rpWindowCoord.xy );
	if ( ViewDepth( viewDepthMap.Load( int3( there, 0 ) ).x ) < ownDepth - LEAK_SLACK ) {
		screenTexCoord = ownTexCoord;
	}

	return SceneOutput( SceneColor( currentRenderMap.Sample( currentRenderSampler, screenTexCoord ), 0 ) );
}
