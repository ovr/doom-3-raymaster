// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	The patterns of the HDR calibration screen (materials/hdr.mtr), in the output's encoding: sRGB of the
	linear multiple of UI white, past 1 on an HDR display. rpUser0.x picks one:

	  0  the peak: a square at the peak the game uses inside a field of 10000 nits, which the display shows
	     at the most it can. The peak is right where the square is last seen.
	  1  the whites: the scene's white on the left, the white of the menus on the right.
*/

#include "include/common.hlsli"

cbuffer VertexParms : register( b0 ) {
	float4 rpMVPmatrixX;
	float4 rpMVPmatrixY;
	float4 rpMVPmatrixZ;
	float4 rpMVPmatrixW;
};

cbuffer PixelParms : register( b1 ) {
	float4 rpOutput;	// multiples of UI white: x the peak, y the scene's white, z 10000 nits
	float4 rpUser0;
};

struct VSInput {
	float4 position : POSITION;
	float2 texcoord : TEXCOORD0;
};

struct VSOutput {
	float4 position : SV_Position;
	float2 texcoord : TEXCOORD0;
};

VSOutput VSMain( VSInput input ) {
	VSOutput output;
	float4 glPosition;
	glPosition.x = dot4( input.position, rpMVPmatrixX );
	glPosition.y = dot4( input.position, rpMVPmatrixY );
	glPosition.z = dot4( input.position, rpMVPmatrixZ );
	glPosition.w = dot4( input.position, rpMVPmatrixW );
	precise float4 position = GLClipToD3D( glPosition );
	output.position = position;
	output.texcoord = input.texcoord;
	return output;
}

float4 PSMain( VSOutput input ) : SV_Target {
	const float2 uv = frac( input.texcoord );
	const float2 centered = abs( uv - 0.5 );
	float white = 0.0;
	if ( max( centered.x, centered.y ) < 0.46 ) {
		if ( rpUser0.x < 0.5 ) {
			white = ( max( centered.x, centered.y ) < 0.2 ) ? rpOutput.x : rpOutput.z;
		} else if ( centered.x > 0.02 ) {
			white = ( uv.x > 0.5 ) ? rpOutput.y : 1.0;	// the menu's picture runs right to left
		}
	}
	return float4( LinearToSRGB( white.xxx ), 1.0 );
}
