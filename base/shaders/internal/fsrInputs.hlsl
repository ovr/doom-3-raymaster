// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	FSR's inputs (d3d12_Fsr.h): a thread per pixel of the drawn view, written as FFX reads them, from (0, 0) with the
	rows top down; the scene's rows count up from the bottom (GL's), so the thread of row y reads the view's row
	height - 1 - y.

	  colour    the scene, decoded where the gamma composite still holds its sRGB encoding
	  depth     1 - near / distance (an infinite far plane, FFX's): the scene's 0.9995 - near / distance plus DEPTH_SHIFT,
	            1 where nothing was drawn
	  motion    pixels from here to where the point was the frame before, +y down: GB2 where GB3 says something was
	            drawn, else the camera's reprojection of the depth (1 a direction)
	  reactive  where the stencil has the responsive mask: as much as the marked draws changed the pixel (TAA's
	            measure, taa.hlsl), times reactive
	  exposure  EyeAdaptation's exposure: radiance times it is what the tonemap sees; 1 before the first one is written
*/

#include "../include/gbuffer.hlsli"
#include "../include/srgb.hlsli"

cbuffer FsrInputsParms : register( b0 ) {
	float4 reprojection[4];	// rows: this frame's clip space without the jitter to the frame before's
	int4 inputRect;			// x, y, width, height of the drawn view in the scene
	int4 gammaRect;			// left, top, right, bottom (exclusive): the scene holds the sRGB encoding there
	uint flags;
	uint sceneSrv;
	uint depthSrv;
	uint motionSrv;			// GB2
	uint albedoSrv;			// GB3
	uint stencilSrv;		// the depth's stencil plane, with FSR_RESPONSIVE
	uint baseSrv;			// with FSR_RESPONSIVE_BASE: the scene before the marked draws, encoded as the scene
	uint eyeSrv;			// EyeAdaptation (include/exposure.hlsli)
	uint colorUav;
	uint depthUav;
	uint motionUav;
	uint reactiveUav;		// with FSR_RESPONSIVE
	uint exposureUav;
	float reactive;			// the reactive mask's most
	float lumaScale;		// exposure / preExposure: the luma the tonemap will see
	uint unused;
};

static const uint FSR_ENCODED = 1u;
static const uint FSR_GBUFFER = 2u;
static const uint FSR_RESPONSIVE = 4u;
static const uint FSR_RESPONSIVE_BASE = 8u;
static const uint RESPONSIVE_BIT = 0x01u;			// D3D12_TAA_RESPONSIVE_STENCIL
// taa.hlsl's measure of the change the marked draws made
static const float RESPONSIVE_THRESHOLD = 0.02;
static const float RESPONSIVE_GAIN = 4.0;
static const float RESPONSIVE_DIMMEST = 0.1;
// GL's projection has -0.999 where FFX's infinite one has -1
static const float DEPTH_SHIFT = 0.0005;

// A NaN or an infinity would stay in FSR's history for good.
float4 Finite( float4 c ) {
	return select( isfinite( c ), c, float4( 0.0, 0.0, 0.0, 0.0 ) );
}

// A texel of the scene as the decode pass would store it.
float4 Decoded( float4 c, int2 pixel ) {
	if ( ( flags & FSR_ENCODED ) != 0 && all( pixel >= gammaRect.xy ) && all( pixel < gammaRect.zw ) ) {
		c = HalfStored( float4( SRGBToLinear( c.rgb ), c.a ) );
	}
	return Finite( c );
}

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( id.xy >= uint2( inputRect.zw ) ) ) {
		return;
	}
	const int2 pixel = inputRect.xy + int2( id.x, inputRect.w - 1 - int( id.y ) );
	Texture2D<float4> scene = ResourceDescriptorHeap[sceneSrv];
	const float4 color = Decoded( scene.Load( int3( pixel, 0 ) ), pixel );
	Texture2D<float> depthMap = ResourceDescriptorHeap[depthSrv];
	const float depth = depthMap.Load( int3( pixel, 0 ) );

	// this frame's position less the frame before's, pixels +y up, as GB2
	float2 motion = 0.0;
	bool byMotion = false;
	if ( ( flags & FSR_GBUFFER ) != 0 && depth < 1.0 ) {
		Texture2D<float4> albedoMap = ResourceDescriptorHeap[albedoSrv];
		if ( GBufferDrawn( albedoMap.Load( int3( pixel, 0 ) ).a ) ) {
			Texture2D<float2> motionMap = ResourceDescriptorHeap[motionSrv];
			motion = motionMap.Load( int3( pixel, 0 ) );
			byMotion = true;
		}
	}
	if ( !byMotion ) {
		const float2 ndc = ( float2( pixel - inputRect.xy ) + 0.5 ) / float2( inputRect.zw ) * 2.0 - 1.0;
		const float4 clip = float4( ndc, min( depth, 1.0 ) * 2.0 - 1.0, 1.0 );
		const float4 prevClip = float4( dot( reprojection[0], clip ), dot( reprojection[1], clip ), dot( reprojection[2], clip ),
			dot( reprojection[3], clip ) );
		const float2 prevNdc = ( prevClip.w > 0.0 ) ? prevClip.xy / prevClip.w : ndc;
		motion = ( ndc - prevNdc ) * 0.5 * float2( inputRect.zw );
	}

	RWTexture2D<float4> colorOut = ResourceDescriptorHeap[colorUav];
	RWTexture2D<float> depthOut = ResourceDescriptorHeap[depthUav];
	RWTexture2D<float2> motionOut = ResourceDescriptorHeap[motionUav];
	colorOut[id.xy] = color;
	depthOut[id.xy] = min( depth + DEPTH_SHIFT, 1.0 );
	motionOut[id.xy] = float2( -motion.x, motion.y );

	if ( ( flags & FSR_RESPONSIVE ) != 0 ) {
		float responsive = 0.0;
		Texture2D<uint2> stencilMap = ResourceDescriptorHeap[stencilSrv];
		if ( ( stencilMap.Load( int3( pixel, 0 ) ).g & RESPONSIVE_BIT ) != 0 ) {
			responsive = 1.0;
			if ( ( flags & FSR_RESPONSIVE_BASE ) != 0 ) {
				Texture2D<float4> baseMap = ResourceDescriptorHeap[baseSrv];
				const float3 before = Decoded( baseMap.Load( int3( pixel, 0 ) ), pixel ).rgb;
				const float3 change = abs( color.rgb - before );
				const float3 peak = max( color.rgb, before );
				const float relative = max( change.r, max( change.g, change.b ) )
					/ max( max( peak.r, max( peak.g, peak.b ) ), RESPONSIVE_DIMMEST / max( lumaScale, 1e-6 ) );
				responsive = saturate( ( relative - RESPONSIVE_THRESHOLD ) * RESPONSIVE_GAIN );
			}
		}
		RWTexture2D<float> reactiveOut = ResourceDescriptorHeap[reactiveUav];
		reactiveOut[id.xy] = responsive * reactive;
	}
	if ( all( id.xy == 0 ) ) {
		ByteAddressBuffer eye = ResourceDescriptorHeap[eyeSrv];
		RWTexture2D<float> exposureOut = ResourceDescriptorHeap[exposureUav];
		// EyeAdaptation starts zeroed, and this frame's adaptation writes it after this pass
		const float exposure = asfloat( eye.Load( 0 ) );
		exposureOut[uint2( 0, 0 )] = ( exposure > 0.0 && isfinite( exposure ) ) ? exposure : 1.0;
	}
}
