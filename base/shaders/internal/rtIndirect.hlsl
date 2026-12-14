// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	r_rtIndirect (R19): one bounce of light for the main view, a texel per stride pixels a side, the block's first
	pixel. A ray leaves the point the depth puts there by the cosine about the plane the depth holds; what it hits
	is lit by one of the lights that reach it, with a ray toward the light's disk, and by what it emits
	(include/rtLighting.hlsli). Written unexposed as include/rtBounce.hlsli names it, the frame's one ray:

	  amount  RGBA16F  a the luminance that came, rgb that times the ray's direction
	  chroma  RGBA16F  rg Co and Cg of it, b how far the ray went (the longest on a miss), a 1: what
	                   internal/rtUpsample.hlsl takes as its aux without a filter

	Three pairs of numbers per texel and frame (include/rtNoise.hlsli, at three places of the tile, each with its
	own step): the ray's direction, the light, the point of its disk.

	With the irradiance cache (R31) the hit also sends on what the surfaces around bring it (include/rtLighting.hlsli),
	and a texel in cachePeriod adds two samples to the cache (include/rtCache.hlsli): its own ray, of the light that
	falls on the pixel's point, and a second ray from the hit, of the light that falls there. So the bounces grow by
	one a frame, and the surfaces in view, which no ray of this pass meets, are in the cache too. BOUNCES: a path of
	that many more bounces instead, each lit as the first, for r_rtReference.
*/

#include "../include/gbuffer.hlsli"
#include "../include/rtLighting.hlsli"
#include "../include/rtNoise.hlsli"
#include "../include/rtView.hlsli"
#include "../include/rtBounce.hlsli"

cbuffer IndirectParms : register( b0 ) {
	float4 clipToWorld[4];		// rows: GL's clip space to world
	float4 origin;				// xyz the eye, w the radians per pixel
	float4 viewport;			// x, y, width, height in the scene
	float4 limits;				// x the longest ray, y what a hit emits times this, z the most a ray brings (0: any)
	uint tlasSrv;
	uint recordsSrv;
	uint instancesSrv;
	uint verticesSrv;
	uint indexesSrv;
	uint skinnedSrv;
	uint lightsSrv;
	uint numLights;
	uint depthSrv;
	uint albedoSrv;				// GB3
	uint noiseSrv;
	uint noiseIndex;
	uint amountUav;
	uint chromaUav;
	uint linearSampler;
	uint clampSampler;
	int2 first;					// the first pixel in the scene
	uint2 size;					// texels
	uint stride;				// pixels a side per texel
	uint sceneMaterialsSrv;
	uint frameVerticesSrv;		// R27
	uint frameIndexesSrv;
	float4 lightGrid;			// xyz the corner of the world grid (R30)
	uint lightGridSrv;			// 0: every light
	uint lightGridWords;
	uint cacheSrv;				// R31's faces; 0: no cache
	uint cacheAccumUav;			// 0: no sample
	uint cacheTouchedUav;
	uint cacheCapacity;
	uint cacheParity;
	uint cachePeriod;			// a texel in this many sends a ray on for the cache
	float exposure;				// preExposure: the cache's samples are exposed
	uint bounces;				// more bounces after the first, as a path (0: one)
	uint2 unused;
};

// The cone of a ray that stands for a part of the half sphere: the hit's textures are read that coarse.
static const float BOUNCE_SPREAD = 0.05;

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( id.xy >= size ) ) {
		return;
	}
	RWTexture2D<float4> amount = ResourceDescriptorHeap[amountUav];
	RWTexture2D<float4> chroma = ResourceDescriptorHeap[chromaUav];
	Texture2D<float4> albedoMap = ResourceDescriptorHeap[albedoSrv];
	const int2 pixel = first + int2( id.xy ) * int( stride );
	const float drawn = albedoMap.Load( int3( pixel, 0 ) ).a;

	float3 radiance = float3( 0.0, 0.0, 0.0 );
	float3 direction = float3( 0.0, 0.0, 1.0 );
	float travelled = 0.0;
#if !BOUNCES
	RtCacheWriter writer;
	writer.accum = cacheAccumUav;
	writer.touched = cacheTouchedUav;
	writer.capacity = cacheCapacity;
	writer.parity = cacheParity;
	writer.eye = origin.xyz;
	const bool sampled = cacheAccumUav != 0 && ( id.x + id.y * 3 + noiseIndex ) % cachePeriod == 0;
