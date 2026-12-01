// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

// The exact sRGB curves of IEC 61966-2-1, without b3: the render programs and the backend's passes share them.
// Above 1 both continue the same formula; below 0 the linear segment.

static const float HALF_MAX = 65504.0;

// What an RGBA16F target keeps of v: a pass that reads a value in place of such a texture rounds it the same.
float4 HalfStored( float4 v ) {
	return f16tof32( f32tof16( v ) );
}

// The nearest RGBA16F value of v, 0 .. HALF_MAX (ties to even): a typed store and f32tof16 may truncate (AMD's),
// and a still flat colour must hold to the bit. fp16's subnormals keep more bits than they can store.
float3 HalfNearest( float3 v ) {
	const uint3 bits = asuint( clamp( v, 0.0, HALF_MAX ) );
	return min( asfloat( ( bits + 0x0FFFu + ( ( bits >> 13 ) & 1u ) ) & ~0x1FFFu ), HALF_MAX );
}

float3 SRGBToLinear( float3 c ) {
	return select( c <= 0.04045, c / 12.92, pow( max( ( c + 0.055 ) / 1.055, 0.0 ), 2.4 ) );
}

float3 LinearToSRGB( float3 c ) {
	return select( c <= 0.0031308, c * 12.92, 1.055 * pow( max( c, 0.0 ), 1.0 / 2.4 ) - 0.055 );
}
