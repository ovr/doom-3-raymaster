// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// The depth pass: only the depth counts, the colour is black (renderprogs/depth).

#include "include/common.hlsli"

cbuffer VertexParms : register( b0 ) {
	float4 rpMVPmatrixX;
	float4 rpMVPmatrixY;
	float4 rpMVPmatrixZ;
	float4 rpMVPmatrixW;
};

struct VSInput {
	float4 position : POSITION;
};

struct VSOutput {
	float4 position : SV_Position;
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
	return output;
}

float4 PSMain( VSOutput input ) : SV_Target {
	return SceneOutput( float4( 0.0, 0.0, 0.0, 1.0 ) );
}
