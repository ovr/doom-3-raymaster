// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	r_rtDebug (RayTracingSettings.h): a ray per pixel of the main view from the eye through the pixel's centre,
	from the near plane on, against the GPU scene (include/raytracing.hlsli), drawn over the output after the
	resolve. Rows count up from the bottom as GL's, so the pixel's clip position is its place in the viewport.
	PRIMARY compares the hit with the scene's depth at the same pixel.
*/

#include "../include/raytracing.hlsli"
#include "../include/rtCache.hlsli"
#include "../include/rtVolume.hlsli"

cbuffer DebugParms : register( b1 ) {
	float4 clipToWorld[4];		// rows: GL's clip space to world
	float4 origin;				// xyz the eye, w the radians per pixel
	float4 viewport;			// x, y, width, height in the output
	uint tlasSrv;
	uint recordsSrv;
	uint instancesSrv;
	uint verticesSrv;
	uint indexesSrv;
	uint skinnedSrv;
	uint depthSrv;
	uint mode;					// rtDebug_t
	uint linearSampler;
	uint sceneMaterialsSrv;
	uint frameVerticesSrv;		// R27
	uint frameIndexesSrv;
	float exposure;				// preExposure
	uint cacheSrv;				// R31, for mode 8
	uint volumeSrv;				// R32, for mode 9
	uint unused;
};

static const float RAY_LENGTH = 131072.0;
static const float PROBE_RADIUS = 5.0;
static const float PROBE_REACH = 1536.0;	// the probes drawn along a ray, at most this far

float3 ClipToWorld( float4 clip ) {
	const float4 p = float4( dot( clipToWorld[0], clip ), dot( clipToWorld[1], clip ), dot( clipToWorld[2], clip ), dot( clipToWorld[3], clip ) );
	return p.xyz / p.w;
}

float SceneDepth( int2 p ) {
	Texture2D<float> depth = ResourceDescriptorHeap[depthSrv];
	return depth.Load( int3( p, 0 ) );
}

// A colour per instance that does not depend on the frame.
float3 InstanceColor( uint id ) {
	uint h = id * 0x9E3779B1u;
	h ^= h >> 15;
	h *= 0x85EBCA77u;
	h ^= h >> 13;
	return 0.2 + 0.8 * float3( h & 0xFF, ( h >> 8 ) & 0xFF, ( h >> 16 ) & 0xFF ) / 255.0;
}

// The first probe of the volume's first cascade whose ball the ray meets before tMax: the cells along the ray, one
// after the other (Amanatides and Woo). probe: its world cell.
bool ProbeAlong( float3 from, float3 direction, float tMax, out int3 probe, out float t ) {
	probe = int3( 0, 0, 0 );
	t = tMax;
	const float spacing = RtVolumeSpacing( 0 );
	const float3 inCells = from / spacing;
	int3 cell = int3( floor( inCells ) );
	const int3 stepTo = int3( sign( direction ) );
	const float3 safe = float3( abs( direction.x ) > 1e-6 ? direction.x : 1e-6, abs( direction.y ) > 1e-6 ? direction.y : 1e-6, abs( direction.z ) > 1e-6 ? direction.z : 1e-6 );
	const float3 delta = abs( spacing / safe );
	float3 next = ( ( float3( cell ) + select( stepTo > 0, 1.0, 0.0 ) ) * spacing - from ) / safe;
	const float reach = min( tMax, PROBE_REACH );
	[loop]
	for ( uint i = 0; i < 96; i++ ) {
		// the ball may stick out of its cell: the neighbours along the way are tried by their own cells in turn
		const float3 toCentre = RtVolumeCentre( cell, 0 ) - from;
		const float along = dot( toCentre, direction );
		const float miss = dot( toCentre, toCentre ) - along * along;
		if ( along > 0.0 && miss < PROBE_RADIUS * PROBE_RADIUS ) {
			const float hitT = along - sqrt( PROBE_RADIUS * PROBE_RADIUS - miss );
			if ( hitT < reach ) {
				probe = cell;
				t = hitT;
				return true;
			}
		}
		const float nearest = min( next.x, min( next.y, next.z ) );
		if ( nearest > reach ) {
			break;
		}
		if ( next.x <= next.y && next.x <= next.z ) {
			cell.x += stepTo.x;
			next.x += delta.x;
		} else if ( next.y <= next.z ) {
			cell.y += stepTo.y;
			next.y += delta.y;
		} else {
			cell.z += stepTo.z;
			next.z += delta.z;
		}
	}
	return false;
}