#endif
	if ( GBufferDrawn( drawn ) ) {
		RtView view;
		view.clipToWorld = clipToWorld;
		view.eye = origin.xyz;
		view.viewport = viewport;
		view.depthSrv = depthSrv;
		const float depth = RtDepthAt( view, pixel );
		float3 position = RtPositionAt( view, pixel, depth );
		const float3 plane = RtDepthNormal( view, pixel, depth, position );
		// the weapon's depth hack: a quarter of the clip z is four times the distance, along the same line
		if ( GBufferWeapon( drawn ) ) {
			position = origin.xyz + ( position - origin.xyz ) * 0.25;
		}
		const float eyeDistance = length( position - origin.xyz );

		// the disk lifted onto the half sphere: as many rays per solid angle as its cosine
		const float2 disk = RtDisk( RtNoise( noiseSrv, id.xy + uint2( 11, 29 ), noiseIndex ) );
		const float3 other = ( abs( plane.z ) < 0.9 ) ? float3( 0.0, 0.0, 1.0 ) : float3( 1.0, 0.0, 0.0 );
		const float3 right = normalize( cross( other, plane ) );
		const float3 up = cross( plane, right );
		direction = normalize( right * disk.x + up * disk.y + plane * sqrt( max( 1.0 - dot( disk, disk ), 0.0 ) ) );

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
		RtLighting lighting;
		lighting.lights = lightsSrv;
		lighting.numLights = numLights;
		lighting.maxLights = numLights;
		lighting.shadows = true;
		lighting.linearSampler = linearSampler;
		lighting.clampSampler = clampSampler;
		lighting.grid.srv = lightGridSrv;
		lighting.grid.words = lightGridWords;
		lighting.grid.origin = lightGrid.xyz;
		lighting.cache.entries = cacheSrv;
		lighting.cache.eye = origin.xyz;

		// off the surface by more than the depth's error there
		RayDesc ray;
		ray.Origin = position + plane * ( 0.02 + 0.001 * eyeDistance );
		ray.Direction = direction;
		ray.TMin = 0.0;
		ray.TMax = limits.x;
		const RtHit hit = RtTrace( heap, ray, RT_MASK_VISIBLE, BOUNCE_SPREAD, linearSampler );
		travelled = hit.hit ? hit.t : limits.x;
		if ( hit.hit ) {
			const float2 pick = RtNoise( noiseSrv, id.xy + uint2( 37, 5 ), noiseIndex, 1 );
			const float2 spot = RtDisk( RtNoise( noiseSrv, id.xy + uint2( 53, 47 ), noiseIndex, 2 ) );
			const float3 corner = float3( pick.y, RtNoise( noiseSrv, id.xy + uint2( 61, 13 ), noiseIndex, 0 ) );
			// the cone starts as wide as the eye's pixel there: no level finer than plan D's metric streams
			const RtBounce first = RtShadeBounce( heap, lighting, hit, ray, eyeDistance * origin.w / BOUNCE_SPREAD, BOUNCE_SPREAD, pick.x, spot, corner, limits.y, false );
			radiance = first.radiance;
#if BOUNCES
			// each bounce on: a ray by the cosine about the hit's plane, its hit lit as the first one's
			RtBounce at = first;
			float3 carried = first.albedo;
			[loop]
			for ( uint more = 0; more < bounces && at.shaded && any( carried > 0.0 ); more++ ) {
				const uint2 shift = uint2( 17 + 13 * more, 3 + 29 * more );
				RayDesc next;
				next.Direction = RtCosineAbout( at.side, RtNoise( noiseSrv, id.xy + shift, noiseIndex, more % RT_NOISE_PAIRS ) );
				next.Origin = at.position + at.side * ( 0.05 + 0.1 * min( at.footprint, 1.0 ) );
				next.TMin = 0.0;
				next.TMax = limits.x;
				const RtHit nextHit = RtTrace( heap, next, RT_MASK_VISIBLE, BOUNCE_SPREAD, linearSampler );
				if ( !nextHit.hit ) {
					break;
				}
				const float2 nextPick = RtNoise( noiseSrv, id.xy + shift + uint2( 31, 7 ), noiseIndex, ( more + 1 ) % RT_NOISE_PAIRS );
				const float2 nextSpot = RtDisk( RtNoise( noiseSrv, id.xy + shift + uint2( 5, 43 ), noiseIndex, ( more + 2 ) % RT_NOISE_PAIRS ) );
				const float3 nextCorner = float3( nextPick.y, RtNoise( noiseSrv, id.xy + shift + uint2( 47, 17 ), noiseIndex, more % RT_NOISE_PAIRS ) );
				at = RtShadeBounce( heap, lighting, nextHit, next, 0.0, BOUNCE_SPREAD, nextPick.x, nextSpot, nextCorner, limits.y, false );
				radiance += carried * at.radiance;
				carried *= at.albedo;
			}
#else
			// a sample of the light that falls on the hit
			if ( sampled && first.shaded ) {
				RayDesc on;
				on.Direction = RtCosineAbout( first.side, RtNoise( noiseSrv, id.xy + uint2( 7, 19 ), noiseIndex, 1 ) );
				on.Origin = first.position + first.side * ( 0.05 + 0.1 * min( first.footprint, 1.0 ) );
				on.TMin = 0.0;
				on.TMax = limits.x;
				const RtHit onHit = RtTrace( heap, on, RT_MASK_VISIBLE, BOUNCE_SPREAD, linearSampler );
				float3 came = float3( 0.0, 0.0, 0.0 );
				if ( onHit.hit ) {
					const float2 onPick = RtNoise( noiseSrv, id.xy + uint2( 43, 23 ), noiseIndex, 2 );
					const float2 onSpot = RtDisk( RtNoise( noiseSrv, id.xy + uint2( 29, 59 ), noiseIndex, 0 ) );
					const float3 onCorner = float3( onPick.y, RtNoise( noiseSrv, id.xy + uint2( 3, 37 ), noiseIndex, 1 ) );
					came = RtShadeBounce( heap, lighting, onHit, on, 0.0, BOUNCE_SPREAD, onPick.x, onSpot, onCorner, limits.y, false ).radiance;
				}
				RtCacheAdd( writer, first.position, first.side, came * exposure );
			}
#endif
		}
#if !BOUNCES
		// the pixel's own ray: a sample of the light that falls on its point (the weapon is not in the world)
		if ( sampled && !GBufferWeapon( drawn ) ) {
			RtCacheAdd( writer, position, plane, radiance * exposure );
		}
#endif
	}

	float3 coded = RtBounceEncode( max( radiance, 0.0 ) );
	const float most = ( limits.z > 0.0 ) ? min( limits.z, RT_BOUNCE_MOST ) : RT_BOUNCE_MOST;
	if ( coded.x > most ) {
		coded *= most / coded.x;
	}
	amount[id.xy] = float4( direction * coded.x, coded.x );
	chroma[id.xy] = float4( coded.yz, travelled, 1.0 );
}
