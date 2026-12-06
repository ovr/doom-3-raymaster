// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R24: a fog light, or a stage of a blend light, over the depth. A pixel whose G-buffer id names a record of the
	GPU scene without GBUFFER_ID_NO_FOG and whose point lies in the light's volume takes what fog.hlsl or
	blendlight.hlsl give that point; any other is discarded and stays the light's draws. The scene is in the gamma
	phase: no colour decodes, and radiance is exposed through sRGB as SceneOutput does (preExposure 1 for a factor).
	The maps are read with their own samplers at the gradients the surface's draw would take, from the depth's steps
	along its plane (RtDepthSteps): one pixel of an edge takes its own side's, not the gap's.
*/

#include "../include/gbuffer.hlsli"
#include "../include/rtView.hlsli"
#include "../include/srgb.hlsli"

cbuffer ScreenFogParms : register( b1 ) {
	float4 clipToWorld[4];		// rows: GL's clip space to world
	float4 origin;				// xyz the eye
	float4 viewport;			// x, y, width, height in the scene
	float4 texGen[4];			// screenFog_t::texGen
	float4 volume[4];			// screenFog_t::volume
	float4 color;
	float preExposure;
	uint depthSrv;
	uint idSrv;
	uint image0Srv;
	uint image1Srv;
	uint image0Sampler;
	uint image1Sampler;
	uint blendLight;
};

// world units: a point this far out of the volume still takes the light, as a floor flush with its side would
// flicker in and out of it; the light's draws take a surface that touches the volume whole
static const float VOLUME_MARGIN = 1.0;

float2 Projected( float4 p ) {
	return float2( dot( p, texGen[0] ), dot( p, texGen[1] ) ) / dot( p, texGen[2] );
}

float2 Planar( float4 p, uint s, uint t ) {
	return float2( dot( p, texGen[s] ), dot( p, texGen[t] ) );
}

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	const int2 pixel = int2( position.xy );
	Texture2D<uint> ids = ResourceDescriptorHeap[idSrv];
	const uint id = ids.Load( int3( pixel, 0 ) );
	if ( ( id & ( ( 1u << GBUFFER_ID_RECORD_BITS ) - 1u ) ) == 0 || ( id & GBUFFER_ID_NO_FOG ) != 0 ) {
		discard;
	}
	RtView eye;
	eye.clipToWorld = clipToWorld;
	eye.eye = origin.xyz;
	eye.viewport = viewport;
	eye.depthSrv = depthSrv;
	const float depth = RtDepthAt( eye, pixel );
	if ( depth >= 1.0 ) {
		discard;
	}
	const float4 p = float4( RtPositionAt( eye, pixel, depth ), 1.0 );
	const float q = dot( p, volume[2] );
	const float f = dot( p, volume[3] );
	if ( q <= 0.0 ) {
		discard;
	}
	// the margin in the volume's coordinates: by the gradients of S / Q, T / Q and the falloff
	const float2 st = float2( dot( p, volume[0] ), dot( p, volume[1] ) ) / q;
	const float2 margin = VOLUME_MARGIN * float2( length( volume[0].xyz - st.x * volume[2].xyz ), length( volume[1].xyz - st.y * volume[2].xyz ) ) / q;
	const float fMargin = VOLUME_MARGIN * length( volume[3].xyz );
	if ( f < -fMargin || f > 1.0 + fMargin || any( st < -margin ) || any( st > 1.0 + margin ) ) {
		discard;
	}
	float3 alongX, alongY;
	RtDepthSteps( eye, pixel, depth, p.xyz, alongX, alongY );
	const float4 px = p + float4( alongX, 0.0 );
	const float4 py = p + float4( alongY, 0.0 );
	Texture2D<float4> image0 = ResourceDescriptorHeap[image0Srv];
	Texture2D<float4> image1 = ResourceDescriptorHeap[image1Srv];
	SamplerState sampler0 = SamplerDescriptorHeap[image0Sampler];
	SamplerState sampler1 = SamplerDescriptorHeap[image1Sampler];
	float4 c;
	if ( blendLight != 0 ) {
		const float2 uv = Projected( p );
		const float2 falloff = float2( dot( p, texGen[3] ), 0.5 );
		c = image0.SampleGrad( sampler0, uv, Projected( px ) - uv, Projected( py ) - uv )
			* image1.SampleGrad( sampler1, falloff, float2( dot( alongX, texGen[3].xyz ), 0.0 ), float2( dot( alongY, texGen[3].xyz ), 0.0 ) );
	} else {
		// fog.hlsl's fogEnterUV is ( T1 S, T1 T ): texGen[3], texGen[2]
		const float2 uv0 = Planar( p, 0, 1 );
		const float2 uv1 = Planar( p, 3, 2 );
		c = image0.SampleGrad( sampler0, uv0, Planar( px, 0, 1 ) - uv0, Planar( py, 0, 1 ) - uv0 )
			* image1.SampleGrad( sampler1, uv1, Planar( px, 3, 2 ) - uv1, Planar( py, 3, 2 ) - uv1 );
	}
	c *= color;
	c.rgb = max( c.rgb, 0.0 );
	if ( preExposure != 1.0 ) {
		c.rgb = LinearToSRGB( SRGBToLinear( c.rgb ) * preExposure );
	}
	return float4( min( c.rgb, 65504.0 ), saturate( c.a ) );
}
