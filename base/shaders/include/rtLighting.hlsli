// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	A hit of the GPU scene lit as the linear phase lights a pixel (R13): interaction.hlsl and interactionAmbient.hlsl
	per light, the same decodes and modifiers, then the emissive stage added in linear. The lights are GpuScene.h's
	gpuSceneLight_t, 144 bytes, all of the scene's areas:

	  0    origin           xyz globalLightOrigin
	  16   project[4]       world planes: S, T and Q of the projection (texture matrix baked in), the falloff's S
	  80   color            r_lightScale times the stage's colour, gamma
	  96   boundsMin, Max   xyz; boundsMin.w the low 16 bits of the light's index in the world
	  128  projection, falloff, flags: views of 2D textures, gpuSceneLight_t::LIGHT_*
	  140  emitterRadius    of the disk at origin that emits, 0 a point

	A light reaches a point inside its bounds, its projection's [0, 1] square in front of it and its falloff's [0, 1]
	(the raster draws only what lies in the light's volume). Vertex colours are taken as white. The lights of a hit
	are those of its cell of the world grid (R30, include/lightGrid.hlsli) in the table's order, every one outside it:
	the same lights reach it either way.

	  RtShade         a mirror's image: the first maxLights that add light, each with a shadow ray toward its
	                  centre when it casts shadows
	  RtShadeSampled  a bounce or a glossy ray: one light for all that reach the hit, picked as often as it adds
	                  light, with a ray toward a point of its disk whatever it casts; a bounce without the highlight

	With the irradiance cache (R31, include/rtCache.hlsli) both add what the hit scatters on of the light that falls
	on it from the surfaces around: its albedo times the cache there.
*/

#ifndef RTLIGHTING_HLSLI
#define RTLIGHTING_HLSLI

#include "raytracing.hlsli"
#if RT_PBR
#include "pbr.hlsli"
#endif
#include "lightGrid.hlsli"
#include "rtCache.hlsli"
#include "srgb.hlsli"

static const uint RT_LIGHT_BYTES = 144;
static const uint RT_LIGHT_SHADOWS = 1u << 0;
static const uint RT_LIGHT_AMBIENT = 1u << 1;
static const uint RT_LIGHT_SPECTRUM = 1u << 2;

struct RtLight {
	float3	origin;
	float4	project[4];
	float3	color;
	float3	boundsMin;
	float3	boundsMax;
	uint	projection;
	uint	falloff;
	uint	flags;
	float	radius;
};

// What lights a hit.
struct RtLighting {
	uint	lights;			// the light buffer's raw view
	uint	numLights;
	uint	maxLights;
	bool	shadows;
	uint	linearSampler;	// repeating: the surface's textures
	uint	clampSampler;	// the lights' textures
	RtLightGrid	grid;
	RtCacheView	cache;
};

// The lights of a point: words of bits, from the grid's cell or every light.
struct RtLightWords {
	uint	at;			// the cell's first byte
	uint	count;
	bool	inGrid;
};

RtLightWords RtLightWordsAt( RtLighting lighting, float3 position ) {
	RtLightWords words;
	words.inGrid = LightGridCell( lighting.grid, position, words.at );
	words.count = words.inGrid ? lighting.grid.words : ( lighting.numLights + 31 ) / 32;
	return words;
}

uint RtLightWord( RtLighting lighting, RtLightWords words, uint word ) {
	if ( !words.inGrid ) {
		return LightGridAll( word, lighting.numLights );
	}
	ByteAddressBuffer grid = ResourceDescriptorHeap[lighting.grid.srv];
	return grid.Load( words.at + word * 4 );
}

RtLight RtLoadLight( uint lights, uint index ) {
	ByteAddressBuffer buffer = ResourceDescriptorHeap[lights];
	const uint at = index * RT_LIGHT_BYTES;
	RtLight light;
	light.origin = asfloat( buffer.Load3( at ) );
	[unroll]
	for ( uint i = 0; i < 4; i++ ) {
		light.project[i] = asfloat( buffer.Load4( at + 16 + i * 16 ) );
	}
	light.color = asfloat( buffer.Load3( at + 80 ) );
	light.boundsMin = asfloat( buffer.Load3( at + 96 ) );
	light.boundsMax = asfloat( buffer.Load3( at + 112 ) );
	const uint3 views = buffer.Load3( at + 128 );
	light.projection = views.x;
	light.falloff = views.y;
	light.flags = views.z;
	light.radius = asfloat( buffer.Load( at + 140 ) );
	return light;
}

// Whether a light's bounds hold a point: two loads, before the other eight of a light that may reach it.
bool RtLightHolds( uint lights, uint index, float3 position ) {
	ByteAddressBuffer buffer = ResourceDescriptorHeap[lights];
	const uint at = index * RT_LIGHT_BYTES;
	return !any( position < asfloat( buffer.Load3( at + 96 ) ) ) && !any( position > asfloat( buffer.Load3( at + 112 ) ) );
}

// A hit as the lights see it: its surface and the decodes of interaction.hlsl.
struct RtShaded {
	RtGeometry	g;
	RtSurface	s;
	float		footprint;		// world units of the ray's cone at the hit
	float3		localNormal;
	float3		diffuse;
	float3		specMap;
	float3		toView;			// toward the ray's origin, in the hit's object space
#if RT_PBR
	float		roughness;		// of its roughness map; below 0 without one
	float		metal;			// of its metalness map; 0 without one
#endif
};

// The pixel's cone of pixelSpread radians has come coneDistance before the ray's origin: its width at the hit is
// the textures' level.
RtShaded RtShadedOf( RtHeap heap, RtLighting lighting, RtGeometry g, RtHit hit, RayDesc ray, float coneDistance, float pixelSpread ) {
	RtShaded shaded;
	shaded.g = g;
	shaded.s = RtSurfaceOf( heap, g, hit.instanceIndex, hit.primitive, hit.barycentrics, hit.objectToWorld, hit.worldToObject );
	shaded.footprint = RtFootprint( coneDistance + hit.t, pixelSpread, ray.Direction, shaded.s.faceNormal );
	const float4 bump = RtSample( g, RT_TEXTURE_BUMP, shaded.s, shaded.footprint, lighting.linearSampler );
	float3 localNormal;
	localNormal.xy = bump.wy - 0.5;
	localNormal.z = sqrt( abs( dot( localNormal.xy, localNormal.xy ) - 0.25 ) );
	shaded.localNormal = normalize( localNormal );
	shaded.diffuse = SRGBToLinear( RtDiffuseMap( g, shaded.s, shaded.footprint, lighting.linearSampler ) );
	shaded.specMap = SRGBToLinear( RtSample( g, RT_TEXTURE_SPECULAR, shaded.s, shaded.footprint, lighting.linearSampler ).rgb );
	shaded.toView = normalize( mul( hit.worldToObject, float4( ray.Origin, 1.0 ) ) - shaded.s.objectPosition );
#if RT_PBR
	shaded.roughness = -1.0;
	shaded.metal = 0.0;
	if ( ( g.materialFlags & RT_MAT_ROUGHNESS ) != 0 ) {
		shaded.roughness = RtSampleMask( g, g.roughnessMap, shaded.s, shaded.footprint, lighting.linearSampler );
	}
	if ( ( g.materialFlags & RT_MAT_METALNESS ) != 0 ) {
		shaded.metal = RtSampleMask( g, g.metalnessMap, shaded.s, shaded.footprint, lighting.linearSampler );
	}
#endif
	return shaded;
}

// A light's projection times its falloff at a point; false where it does not reach.
bool RtLightFilter( RtLighting lighting, RtLight light, float3 position, out float3 filter ) {
	filter = float3( 0.0, 0.0, 0.0 );
	if ( any( position < light.boundsMin ) || any( position > light.boundsMax ) ) {
		return false;
	}
	const float4 p = float4( position, 1.0 );
	const float q = dot( p, light.project[2] );
	const float f = dot( p, light.project[3] );
	if ( q <= 0.0 || f < 0.0 || f > 1.0 ) {
		return false;
	}
	const float2 st = float2( dot( p, light.project[0] ), dot( p, light.project[1] ) ) / q;
	if ( any( st < 0.0 ) || any( st > 1.0 ) ) {
		return false;
	}
	SamplerState clampSampler = SamplerDescriptorHeap[lighting.clampSampler];
	Texture2D<float4> projectionMap = ResourceDescriptorHeap[NonUniformResourceIndex( light.projection )];
	Texture2D<float4> falloffMap = ResourceDescriptorHeap[NonUniformResourceIndex( light.falloff )];
	filter = SRGBToLinear( projectionMap.SampleLevel( clampSampler, st, 0.0 ).rgb )
		* SRGBToLinear( falloffMap.SampleLevel( clampSampler, float2( f, 0.5 ), 0.0 ).rgb );
	return true;
}

// What a light adds at the hit before any shadow, 0 where it does not reach: interaction.hlsl in the hit's object
// space, per pixel what its vertex program does per vertex. highlight: with the specular term.
float3 RtLit( RtLighting lighting, RtHit hit, RtShaded shaded, RtLight light, bool highlight ) {
	const RtSurface s = shaded.s;
	float3 filter;
	if ( !RtLightFilter( lighting, light, s.position, filter ) ) {
		return float3( 0.0, 0.0, 0.0 );
	}

	const float3 toLight = mul( hit.worldToObject, float4( light.origin, 1.0 ) ) - s.objectPosition;
	const float3 tangentToLight = float3( dot( s.objectTangent, toLight ), dot( s.objectBinormal, toLight ), dot( s.objectNormal, toLight ) );
	const bool ambient = ( light.flags & RT_LIGHT_AMBIENT ) != 0;
	const float3 lightVector = normalize( ambient ? float3( 0.5, 9.5 - 0.385, 0.8925 ) : tangentToLight );
	const float3 halfAngle = normalize( toLight ) + shaded.toView;
	const float3 tangentHalfAngle = normalize( float3( dot( s.objectTangent, halfAngle ), dot( s.objectBinormal, halfAngle ),
		dot( s.objectNormal, halfAngle ) ) );
	const float specular = pow( abs( dot( tangentHalfAngle, shaded.localNormal ) ), 10.0 );	// an even power, as GL's pow
	// RB_ColorParm decodes the modifier as one colour: the light's times the stage's
	const float3 diffuseModifier = SRGBToLinear( light.color * shaded.g.colors[0].rgb );
	// an ambient light draws with a black specular map (RB_DrawSingleInteraction)
	const float3 specularModifier = ( ambient || !highlight ) ? float3( 0.0, 0.0, 0.0 ) : SRGBToLinear( 2.0 * light.color * shaded.g.colors[1].rgb );
#if RT_PBR
	if ( ( shaded.g.materialFlags & ( RT_MAT_ROUGHNESS | RT_MAT_METALNESS ) ) != 0 ) {
		// interaction.hlsli's PBR: GGX for a roughness map, a metal's reflection in its own colour
		float lobe = specular;
		if ( shaded.roughness >= 0.0 ) {
			lobe = PbrLobe( shaded.roughness, saturate( dot( tangentHalfAngle, shaded.localNormal ) ), saturate( dot( tangentHalfAngle, lightVector ) ) );
		}
		// an ambient light reads no mask in the raster; without the highlight a metal scatters its colour, or it would bounce none
		const float metal = ( ambient || !highlight ) ? 0.0 : shaded.metal;
		float3 diffuseColor = shaded.diffuse * diffuseModifier;
		const float3 specularTint = lerp( shaded.specMap * specularModifier, diffuseColor * PBR_METAL_SPECULAR, metal );
		diffuseColor *= 1.0 - metal;
		return max( ( diffuseColor + specularTint * lobe ) * dot( lightVector, shaded.localNormal ) * filter, 0.0 );
	}
#endif
	return max( ( shaded.diffuse * diffuseModifier + shaded.specMap * specular * specularModifier ) * dot( lightVector, shaded.localNormal ) * filter, 0.0 );
}

// An unlit stage adds in gamma over the lights in the raster; here its linear value.
float3 RtEmitted( RtLighting lighting, RtShaded shaded ) {
	if ( !any( shaded.g.colors[2].rgb > 0.0 ) ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	return SRGBToLinear( RtSample( shaded.g, RT_TEXTURE_EMISSIVE, shaded.s, shaded.footprint, lighting.linearSampler ).rgb * shaded.g.colors[2].rgb );
}

// What a hit scatters on of the light that falls on it from the surfaces around: its diffuse colour, at most
// RT_CACHE_MOST_ALBEDO, so that the bounces through the cache converge. highlight: a metal reflects instead.
float3 RtAlbedo( RtShaded shaded, bool highlight ) {
	float3 albedo = shaded.diffuse * SRGBToLinear( saturate( shaded.g.colors[0].rgb ) );
#if RT_PBR
	if ( highlight ) {
		albedo *= 1.0 - shaded.metal;
	}
#endif
	return min( albedo, RT_CACHE_MOST_ALBEDO );
}

// The hit's plane on the side the ray came from.
float3 RtSide( RtHit hit, RtShaded shaded ) {
	return hit.frontFace ? shaded.s.faceNormal : -shaded.s.faceNormal;
}

// What the irradiance cache adds at a hit: its albedo times the light from the surfaces around.
float3 RtCached( RtLighting lighting, RtShaded shaded, float3 side, bool highlight ) {
	if ( lighting.cache.entries == 0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	return RtAlbedo( shaded, highlight ) * RtCacheRead( lighting.cache, shaded.s.position, side );
}

// RtCached through one cell of the eight (RtCacheReadAt).
float3 RtCached( RtLighting lighting, RtShaded shaded, float3 side, bool highlight, float3 corner ) {
	if ( lighting.cache.entries == 0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	return RtAlbedo( shaded, highlight ) * RtCacheReadAt( lighting.cache, shaded.s.position, side, corner );
}

// The radiance of a hit toward the ray's origin, unexposed.
float3 RtShade( RtHeap heap, RtLighting lighting, RtHit hit, RayDesc ray, float coneDistance, float pixelSpread ) {
	const RtGeometry g = RtLoadGeometry( heap, hit.record );
	if ( ( g.flags & RT_GEO_NO_SHADING ) != 0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	const RtShaded shaded = RtShadedOf( heap, lighting, g, hit, ray, coneDistance, pixelSpread );
	const RtSurface s = shaded.s;

	float3 radiance = float3( 0.0, 0.0, 0.0 );
	uint taken = 0;
	const RtLightWords words = RtLightWordsAt( lighting, s.position );
	for ( uint word = 0; word < words.count && taken < lighting.maxLights; word++ ) {
		uint bits = RtLightWord( lighting, words, word );
		while ( bits != 0 && taken < lighting.maxLights ) {
			const uint i = word * 32 + firstbitlow( bits );
			bits &= bits - 1;
			if ( !RtLightHolds( lighting.lights, i, s.position ) ) {
				continue;
			}
			const RtLight light = RtLoadLight( lighting.lights, i );
			const float3 lit = RtLit( lighting, hit, shaded, light, true );
			if ( all( lit <= 0.0 ) ) {
				continue;
			}
			taken++;
			if ( lighting.shadows && ( light.flags & RT_LIGHT_SHADOWS ) != 0 ) {
				// Off the plane on the side the ray came to, by more than the hit's float error. A triangle that faces away
				// from the light shadows itself, as the cap of its stencil volume: the ray comes back through the hit.
				const float3 side = hit.frontFace ? s.faceNormal : -s.faceNormal;
				const float3 aim = normalize( light.origin - s.position );
				const float lift = 0.02 + 0.1 * shaded.footprint;
				const float rise = dot( aim, side );
				const float3 origin = ( rise > 0.0 ) ? s.position + side * lift : s.position - aim * ( lift / max( -rise, 0.05 ) );
				const float3 path = light.origin - origin;
				const float distance = length( path );
				if ( distance > 0.0 && RtOccluded( heap, origin, path / distance, distance, shaded.footprint, lighting.linearSampler, RtShadowMask( g.flags ) ) ) {
					continue;
				}
			}
			radiance += lit;
		}
	}
	return radiance + RtEmitted( lighting, shaded ) + RtCached( lighting, shaded, RtSide( hit, shaded ), true );
}

// The lights' radiance at a point in the air, the mean over the sphere, unexposed: a light gives a quarter of what
// a white surface facing it takes (E / pi over 4 pi), an ambient one from everywhere all of it. One light for all,
// picked as RtShadeBounce picks, with a ray toward a point of its disk (spot: RtDisk's).
float3 RtLightsInAir( RtHeap heap, RtLighting lighting, float3 position, float pick, float2 spot ) {
	float total = 0.0;
	float3 chosen = float3( 0.0, 0.0, 0.0 );
	float chosenWeight = 0.0;
	float3 chosenOrigin = float3( 0.0, 0.0, 0.0 );
	float chosenRadius = 0.0;
	bool chosenAmbient = false;
	float u = pick;
	const RtLightWords words = RtLightWordsAt( lighting, position );
	for ( uint word = 0; word < words.count; word++ ) {
		uint bits = RtLightWord( lighting, words, word );
		while ( bits != 0 ) {
			const uint i = word * 32 + firstbitlow( bits );
			bits &= bits - 1;
			if ( !RtLightHolds( lighting.lights, i, position ) ) {
				continue;
			}
			const RtLight light = RtLoadLight( lighting.lights, i );
			float3 filter;
			if ( !RtLightFilter( lighting, light, position, filter ) ) {
				continue;
			}
			const bool ambient = ( light.flags & RT_LIGHT_AMBIENT ) != 0;
			const float3 lit = SRGBToLinear( light.color ) * filter * ( ambient ? 1.0 : 0.25 );
			const float weight = lit.r + lit.g + lit.b;
			if ( weight <= 0.0 ) {
				continue;
			}
			total += weight;
			const float part = weight / total;
			if ( u < part ) {
				chosen = lit;
				chosenWeight = weight;
				chosenOrigin = light.origin;
				chosenRadius = light.radius;
				chosenAmbient = ambient;
				u /= part;
			} else {
				u = ( u - part ) / ( 1.0 - part );
			}
		}
	}
	if ( chosenWeight <= 0.0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	const float3 toLight = chosenOrigin - position;
	const float3 side = toLight * rsqrt( max( dot( toLight, toLight ), 1e-8 ) );
	if ( !chosenAmbient && RtDiskOccluded( heap, position, side, chosenOrigin, chosenRadius, spot * chosenRadius, 1.0,
			lighting.linearSampler, RT_MASK_SHADOW ) ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	return chosen * ( total / chosenWeight );
}

// A hit lit by one light (RtShadeSampled), and what a bounce on from it needs.
struct RtBounce {
	float3	radiance;	// toward the ray's origin, unexposed
	bool	shaded;		// a surface that scatters: what follows holds
	float3	position;
	float3	side;		// the hit's plane on the side the ray came from
	float3	albedo;		// RtAlbedo
	float	footprint;
};

// The radiance of a hit toward the ray's origin with one light for all that reach it: pick in [0, 1) takes each as
// often as it adds of their sum and counts it that many times more, so the mean over the picks is the sum. One ray
// toward a point of its disk (spot: RtDisk's) tells its shadow, whatever the light casts in the raster: light that
// passes a wall there would bounce off the room behind it. An ambient light has no place it comes from, and no ray.
// emissiveScale: what the hit emits, times this. highlight: with the specular term toward the ray's origin, which a
// reflection shows and light that bounces on does not carry. corner: the cache's cell (RtCacheReadAt).
RtBounce RtShadeBounce( RtHeap heap, RtLighting lighting, RtHit hit, RayDesc ray, float coneDistance, float pixelSpread, float pick, float2 spot,
	float3 corner, float emissiveScale, bool highlight ) {
	RtBounce bounce = (RtBounce)0;
	const RtGeometry g = RtLoadGeometry( heap, hit.record );
	if ( ( g.flags & RT_GEO_NO_SHADING ) != 0 ) {
		return bounce;
	}
	const RtShaded shaded = RtShadedOf( heap, lighting, g, hit, ray, coneDistance, pixelSpread );
	const RtSurface s = shaded.s;

	float total = 0.0;
	float3 chosen = float3( 0.0, 0.0, 0.0 );
	float chosenWeight = 0.0;
	float3 chosenOrigin = float3( 0.0, 0.0, 0.0 );
	float chosenRadius = 0.0;
	bool chosenAmbient = false;
	float u = pick;
	const RtLightWords words = RtLightWordsAt( lighting, s.position );
	for ( uint word = 0; word < words.count; word++ ) {
		uint bits = RtLightWord( lighting, words, word );
		while ( bits != 0 ) {
			const uint i = word * 32 + firstbitlow( bits );
			bits &= bits - 1;
			if ( !RtLightHolds( lighting.lights, i, s.position ) ) {
				continue;
			}
			const RtLight light = RtLoadLight( lighting.lights, i );
			const float3 lit = RtLit( lighting, hit, shaded, light, highlight );
			const float weight = lit.r + lit.g + lit.b;
			if ( weight <= 0.0 ) {
				continue;
			}
			// one number serves every light: what is left of it after a choice is uniform again
			total += weight;
			const float part = weight / total;
			if ( u < part ) {
				chosen = lit;
				chosenWeight = weight;
				chosenOrigin = light.origin;
				chosenRadius = light.radius;
				chosenAmbient = ( light.flags & RT_LIGHT_AMBIENT ) != 0;
				u /= part;
			} else {
				u = ( u - part ) / ( 1.0 - part );
			}
		}
	}

	const float3 side = RtSide( hit, shaded );
	float3 radiance = float3( 0.0, 0.0, 0.0 );
	if ( chosenWeight > 0.0 ) {
		// the bounce's cone is wide: the ray starts no farther off the hit than a narrow one would
		const float footprint = min( shaded.footprint, 1.0 );
		if ( chosenAmbient || !RtDiskOccluded( heap, s.position, side, chosenOrigin, chosenRadius, spot * chosenRadius, footprint,
				lighting.linearSampler, RtShadowMask( g.flags ) ) ) {
			radiance = chosen * ( total / chosenWeight );
		}
	}
	bounce.radiance = radiance + RtEmitted( lighting, shaded ) * emissiveScale + RtCached( lighting, shaded, side, highlight, corner );
	bounce.shaded = true;
	bounce.position = s.position;
	bounce.side = side;
	bounce.albedo = RtAlbedo( shaded, highlight );
	bounce.footprint = shaded.footprint;
	return bounce;
}

float3 RtShadeSampled( RtHeap heap, RtLighting lighting, RtHit hit, RayDesc ray, float coneDistance, float pixelSpread, float pick, float2 spot,
	float3 corner, float emissiveScale, bool highlight ) {
	return RtShadeBounce( heap, lighting, hit, ray, coneDistance, pixelSpread, pick, spot, corner, emissiveScale, highlight ).radiance;
}

#endif
