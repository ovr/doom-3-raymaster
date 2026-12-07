// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R23: the lights that trace their shadows, for every pixel at once. A pixel whose G-buffer id names a record of
	the GPU scene without GBUFFER_ID_NO_REFLECT and GBUFFER_ID_FORWARD takes the lights of its cluster
	(include/lightClusters.hlsli) that cast shadows, are not ambient and have no spectrum, each as interaction_rt.hlsl
	gives it, and adds to the two targets interaction_rt draws to:

	  SV_Target0  the scene: what the lights add, unshadowed; alpha 1 where a light's bounds hold the pixel,
	              which the scene's MAX blend of alpha keeps as an interaction does
	  SV_Target1  the light target: what a caster of the GPU scene takes of it, a NRD's penumbra sum

	The surface is the G-buffer's: the albedo and F0 hold the stage colours already, and RB_ColorParm decodes the
	light's colour times the stage's as one, so each term is scaled by decode( light x stage ) / decode( stage )
	with the stage colours of the material record. Per pixel what interaction.hlsli does per vertex: the light
	and half vectors, so a large triangle near a light has its highlight at the mirror point. F0 does not say how
	much of it is a metal's: a material with a metalness map and no specular stage takes all of it as the metal's
	(exact), one with both as the specular stage's.
*/

#include "../include/gbuffer.hlsli"
#include "../include/lightClusters.hlsli"
#include "../include/pbr.hlsli"
#include "../include/rtLighting.hlsli"
#include "../include/rtNoise.hlsli"
#include "../include/rtView.hlsli"

cbuffer ScreenLightParms : register( b1 ) {
	float4 clipToWorld[4];		// rows: GL's clip space to world
	float4 origin;				// xyz the eye, w the radians per pixel
	float4 viewport;			// x, y, width, height in the scene
	float2 projection;			// GL's [10] and [14]
	float nearDepth;
	float preExposure;
	float penumbraScale;		// rtShadowSettings_t::PENUMBRA_SCALE for NRD, else 0
	float leastLight;			// no ray for a light that adds less to every channel
	uint noiseSequence;
	uint numLights;
	uint tlasSrv;
	uint recordsSrv;
	uint instancesSrv;
	uint verticesSrv;
	uint indexesSrv;
	uint skinnedSrv;
	uint sceneMaterialsSrv;
	uint lightsSrv;
	uint clustersSrv;
	uint words;
	uint2 tiles;
	uint depthSrv;
	uint normalSrv;				// GB0
	uint materialSrv;			// GB1
	uint albedoSrv;				// GB3
	uint idSrv;					// GB4
	uint noiseSrv;
	uint linearSampler;
	uint clampSampler;
	uint frameVerticesSrv;		// R27
	uint frameIndexesSrv;
};

// world units: SIGMA_FrontEnd_PackPenumbra's most
static const float PENUMBRA_MOST = 32768.0;
static const uint LIGHT_FLAGS = 136;	// gpuSceneLight_t::flags
static const uint LIGHT_INDEX = 108;	// boundsMin.w: the light's index in the world
static const uint MATERIAL_COLORS = 112;

// decode( light x stage ) / decode( stage ): 0 where the stage has no colour, the surface has none there either
float3 StageFactor( float3 lightColor, float3 stageColor ) {
	const float3 stage = SRGBToLinear( stageColor );
	const float3 both = SRGBToLinear( lightColor * stageColor );
	return float3( stage.r > 0.0 ? both.r / stage.r : 0.0, stage.g > 0.0 ? both.g / stage.g : 0.0, stage.b > 0.0 ? both.b / stage.b : 0.0 );
}

