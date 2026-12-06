// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	The reflections (R20) into the HDR scene's viewport: what a pixel's rays met, as internal/rtReflect.hlsl or the
	filters after it leave it, times the surface's part: Schlick's Fresnel about the G-buffer's normal and the fade
	toward the roughest that reflects (include/rtReflection.hlsli), times the scale and preExposure. The blend adds
	it, or puts it in place of the colour (r_rtDebug 5); the write mask keeps the scene's alpha. A pixel whose
	G-buffer reflects nothing adds nothing, whatever the filters kept there.
	NRD=1 reads REBLUR_SPECULAR's output (rows from the top) for a glossy pixel, the frame's ray for a mirror.
*/

#include "../include/srgb.hlsli"
#include "../include/gbuffer.hlsli"
#include "../include/rtView.hlsli"
#include "../include/rtReflection.hlsli"
#if NRD
#include "../include/nrd/NRD.hlsli"
#endif

cbuffer CompositeParms : register( b1 ) {
	float4 clipToWorld[4];		// rows: GL's clip space to world
	float4 origin;				// xyz the eye
	float4 viewport;			// x, y, width, height in the scene
	float4 limits;				// x the roughness that reflects nothing, y the fade below it, z the scale times preExposure
	int2 first;					// the reflection's first pixel in the scene
	uint reflectionSrv;			// NRD=1 OUT_SPEC_RADIANCE_HITDIST
	uint depthSrv;
	uint normalSrv;				// GB0
	uint materialSrv;			// GB1
	uint rows;					// NRD=1: the reflection's height
	uint flags;					// NRD=1: bit 0 the frame's rays are there
	uint raysSrv;				// NRD=1: rt reflect's
	uint normalRoughnessSrv;	// NRD=1: NRD's guide, which tells a glossy pixel from a mirror
	uint idSrv;					// GB4
	uint unused;
};

#if NRD
// What the unpack pass this replaces stored as RGBA16F: a glossy pixel's filtered radiance, a mirror's ray as it
// is, and without the frame's rays nothing in a mirror.
float3 NrdReflection( Texture2D<float4> denoised, int2 texel ) {
	Texture2D<float4> normalRoughness = ResourceDescriptorHeap[normalRoughnessSrv];
	const int3 nrdTexel = int3( texel.x, int( rows ) - 1 - texel.y, 0 );
	float materialId;
	NRD_FrontEnd_UnpackNormalAndRoughness( normalRoughness.Load( nrdTexel ), materialId );
	float3 radiance = float3( 0.0, 0.0, 0.0 );
	if ( materialId >= 0.5 ) {
		radiance = REBLUR_BackEnd_UnpackRadianceAndNormHitDist( denoised.Load( nrdTexel ) ).rgb;
	} else if ( ( flags & 1u ) != 0 ) {
		Texture2D<float4> rays = ResourceDescriptorHeap[raysSrv];
		const float4 ray = rays.Load( int3( texel, 0 ) );
		radiance = ( ray.a == RT_REFLECT_MIRROR ) ? ray.rgb : float3( 0.0, 0.0, 0.0 );
	}
	return HalfStored( float4( max( radiance, 0.0 ), 0.0 ) ).rgb;
}
#endif

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	Texture2D<float4> materialMap = ResourceDescriptorHeap[materialSrv];
	Texture2D<uint> idMap = ResourceDescriptorHeap[idSrv];
	const int2 pixel = int2( position.xy );
	float4 material = materialMap.Load( int3( pixel, 0 ) );
	material.rgb = GBufferReflectedF0( material.rgb, idMap.Load( int3( pixel, 0 ) ) );
	RtView eye;
	eye.clipToWorld = clipToWorld;
	eye.eye = origin.xyz;
	eye.viewport = viewport;
	eye.depthSrv = depthSrv;
	const float depth = RtDepthAt( eye, pixel );
	const float weight = RtReflectWeight( material.a, limits.xy );
	if ( depth >= 1.0 || weight <= 0.0 || !any( material.rgb > 0.0 ) ) {
		return float4( 0.0, 0.0, 0.0, 0.0 );
	}
	Texture2D<float4> reflection = ResourceDescriptorHeap[reflectionSrv];
	Texture2D<float2> normalMap = ResourceDescriptorHeap[normalSrv];
	const float3 normal = DecodeOctahedral( normalMap.Load( int3( pixel, 0 ) ) );
	const float3 view = normalize( RtPositionAt( eye, pixel, depth ) - origin.xyz );
	const float3 fresnel = RtReflectFresnel( material.rgb, material.a, dot( -view, normal ) );
#if NRD
	const float3 reflected = NrdReflection( reflection, pixel - first );
#else
	const float3 reflected = reflection.Load( int3( pixel - first, 0 ) ).rgb;
#endif
	const float3 c = reflected * fresnel * ( weight * limits.z );
	return float4( min( max( c, 0.0 ), HALF_MAX ), 0.0 );
}
