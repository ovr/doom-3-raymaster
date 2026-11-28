// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	What the traced shadows leave of the traced lights (R16), per channel: 1 - the light target over the scene,
	which holds those lights' sum without shadows. Kept as the part left, not the part taken: a half float is finest
	near 0, where a dim light stands in a bright one's shadow. A channel no light reaches gets what the others keep
	(its product is 0 anyway): the picture of r_rtDebug 6 and a filter read it. Alpha is the luminance of the sum, 0
	where no traced light reaches.
*/

#include "srgb.hlsli"

// sum and taken: the scene's and the light target's colour, at least 0 (under MSAA the means of the samples).
float4 RtShadowRatio( float3 sum, float3 taken ) {
	// The difference first: all of a light taken is 0 to the bit, and none of it 1. A driver's x / x may be a bit
	// under 1, which the store into a half float drops to the value below it.
	const float3 weights = float3( 0.2126, 0.7152, 0.0722 );
	const float3 kept = max( sum - taken, 0.0 );
	const float luminance = dot( sum, weights );
	const float keptLuminance = dot( kept, weights );
	const float all = ( keptLuminance < luminance ) ? saturate( keptLuminance / luminance ) : 1.0;
	const float3 left = select( sum > 0.0, select( kept < sum, saturate( kept / max( sum, 1e-20 ) ), 1.0 ), all );
	return float4( left, min( luminance, HALF_MAX ) );
}