void Shade( int2 pixel, uint record, out float4 lit, out float4 blocked ) {
	lit = float4( 0.0, 0.0, 0.0, 0.0 );
	blocked = float4( 0.0, 0.0, 0.0, 0.0 );
	RtView eye;
	eye.clipToWorld = clipToWorld;
	eye.eye = origin.xyz;
	eye.viewport = viewport;
	eye.depthSrv = depthSrv;
	const float depth = RtDepthAt( eye, pixel );
	if ( depth >= 1.0 ) {
		return;
	}
	Texture2D<float2> normalMap = ResourceDescriptorHeap[normalSrv];
	Texture2D<float4> materialMap = ResourceDescriptorHeap[materialSrv];
	Texture2D<float4> albedoMap = ResourceDescriptorHeap[albedoSrv];
	const float3 position = RtPositionAt( eye, pixel, depth );
	const float3 normal = DecodeOctahedral( normalMap.Load( int3( pixel, 0 ) ) );
	const float4 material = materialMap.Load( int3( pixel, 0 ) );
	const float3 albedo = albedoMap.Load( int3( pixel, 0 ) ).rgb;
	const float eyeDistance = length( origin.xyz - position );
	const float3 toEye = ( origin.xyz - position ) / max( eyeDistance, 1e-6 );
	// the side of the surface the eye sees
	float3 side = RtDepthNormal( eye, pixel, depth, position );
	side = ( dot( side, toEye ) < 0.0 ) ? -side : side;
	const float footprint = eyeDistance * origin.w / max( dot( side, toEye ), 0.25 );

	ByteAddressBuffer records = ResourceDescriptorHeap[recordsSrv];
	ByteAddressBuffer materials = ResourceDescriptorHeap[sceneMaterialsSrv];
	const uint3 geometry = records.Load3( ( record - 1 ) * RT_GEOMETRY_BYTES + 16 );
	const uint materialAt = geometry.z * RT_MATERIAL_BYTES;
	const uint materialFlags = materials.Load( materialAt );
	const bool rough = ( materialFlags & RT_MAT_ROUGHNESS ) != 0;
	const float3 diffuseStage = asfloat( materials.Load3( materialAt + MATERIAL_COLORS ) );
	const float3 specularStage = asfloat( materials.Load3( materialAt + MATERIAL_COLORS + 16 ) );
	const bool metal = ( materialFlags & RT_MAT_METALNESS ) != 0 && !any( specularStage > 0.0 );
	const uint mask = RtShadowMask( geometry.x );

	RtHeap heap;
	heap.tlas = tlasSrv;
	heap.records = recordsSrv;
	heap.materials = sceneMaterialsSrv;
	heap.instances = instancesSrv;
	heap.vertices = verticesSrv;
	heap.indexes = indexesSrv;
	heap.skinned = skinnedSrv;
	heap.frameVertices = frameVerticesSrv;
	heap.frameIndexes = frameIndexesSrv;

	ByteAddressBuffer lights = ResourceDescriptorHeap[lightsSrv];
	ByteAddressBuffer clusters = ResourceDescriptorHeap[clustersSrv];
	SamplerState clampState = SamplerDescriptorHeap[clampSampler];
	const float viewDepth = LightClusterViewDepth( depth, projection );
	const uint offset = LightClusterOffset( pixel - int2( viewport.xy ), viewDepth, nearDepth, tiles, words );
	for ( uint word = 0; word < words; word++ ) {
		const uint own = clusters.Load( offset + word * 4 );
		// the wave walks its pixels' lights together, one light at a time: its loads are scalar, its rays coherent
		uint bits = WaveActiveBitOr( own );
		while ( bits != 0 ) {
			const uint bit = firstbitlow( bits );
			bits &= bits - 1;
			if ( ( own & ( 1u << bit ) ) == 0 ) {
				continue;
			}
			const uint index = word * 32 + bit;
			const uint at = index * RT_LIGHT_BYTES;
			const uint flags = lights.Load( at + LIGHT_FLAGS );
			if ( ( flags & RT_LIGHT_SHADOWS ) == 0 || ( flags & ( RT_LIGHT_AMBIENT | RT_LIGHT_SPECTRUM ) ) != 0 || !RtLightHolds( lightsSrv, index, position ) ) {
				continue;
			}
			// an interaction writes 1 over all it covers
			lit.a = 1.0;
			const RtLight light = RtLoadLight( lightsSrv, index );
			const float4 p = float4( position, 1.0 );
			const float q = dot( p, light.project[2] );
			const float f = dot( p, light.project[3] );
			if ( q <= 0.0 || f < 0.0 || f > 1.0 ) {
				continue;
			}
			const float2 st = float2( dot( p, light.project[0] ), dot( p, light.project[1] ) ) / q;
			if ( any( st < 0.0 ) || any( st > 1.0 ) ) {
				continue;
			}
			const float3 toLight = normalize( light.origin - position );
			const float nDotL = dot( toLight, normal );
			if ( nDotL <= 0.0 ) {
				continue;
			}
			Texture2D<float4> projectionMap = ResourceDescriptorHeap[NonUniformResourceIndex( light.projection )];
			Texture2D<float4> falloffMap = ResourceDescriptorHeap[NonUniformResourceIndex( light.falloff )];
			const float3 filter = SRGBToLinear( projectionMap.SampleLevel( clampState, st, 0.0 ).rgb )
				* SRGBToLinear( falloffMap.SampleLevel( clampState, float2( f, 0.5 ), 0.0 ).rgb );
			const float3 halfVector = normalize( toLight + toEye );
			const float hDotN = dot( halfVector, normal );
			const float lobe = rough ? PbrLobe( material.a, saturate( hDotN ), saturate( dot( halfVector, toLight ) ) ) : pow( abs( hDotN ), 10.0 );
			const float3 diffuseFactor = StageFactor( light.color, diffuseStage );
			const float3 specularFactor = metal ? diffuseFactor * PBR_METAL_SPECULAR : StageFactor( 2.0 * light.color, specularStage );
			const float3 color = max( ( albedo * diffuseFactor + material.rgb * lobe * specularFactor ) * nDotL * filter, 0.0 ) * preExposure;
			lit.rgb += color;
			if ( !( max( max( color.r, color.g ), color.b ) > leastLight ) ) {
				continue;
			}
			// each light its own points of the disk, as RB_DrawTracedLights numbers them
			const uint noiseIndex = noiseSequence + 97 * uint( asfloat( lights.Load( at + LIGHT_INDEX ) ) );
			const float2 disk = RtDisk( RtNoise( noiseSrv, uint2( pixel ), noiseIndex ) ) * light.radius;
			if ( penumbraScale > 0.0 ) {
				float occluder, emitter;
				if ( RtDiskOccluder( heap, position, side, light.origin, light.radius, disk, footprint, linearSampler, mask, occluder, emitter ) ) {
					const float penumbra = min( light.radius * occluder / max( emitter - occluder, 1e-4 ), PENUMBRA_MOST );
					blocked += float4( color, dot( color, float3( 0.2126, 0.7152, 0.0722 ) ) * penumbra * penumbraScale );
				}
			} else if ( RtDiskOccluded( heap, position, side, light.origin, light.radius, disk, footprint, linearSampler, mask ) ) {
				blocked.rgb += color;
			}
		}
	}
}