// A probe's ball: its cube along the ball's normal, red in a wall, magenta empty.
float3 ProbeColor( int3 cell, float3 normal ) {
	if ( volumeSrv == 0 || !RtVolumeInWindow( cell, RtVolumeEyeCell( origin.xyz, 0 ) ) ) {
		return float3( 0.2, 0.2, 0.2 );
	}
	ByteAddressBuffer probes = ResourceDescriptorHeap[volumeSrv];
	const uint at = RtVolumeProbe( 0, cell ) * RT_VOLUME_BYTES;
	const uint2 meta = probes.Load2( at + 36 );
	if ( meta.x != RtVolumeTag( cell ) || ( meta.y & 255u ) == 0 ) {
		return float3( 1.0, 0.0, 1.0 );
	}
	if ( float( ( meta.y >> 8 ) & 255u ) > RT_VOLUME_MOST_BACK * 255.0 ) {
		return float3( 0.8, 0.0, 0.0 );
	}
	float3 light = float3( 0.0, 0.0, 0.0 );
	[unroll]
	for ( uint k = 0; k < 3; k++ ) {
		light += RtCacheUnpack( probes.Load( at + ( k * 2 + ( ( normal[k] < 0.0 ) ? 1 : 0 ) ) * 4 ) ) * ( normal[k] * normal[k] );
	}
	light *= exposure;
	return light / ( 1.0 + light );
}

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	const float2 ndc = ( position.xy - viewport.xy ) / viewport.zw * 2.0 - 1.0;
	const float3 nearPoint = ClipToWorld( float4( ndc, -1.0, 1.0 ) );
	RayDesc ray;
	ray.Origin = origin.xyz;
	ray.Direction = normalize( nearPoint - origin.xyz );
	ray.TMin = length( nearPoint - origin.xyz );
	ray.TMax = RAY_LENGTH;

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
	const RtHit hit = RtTrace( heap, ray, RT_MASK_VISIBLE, origin.w, linearSampler );

	float3 c = float3( 0.0, 0.0, 0.0 );
	int3 probe;
	float probeT;
	if ( mode == 9 && ProbeAlong( ray.Origin + ray.Direction * ray.TMin, ray.Direction, ( hit.hit ? hit.t : RAY_LENGTH ) - ray.TMin, probe, probeT ) ) {
		const float3 at = ray.Origin + ray.Direction * ( ray.TMin + probeT );
		c = ProbeColor( probe, normalize( at - RtVolumeCentre( probe, 0 ) ) );
	} else if ( mode == 2 ) {
		const float depth = SceneDepth( int2( position.xy ) );
		const bool drawn = depth < 1.0;
		const float drawnT = drawn ? length( ClipToWorld( float4( ndc, depth * 2.0 - 1.0, 1.0 ) ) - origin.xyz ) : RAY_LENGTH;
		// the depth's precision and the last bits of two transforms of the same vertices
		const float tolerance = 0.25 + 0.002 * drawnT;
		if ( drawn && hit.t > drawnT + tolerance ) {
			c = float3( 1.0, 0.0, 0.0 );
		} else if ( hit.hit && hit.t < drawnT - tolerance ) {
			c = float3( 0.0, 0.3, 1.0 );
		} else if ( hit.hit ) {
			const RtGeometry g = RtLoadGeometry( heap, hit.record );
			const RtSurface s = RtSurfaceOf( heap, g, hit.instanceIndex, hit.primitive, hit.barycentrics, hit.objectToWorld, hit.worldToObject );
			const float facing = abs( dot( s.faceNormal, ray.Direction ) );
			const bool backFace = !hit.frontFace && ( g.flags & RT_GEO_TWO_SIDED ) == 0;
			c = ( backFace ? float3( 1.0, 0.85, 0.0 ) : float3( 0.8, 0.8, 0.8 ) ) * ( 0.3 + 0.7 * facing );
		}
	} else if ( hit.hit ) {
		const RtGeometry g = RtLoadGeometry( heap, hit.record );
		const RtSurface s = RtSurfaceOf( heap, g, hit.instanceIndex, hit.primitive, hit.barycentrics, hit.objectToWorld, hit.worldToObject );
		if ( mode == 1 ) {
			c = InstanceColor( hit.instanceId ) * ( 0.3 + 0.7 * abs( dot( s.faceNormal, ray.Direction ) ) );
		} else if ( mode == 3 ) {
			c = 0.5 + 0.5 * s.normal;
		} else if ( mode == 8 ) {
			// what a white surface takes of the cache there, exposed and as the curve would roll it off
			RtCacheView cache;
			cache.entries = cacheSrv;
			cache.eye = origin.xyz;
			const float3 side = hit.frontFace ? s.faceNormal : -s.faceNormal;
			float held;
			const float3 light = RtCacheHeld( cache, s.position, side, held ) * exposure;
			c = ( held > 0.0 ) ? light / ( 1.0 + light ) : float3( 1.0, 0.0, 1.0 );
		} else if ( mode == 9 ) {
			// what a white surface there takes of the volume, as glass or smoke would
			RtVolumeView volume;
			volume.probes = volumeSrv;
			volume.eye = origin.xyz;
			const float3 side = hit.frontFace ? s.faceNormal : -s.faceNormal;
			float held;
			const float3 light = RtVolumeHeld( volume, s.position, side, held ) * exposure;
			c = ( held > 0.0 ) ? light / ( 1.0 + light ) : float3( 1.0, 0.0, 1.0 );
		} else if ( mode == 4 ) {
			const float footprint = RtFootprint( hit.t, origin.w, ray.Direction, s.faceNormal );
			c = ( ( g.flags & RT_GEO_NO_SHADING ) != 0 ) ? float3( 0.25, 0.25, 0.25 )
				: saturate( RtDiffuse( g, s, footprint, linearSampler ) );
		}
	}
	return float4( c, 1.0 );
}
