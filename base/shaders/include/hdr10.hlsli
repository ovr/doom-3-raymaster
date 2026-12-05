// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include "srgb.hlsli"

// HDR10, what an HDR display takes: ST 2084 (PQ) over Rec.2020 primaries, absolute up to 10000 nits.
// neo/renderer/PostProcessSettings.h has the same curve for the CPU (R_NitsToPQ).

static const float PQ_MAX_NITS = 10000.0;
static const float PQ_M1 = 0.1593017578125;
static const float PQ_M2 = 78.84375;
static const float PQ_C1 = 0.8359375;
static const float PQ_C2 = 18.8515625;
static const float PQ_C3 = 18.6875;

// BT.2087, linear to linear; a Rec.709 colour stays inside Rec.2020, so no channel leaves 0 .. its largest.
float3 Rec709ToRec2020( float3 c ) {
	return float3( dot( c, float3( 0.627404, 0.329283, 0.043313 ) ), dot( c, float3( 0.069097, 0.919540, 0.011362 ) ),
		dot( c, float3( 0.016391, 0.088013, 0.895595 ) ) );
}

float3 Rec2020ToRec709( float3 c ) {
	return float3( dot( c, float3( 1.660491, -0.587641, -0.072850 ) ), dot( c, float3( -0.124550, 1.132900, -0.008349 ) ),
		dot( c, float3( -0.018151, -0.100579, 1.118730 ) ) );
}

float3 NitsToPQ( float3 nits ) {
	const float3 y = pow( saturate( nits / PQ_MAX_NITS ), PQ_M1 );
	return pow( ( PQ_C1 + PQ_C2 * y ) / ( 1.0 + PQ_C3 * y ), PQ_M2 );
}

float3 PQToNits( float3 pq ) {
	const float3 p = pow( saturate( pq ), 1.0 / PQ_M2 );
	return PQ_MAX_NITS * pow( max( p - PQ_C1, 0.0 ) / ( PQ_C2 - PQ_C3 * p ), 1.0 / PQ_M1 );
}

// The output for an HDR display is sRGB-encoded with 1.0 at uiWhiteNits and the same curve above it,
// so what the UI and the FX blend over it looks as in SDR.
float3 OutputToNits( float3 encoded, float uiWhiteNits ) {
	return SRGBToLinear( max( encoded, 0.0 ) ) * uiWhiteNits;
}

float3 NitsToOutput( float3 nits, float uiWhiteNits ) {
	return LinearToSRGB( max( nits, 0.0 ) / uiWhiteNits );
}