struct ScreenLightOut {
	float4 lit : SV_Target0;
	float4 blocked : SV_Target1;
};

// A pixel that takes nothing is discarded: the blend reads and writes only the pixels the lights reach. A discard
// does not end the lane, so it comes after the shading, which only the pixels with a record enter; no helper lane,
// which may lie past the viewport, in another tile's clusters.
ScreenLightOut PSMain( float4 position : SV_Position ) {
	const int2 pixel = int2( position.xy );
	Texture2D<uint> idMap = ResourceDescriptorHeap[idSrv];
	const uint surface = idMap.Load( int3( pixel, 0 ) );
	const uint record = surface & ( ( 1u << GBUFFER_ID_RECORD_BITS ) - 1u );
	ScreenLightOut result = ( ScreenLightOut )0;
	if ( !IsHelperLane() && record != 0 && ( surface & ( GBUFFER_ID_NO_REFLECT | GBUFFER_ID_FORWARD ) ) == 0 && numLights > 0 ) {
		Shade( pixel, record, result.lit, result.blocked );
	}
	if ( !any( result.lit != 0.0 ) && !any( result.blocked != 0.0 ) ) {
		discard;
	}
	result.lit = min( result.lit, 65504.0 );
	result.blocked = min( result.blocked, 65504.0 );
	return result;
}
