// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// The traced shadows into the HDR scene's viewport: the blend multiplies the colour by what is left of it, as
// internal/rtShadowRatio.hlsl found it, r_rtReference averaged it (R18) or, NRD=1, SIGMA left it (its packed output,
// rows from the top). r_rtDebug 6 puts that in the colour's place, blue where no traced light reaches. The write
// mask keeps the scene's alpha.

#if NRD
#include "../include/srgb.hlsli"
#include "../include/nrd/NRD.hlsli"
#endif

cbuffer ApplyParms : register( b1 ) {
	int2 first;				// the viewport's first pixel in the scene
	uint ratioSrv;			// rgb what is left; NRD=1 OUT_SHADOW_TRANSLUCENCY
	float show;				// 0, or preExposure: a picture in the scene's place
	uint reachSrv;			// a the unshadowed luminance: internal/rtShadowRatio.hlsl's
	uint rows;				// NRD=1: the viewport's height
	uint unused0;
	uint unused1;
};

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	Texture2D<float4> ratio = ResourceDescriptorHeap[ratioSrv];
	const int2 at = int2( position.xy ) - first;
#if NRD
	// as the RGBA16F texture of the unpack pass this replaces held it
	const float4 shadow = SIGMA_BackEnd_UnpackShadow( ratio.Load( int3( at.x, int( rows ) - 1 - at.y, 0 ) ) );
	const float3 left = saturate( HalfStored( float4( shadow.yzw, 1.0 ) ).rgb );
#else
	const float3 left = saturate( ratio.Load( int3( at, 0 ) ).rgb );
#endif
	if ( show > 0.0 ) {
		Texture2D<float4> reach = ResourceDescriptorHeap[reachSrv];
		return float4( ( ( reach.Load( int3( at, 0 ) ).a > 0.0 ) ? left : float3( 0.0, 0.0, 0.25 ) ) * show, 0.0 );
	}
	return float4( left, 0.0 );
}
