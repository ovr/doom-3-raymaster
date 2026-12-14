// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R32, the irradiance volume: the light that falls on a point with no surface (smoke, glass, a surface of another
	view), from probes in the air about the eye. Two cascades of RT_VOLUME_DIMS probes, RT_VOLUME_SPACING units apart
	in the first and four times that in the second, at the centres of the world's cells of that size; addressed by the
	cell modulo the dims, as the irradiance cache (include/rtCache.hlsli), with a tag of the bits above.

	A probe keeps an ambient cube: per direction of the axes the mean light over the half sphere about it by the
	cosine, unexposed, as a face of the cache holds it. Beside it, per direction, how far the walls stand along that
	axis (the hits' distances times the cosine to the axis: a flat wall gives its own distance), so that a point
	behind a wall from the probe does not take its light; and the part of its rays that met a back face: a probe in
	a wall is not read. Apart from the cube, the lights' own radiance at the probe (the mean over the sphere), which
	the cube leaves out as the surfaces' lighting does: what has no surface takes it (around).

	  probe  12 uint: 0-5 the faces as RGB9E5 (+x, -x, +y, -y, +z, -z), 6-8 the six distances as halves, 9 the tag,
	         10 the updates it holds (bits 0-7) and the back faces' part times 255 (bits 8-15), 11 the lights as RGB9E5

	internal/rtVolume.hlsl updates every fourth probe a frame with RT_VOLUME_RAYS rays.
*/

#include "rtCache.hlsli"

static const uint RT_VOLUME_CASCADES = 2;
static const uint3 RT_VOLUME_DIMS = uint3( 32, 32, 16 );
static const int3 RT_VOLUME_HALF = int3( 16, 16, 8 );
static const float RT_VOLUME_SPACING = 64.0;
static const uint RT_VOLUME_PROBES = 32 * 32 * 16;		// per cascade
static const uint RT_VOLUME_BYTES = 48;					// per probe
static const uint RT_VOLUME_RAYS = 8;
static const float RT_VOLUME_MOST_BACK = 0.25;			// of the rays: more, and the probe is in a wall

struct RtVolumeView {
	uint	probes;		// raw SRV; 0: no volume
	float3	eye;
};

float RtVolumeSpacing( uint cascade ) {
	return RT_VOLUME_SPACING * float( 1u << ( 2 * cascade ) );
}

int3 RtVolumeEyeCell( float3 eye, uint cascade ) {
	return int3( floor( eye / RtVolumeSpacing( cascade ) ) );
}

bool RtVolumeInWindow( int3 cell, int3 eyeCell ) {
	const int3 d = cell - eyeCell;
	return all( d >= -RT_VOLUME_HALF ) && all( d < RT_VOLUME_HALF );
}

uint RtVolumeTag( int3 cell ) {
	const uint3 high = ( uint3( cell ) >> uint3( 5, 5, 4 ) ) & 255u;
	return high.x | ( high.y << 8 ) | ( high.z << 16 );
}

uint RtVolumeProbe( uint cascade, int3 cell ) {
	const uint3 a = uint3( cell ) & ( RT_VOLUME_DIMS - 1 );
	return cascade * RT_VOLUME_PROBES + ( a.z * RT_VOLUME_DIMS.y + a.y ) * RT_VOLUME_DIMS.x + a.x;
}

// The world cell of probe index in the cascade's window about eye.
int3 RtVolumeCellOf( uint probe, float3 eye, out uint cascade ) {
	cascade = probe / RT_VOLUME_PROBES;
	const uint inside = probe % RT_VOLUME_PROBES;
	const int3 address = int3( inside % RT_VOLUME_DIMS.x, ( inside / RT_VOLUME_DIMS.x ) % RT_VOLUME_DIMS.y, inside / ( RT_VOLUME_DIMS.x * RT_VOLUME_DIMS.y ) );
	const int3 low = RtVolumeEyeCell( eye, cascade ) - RT_VOLUME_HALF;
	return low + ( ( address - low ) & ( int3( RT_VOLUME_DIMS ) - 1 ) );
}

float3 RtVolumeCentre( int3 cell, uint cascade ) {
	return ( float3( cell ) + 0.5 ) * RtVolumeSpacing( cascade );
}

// Face k of the cube: 2 * axis, + 1 toward -axis.
float RtVolumeDistance( uint3 halves, uint face ) {
	const uint word = halves[face >> 1];
	return f16tof32( ( face & 1u ) != 0 ? ( word >> 16 ) : word );
}

// The light that falls on a surface at position turned along normal, unexposed, from the probes about it: by their
// distance, how much they face the surface, and none that a wall parts from the point. around: the mean over the six
// directions and the lights at the probe instead, for what has no side (smoke), the probes not weighed by facing.
// held: how much it holds.
float3 RtVolumeGather( RtVolumeView volume, float3 position, float3 normal, bool around, out float held ) {
	held = 0.0;
	if ( volume.probes == 0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	ByteAddressBuffer probes = ResourceDescriptorHeap[volume.probes];
	const float3 parts = normal * normal;
	float3 sum = float3( 0.0, 0.0, 0.0 );
	float left = 1.0;
	[loop]
	for ( uint cascade = 0; cascade < RT_VOLUME_CASCADES && left > 0.01; cascade++ ) {
		const float spacing = RtVolumeSpacing( cascade );
		const float3 q = position / spacing - 0.5;
		const float3 base = floor( q );
		const float3 f = q - base;
		const int3 first = int3( base );
		const int3 eyeCell = RtVolumeEyeCell( volume.eye, cascade );
		if ( !RtVolumeInWindow( first, eyeCell ) || !RtVolumeInWindow( first + 1, eyeCell ) ) {
			continue;
		}
		float3 here = float3( 0.0, 0.0, 0.0 );
		float weight = 0.0;
		float reach = 0.0;
		[loop]
		for ( uint corner = 0; corner < 8; corner++ ) {
			const int3 step = int3( corner & 1, ( corner >> 1 ) & 1, corner >> 2 );
			const int3 cell = first + step;
			const float3 w3 = lerp( 1.0 - f, f, float3( step ) );
			float w = w3.x * w3.y * w3.z;
			const uint at = RtVolumeProbe( cascade, cell ) * RT_VOLUME_BYTES;
			const uint2 meta = probes.Load2( at + 36 );
			if ( w <= 0.0 || meta.x != RtVolumeTag( cell ) || ( meta.y & 255u ) == 0
				|| float( ( meta.y >> 8 ) & 255u ) > RT_VOLUME_MOST_BACK * 255.0 ) {
				continue;
			}
			// past a wall the probe saw along an axis, the point is not in its room
			const float3 d = position - RtVolumeCentre( cell, cascade );
			const uint3 halves = probes.Load3( at + 24 );
			const float margin = 4.0 + 0.05 * spacing;
			[unroll]
			for ( uint axis = 0; axis < 3; axis++ ) {
				const float wall = RtVolumeDistance( halves, axis * 2 + ( ( d[axis] < 0.0 ) ? 1 : 0 ) );
				w *= saturate( ( wall + margin - abs( d[axis] ) ) / margin );
			}
			// a probe behind the surface counts less
			reach += w;
			if ( !around ) {
				const float toward = dot( -d, normal ) * rsqrt( max( dot( d, d ), 1e-4 ) );
				const float facing = 0.5 + 0.5 * toward;
				w *= facing * facing + 0.05;
			}
			if ( w <= 0.0 ) {
				continue;
			}
			const uint3 lowFaces = probes.Load3( at );
			const uint3 highFaces = probes.Load3( at + 12 );
			const uint faces[6] = { lowFaces.x, lowFaces.y, lowFaces.z, highFaces.x, highFaces.y, highFaces.z };
			float3 light = float3( 0.0, 0.0, 0.0 );
			if ( around ) {
				[unroll]
				for ( uint k = 0; k < 6; k++ ) {
					light += RtCacheUnpack( faces[k] ) * ( 1.0 / 6.0 );
				}
				light += RtCacheUnpack( probes.Load( at + 44 ) );
			} else {
				[unroll]
				for ( uint k = 0; k < 3; k++ ) {
					light += RtCacheUnpack( faces[k * 2 + ( ( normal[k] < 0.0 ) ? 1 : 0 )] ) * parts[k];
				}
			}
			here += light * w;
			weight += w;
		}
		if ( weight <= 0.0 ) {
			continue;
		}
		// the share of the corners that hold the point, not the facing, decides what the next cascade fills in
		const float taken = saturate( reach );
		sum += here / weight * ( left * taken );
		left *= 1.0 - taken;
	}
	held = 1.0 - left;
	return ( left < 1.0 ) ? sum / ( 1.0 - left ) : float3( 0.0, 0.0, 0.0 );
}

float3 RtVolumeHeld( RtVolumeView volume, float3 position, float3 normal, out float held ) {
	return RtVolumeGather( volume, position, normal, false, held );
}

float3 RtVolumeRead( RtVolumeView volume, float3 position, float3 normal ) {
	float held;
	return RtVolumeHeld( volume, position, normal, held );
}

// The mean light about position over the six directions, unexposed: for smoke, which has no side.
float3 RtVolumeAround( RtVolumeView volume, float3 position, out float held ) {
	return RtVolumeGather( volume, position, float3( 0.0, 0.0, 1.0 ), true, held );
}
