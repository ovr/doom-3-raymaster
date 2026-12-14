// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R32: the probes of the irradiance volume (include/rtVolume.hlsli), every fourth one a frame (x + 2 y + 3 z + the
	frame, modulo 4: no two neighbours along an axis together), a thread per ray. A probe sends RT_VOLUME_RAYS rays
	over the sphere (a spherical Fibonacci set turned by a rotation of its own per frame) that see both sides of a
	triangle; a hit on a side that is drawn is lit as a bounce's (include/rtLighting.hlsli: the lights, its emission,
	the irradiance cache), a back face counts toward the probe being in a wall. Each ray's thread also takes one light
	at the probe (RtLightsInAir). The frame's cube, lights and distances go into the probe by at least
	1 / RT_VOLUME_HISTORY.
	CLEAR: every probe empty.
*/

#include "../include/rtLighting.hlsli"
#include "../include/rtNoise.hlsli"
#include "../include/rtVolume.hlsli"

cbuffer VolumeParms : register( b0 ) {
	float4 eye;					// xyz the eye
	float4 limits;				// x the longest ray, y what a hit emits times this
	float4 lightGrid;			// xyz the corner of R30's grid
	uint tlasSrv;
	uint recordsSrv;
	uint instancesSrv;
	uint verticesSrv;
	uint indexesSrv;
	uint skinnedSrv;
	uint lightsSrv;
	uint numLights;
	uint linearSampler;
	uint clampSampler;
	uint sceneMaterialsSrv;
	uint frameVerticesSrv;
	uint frameIndexesSrv;
	uint lightGridSrv;
	uint lightGridWords;
	uint cacheSrv;
	uint probesUav;
	uint frame;
	uint2 unused;
};

static const float RT_VOLUME_HISTORY = 16.0;	// updates: a probe lags at most that many
static const float RT_VOLUME_SPREAD = 0.05;

