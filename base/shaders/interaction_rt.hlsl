// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	interaction.hlsl with a traced shadow, between BeginTracedLights and EndTracedLights (R16): the light's
	colour goes to the scene unshadowed, as interaction.hlsl gives it, and to the light target where a caster
	of the GPU scene stands between the pixel and the light. The sum of the second over the sum of the first
	is the part of the pixel's light that the shadows take, whatever the number of lights.

	The light is a disk of radius rpRtLight.w that faces the pixel: one ray per pixel toward a point of it
	(include/rtNoise.hlsli) gives a penumbra once the rays of many pixels or frames are averaged. The ray ends
	a radius short of the disk, so what a lamp is mounted on does not shadow it. Radius 0 is the hard shadow
	of a point, as id's stencil volumes drew it: the ray starts on the side of the surface that the eye sees and stops at
	the triangles that face away from the light (RtOccluded), so a surface with the light behind it shadows
	itself. While nothing may be traced (rtFlags) the light target gets nothing: the frame stays lit.
	RT_HARD (interaction_rt_hard.hlsl), in a view that is not the main one and on a translucent surface: no light
	target, the ray aims at the light's centre, ending a radius short of it as the others do, and a pixel it finds
	a caster for adds nothing.
	With rpRtShadow.z (NRD's SIGMA) the ray finds the caster nearest to the surface, and the alpha of the light target
	sums the radius of its penumbra (SIGMA_FrontEnd_PackPenumbra's for a local light) times the luminance it takes
	times rpRtShadow.z, for internal/nrdShadowPack.hlsl. No ray where the light adds less than rpRtShadow.w to
	every channel (rtShadowSettings_t::LEAST_LIGHT): the dim edges of a light trace nothing.
*/

#define INTERACTION_RT 1
#include "include/interaction.hlsli"
#include "include/rtDraw.hlsli"
#include "include/rtNoise.hlsli"

// world units: SIGMA_FrontEnd_PackPenumbra's most
static const float PENUMBRA_MOST = 32768.0;

struct PSOutput {
	float4 scene : SV_Target0;
#if !RT_HARD
	float4 lights : SV_Target1;
#endif
};

PSOutput PSMain( VSOutput input ) {
	// before any branch: the pixel's size on the surface, and the plane the surface lies in
	const float3 dx = ddx( input.worldPosition.xyz );
	const float3 dy = ddy( input.worldPosition.xyz );

	PSOutput output;
	output.scene = SceneOutput( InteractionColor( input ) );
#if !RT_HARD
	output.lights = float4( 0.0, 0.0, 0.0, 0.0 );
#endif
	// a helper lane's ray would hold up its wave for an output nobody reads: no derivative follows
	if ( !RtDrawValid() || !( max( max( output.scene.r, output.scene.g ), output.scene.b ) > rpRtShadow.w ) || IsHelperLane() ) {
		return output;
	}

	const float3 position = input.worldPosition.xyz;
	const float radius = rpRtLight.w;

	// the side of the surface the eye sees
	const float footprint = max( length( dx ), length( dy ) );
	float3 side = cross( dx, dy );
	const float area = length( side );
	side = ( area > 1e-16 ) ? side / area : normalize( input.toEye.xyz );
	side = ( dot( side, input.toEye.xyz ) < 0.0 ) ? -side : side;
#if RT_HARD
	if ( RtDiskOccluded( RtDrawHeap(), position, side, rpRtLight.xyz, radius, float2( 0.0, 0.0 ), footprint, rtSampler, uint( rpRtShadow.x ) ) ) {
		output.scene.rgb = float3( 0.0, 0.0, 0.0 );
	}
#else
	const float2 disk = RtDisk( RtNoise( rtNoise, uint2( input.position.xy ), uint( rpRtShadow.y ) ) ) * radius;
	if ( rpRtShadow.z > 0.0 ) {
		float occluder, emitter;
		if ( RtDiskOccluder( RtDrawHeap(), position, side, rpRtLight.xyz, radius, disk, footprint, rtSampler, uint( rpRtShadow.x ), occluder, emitter ) ) {
			const float penumbra = min( radius * occluder / max( emitter - occluder, 1e-4 ), PENUMBRA_MOST );
			output.lights = float4( output.scene.rgb, dot( output.scene.rgb, float3( 0.2126, 0.7152, 0.0722 ) ) * penumbra * rpRtShadow.z );
		}
	} else if ( RtDiskOccluded( RtDrawHeap(), position, side, rpRtLight.xyz, radius, disk, footprint, rtSampler, uint( rpRtShadow.x ) ) ) {
		output.lights = float4( output.scene.rgb, 0.0 );
	}
#endif
	return output;
}