uint RtVolumeHash( uint x ) {
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

float RtVolumeUnit( uint x ) {
	return float( RtVolumeHash( x ) >> 8 ) * ( 1.0 / 16777216.0 );
}

// A uniform rotation from three numbers in [0, 1) (Shoemake's quaternion), as a matrix.
float3x3 RtVolumeRotation( float3 u ) {
	const float a = sqrt( 1.0 - u.x );
	const float b = sqrt( u.x );
	const float t1 = 6.28318530718 * u.y;
	const float t2 = 6.28318530718 * u.z;
	const float4 q = float4( a * sin( t1 ), a * cos( t1 ), b * sin( t2 ), b * cos( t2 ) );
	const float x = q.x, y = q.y, z = q.z, w = q.w;
	return float3x3( 1.0 - 2.0 * ( y * y + z * z ), 2.0 * ( x * y - z * w ), 2.0 * ( x * z + y * w ),
		2.0 * ( x * y + z * w ), 1.0 - 2.0 * ( x * x + z * z ), 2.0 * ( y * z - x * w ),
		2.0 * ( x * z - y * w ), 2.0 * ( y * z + x * w ), 1.0 - 2.0 * ( x * x + y * y ) );
}

// Point i of n of a spherical Fibonacci set: even over the sphere.
float3 RtVolumeFibonacci( uint i, uint n ) {
	const float z = 1.0 - ( 2.0 * float( i ) + 1.0 ) / float( n );
	const float r = sqrt( saturate( 1.0 - z * z ) );
	const float phi = 2.39996322973 * float( i );
	return float3( r * cos( phi ), r * sin( phi ), z );
}

// A thread a ray; RAYS threads in a row a probe. The probes a frame updates are those with x + 2 y + 3 z + frame a
// multiple of 4; their addresses are such too (the dims are), so a probe slot names x / 4, y, z and x follows.
static const uint RT_VOLUME_GROUP = 64;
static const uint RT_VOLUME_SUMS = 34;	// per ray: the cube (18), the distances (6) and their weights (6), back (1), lights (3)
groupshared float volumeSums[RT_VOLUME_GROUP][RT_VOLUME_SUMS];

[numthreads( RT_VOLUME_GROUP, 1, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID, uint3 lane : SV_GroupThreadID ) {
	RWByteAddressBuffer probes = ResourceDescriptorHeap[probesUav];
#if CLEAR
	const uint probe = id.x;
	if ( probe >= RT_VOLUME_PROBES * RT_VOLUME_CASCADES ) {
		return;
	}
	const uint at = probe * RT_VOLUME_BYTES;
	probes.Store4( at, uint4( 0, 0, 0, 0 ) );
	probes.Store4( at + 16, uint4( 0, 0, 0, 0 ) );
	probes.Store4( at + 32, uint4( 0, 0, 0, 0 ) );
#else
	const uint i = id.x % RT_VOLUME_RAYS;
	const uint slot = id.x / RT_VOLUME_RAYS;
	const uint perCascade = RT_VOLUME_PROBES / 4;
	const uint slotCascade = min( slot / perCascade, RT_VOLUME_CASCADES - 1 );
	const uint inside = slot % perCascade;
	const uint quarters = RT_VOLUME_DIMS.x / 4;
	const uint3 address3 = uint3( 0, ( inside / quarters ) % RT_VOLUME_DIMS.y, inside / ( quarters * RT_VOLUME_DIMS.y ) );
	const uint x = ( inside % quarters ) * 4 + ( ( 0u - frame - 2u * address3.y - 3u * address3.z ) & 3u );
	const uint probe = slotCascade * RT_VOLUME_PROBES + ( address3.z * RT_VOLUME_DIMS.y + address3.y ) * RT_VOLUME_DIMS.x + x;
	const uint at = probe * RT_VOLUME_BYTES;
	uint cascade;
	const int3 cell = RtVolumeCellOf( probe, eye.xyz, cascade );
	// a probe in a wall is never read: it looks again a quarter as often, in case a wall moved
	const uint2 was = probes.Load2( at + 36 );
	const bool resting = slot >= perCascade * RT_VOLUME_CASCADES
		|| ( was.x == RtVolumeTag( cell ) && ( was.y & 255u ) >= 4u && float( ( was.y >> 8 ) & 255u ) > RT_VOLUME_MOST_BACK * 255.0
			&& ( ( frame >> 2 ) & 3u ) != ( probe & 3u ) );
	const float3 centre = RtVolumeCentre( cell, cascade );
	const float spacing = RtVolumeSpacing( cascade );
	// the longest a wall's distance counts: beyond the cell's neighbours a point takes another probe
	const float far = min( limits.x, 2.0 * spacing );

	float sums[RT_VOLUME_SUMS];
	[unroll]
	for ( uint k = 0; k < RT_VOLUME_SUMS; k++ ) {
		sums[k] = 0.0;
	}
	if ( !resting ) {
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
		lighting.cache.eye = eye.xyz;

		const uint seed = RtVolumeHash( probe * 9781u + frame * 6271u );
		const float3x3 turn = RtVolumeRotation( float3( RtVolumeUnit( seed ), RtVolumeUnit( seed + 1u ), RtVolumeUnit( seed + 2u ) ) );
		RayDesc ray;
		ray.Origin = centre;
		ray.Direction = normalize( mul( turn, RtVolumeFibonacci( i, RT_VOLUME_RAYS ) ) );
		ray.TMin = 0.0;
		ray.TMax = limits.x;
		const RtHit hit = RtTraceSides( heap, ray, RT_MASK_VISIBLE, RT_VOLUME_SPREAD, linearSampler );
		float3 radiance = float3( 0.0, 0.0, 0.0 );
		float t = far;
		if ( hit.hit ) {
			t = min( hit.t, far );
			const RtGeometry g = RtLoadGeometry( heap, hit.record );
			if ( !hit.frontFace && ( g.flags & RT_GEO_TWO_SIDED ) == 0 ) {
				sums[30] = 1.0;
			} else {
				const float pick = RtVolumeUnit( seed + 3u + i * 4u );
				const float2 spot = RtDisk( float2( RtVolumeUnit( seed + 4u + i * 4u ), RtVolumeUnit( seed + 5u + i * 4u ) ) );
				const uint more = RtVolumeHash( seed + i );
				const float3 corner = float3( RtVolumeUnit( more ), RtVolumeUnit( more + 1u ), RtVolumeUnit( more + 2u ) );
				radiance = RtShadeBounce( heap, lighting, hit, ray, 0.0, RT_VOLUME_SPREAD, pick, spot, corner, limits.y, false ).radiance;
			}
		}
		const uint airSeed = RtVolumeHash( seed + 7919u + i );
		const float2 airSpot = RtDisk( float2( RtVolumeUnit( airSeed + 1u ), RtVolumeUnit( airSeed + 2u ) ) );
		const float3 air = RtLightsInAir( heap, lighting, centre, RtVolumeUnit( airSeed ), airSpot ) * ( 1.0 / float( RT_VOLUME_RAYS ) );
		sums[31] = air.r;
		sums[32] = air.g;
		sums[33] = air.b;
		[unroll]
		for ( uint face = 0; face < 6; face++ ) {
			const float along = max( ray.Direction[face >> 1] * ( ( face & 1u ) != 0 ? -1.0 : 1.0 ), 0.0 );
			// E / pi over the half sphere: 4 / n of the rays' radiance times the cosine
			const float3 cube = radiance * ( along * 4.0 / float( RT_VOLUME_RAYS ) );
			sums[face * 3 + 0] = cube.r;
			sums[face * 3 + 1] = cube.g;
			sums[face * 3 + 2] = cube.b;
			// a flat wall across the axis gives its own distance whatever the ray's angle
			sums[18 + face] = t * along * ( along * along );
			sums[24 + face] = along * along;
		}
	}
	[unroll]
	for ( uint k = 0; k < RT_VOLUME_SUMS; k++ ) {
		volumeSums[lane.x][k] = sums[k];
	}
	GroupMemoryBarrierWithGroupSync();
	if ( i != 0 || resting ) {
		return;
	}

	// the first ray's thread sums its probe's rays, in their order: the same bytes every run
	float3 cube[6];
	float distance[6];
	float distanceWeight[6];
	float back = 0.0;
	float3 air = float3( 0.0, 0.0, 0.0 );
	[unroll]
	for ( uint face = 0; face < 6; face++ ) {
		cube[face] = float3( 0.0, 0.0, 0.0 );
		distance[face] = 0.0;
		distanceWeight[face] = 0.0;
	}
	[loop]
	for ( uint r = 0; r < RT_VOLUME_RAYS; r++ ) {
		const uint from = lane.x + r;
		[unroll]
		for ( uint face = 0; face < 6; face++ ) {
			cube[face] += float3( volumeSums[from][face * 3], volumeSums[from][face * 3 + 1], volumeSums[from][face * 3 + 2] );
			distance[face] += volumeSums[from][18 + face];
			distanceWeight[face] += volumeSums[from][24 + face];
		}
		back += volumeSums[from][30];
		air += float3( volumeSums[from][31], volumeSums[from][32], volumeSums[from][33] );
	}

	const uint4 metaBefore = probes.Load4( at + 32 );
	const uint tag = RtVolumeTag( cell );
	const bool held = metaBefore.y == tag && ( metaBefore.z & 255u ) != 0;
	const float before = held ? float( metaBefore.z & 255u ) : 0.0;
	const float part = max( 1.0 / ( before + 1.0 ), 1.0 / RT_VOLUME_HISTORY );
	const uint4 facesLow = probes.Load4( at );
	const uint4 facesHigh = probes.Load4( at + 16 );
	const uint kept[6] = { facesLow.x, facesLow.y, facesLow.z, facesLow.w, facesHigh.x, facesHigh.y };
	const uint3 keptDistances = uint3( facesHigh.zw, metaBefore.x );
	uint packed[6];
	float walls[6];
	[unroll]
	for ( uint face = 0; face < 6; face++ ) {
		const float3 old = held ? RtCacheUnpack( kept[face] ) : cube[face];
		packed[face] = RtCachePack( old + ( cube[face] - old ) * part );
		const float seen = ( distanceWeight[face] > 0.0 ) ? distance[face] / distanceWeight[face] : far;
		const float oldWall = held ? RtVolumeDistance( keptDistances, face ) : seen;
		walls[face] = oldWall + ( seen - oldWall ) * part;
	}
	const float3 oldAir = held ? RtCacheUnpack( metaBefore.w ) : air;
	const uint packedAir = RtCachePack( oldAir + ( air - oldAir ) * part );
	const float oldBack = held ? float( ( metaBefore.z >> 8 ) & 255u ) / 255.0 : back / float( RT_VOLUME_RAYS );
	const float backPart = oldBack + ( back / float( RT_VOLUME_RAYS ) - oldBack ) * part;
	const uint count = min( uint( before ) + 1u, 255u );
	probes.Store4( at, uint4( packed[0], packed[1], packed[2], packed[3] ) );
	probes.Store4( at + 16, uint4( packed[4], packed[5], f32tof16( walls[0] ) | ( f32tof16( walls[1] ) << 16 ), f32tof16( walls[2] ) | ( f32tof16( walls[3] ) << 16 ) ) );
	probes.Store4( at + 32, uint4( f32tof16( walls[4] ) | ( f32tof16( walls[5] ) << 16 ), tag, count | ( uint( saturate( backPart ) * 255.0 + 0.5 ) << 8 ), packedAir ) );
#endif
}
