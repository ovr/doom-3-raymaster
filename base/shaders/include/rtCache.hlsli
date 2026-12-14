// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R31, the irradiance cache: the light that falls on the surfaces around the eye but straight from a light, kept in
	the world over the frames, so that a hit lit by the lights also sends on what reaches it by bounces. Three cascades
	of RT_CACHE_SIZE^3 cells, RT_CACHE_CELL units a side in the first and twice that in each next, about the eye's
	cell; a cell keeps six faces, one per direction of the axes, so that the two sides of a thin wall stay apart. A
	face holds the mean of the light that comes over the half sphere about its axis by the cosine, unexposed: a
	surface of albedo a there sends on a times it.

	The cells are addressed by their world cell modulo RT_CACHE_SIZE, so the cascades scroll with the eye and nothing
	moves; a face's tag names the world cell it holds (the bits above the address, 8 per axis), and a face of another
	cell is empty.

	  entries  uint2 per face: x the value as RGB9E5, y the tag << 8 | how many samples it holds (at most 255)
	  accum    uint4 per face: the frame's samples, exposed, times RT_CACHE_FIXED, and their count; added with
	           integer atomics, so the sum does not depend on the order of the threads
	  touched  uint 0 and 1 the counters of the even and the odd frames, then the faces the frame touched first

	A face index is ( ( cascade * RT_CACHE_SIZE^3 + cell ) * 6 + face ), cell x fastest; face 2 * axis, + 1 toward -axis.
*/

static const uint RT_CACHE_CASCADES = 3;
static const uint RT_CACHE_SIZE = 64;
static const int RT_CACHE_HALF = 32;
static const float RT_CACHE_CELL = 16.0;
static const uint RT_CACHE_CELLS = RT_CACHE_SIZE * RT_CACHE_SIZE * RT_CACHE_SIZE;
static const uint RT_CACHE_FACES = RT_CACHE_CELLS * 6;		// per cascade
static const float RT_CACHE_FIXED = 1024.0;
static const float RT_CACHE_MOST = 64.0;					// of a sample, exposed
static const float RT_CACHE_MOST_ALBEDO = 0.9;				// what a hit scatters on, at most: the bounces converge
static const uint RT_CACHE_TOUCHED_FIRST = 8;				// the byte of the first touched face

// What a pass that reads the cache needs.
struct RtCacheView {
	uint	entries;	// raw SRV; 0: no cache
	float3	eye;
};

float RtCacheCellSize( uint cascade ) {
	return RT_CACHE_CELL * float( 1u << cascade );
}

int3 RtCacheEyeCell( float3 eye, uint cascade ) {
	return int3( floor( eye / RtCacheCellSize( cascade ) ) );
}

// Whether the world cell lies in the cascade's window about the eye: there no two cells share an address.
bool RtCacheInWindow( int3 cell, int3 eyeCell ) {
	const int3 d = cell - eyeCell;
	return all( d >= -RT_CACHE_HALF ) && all( d < RT_CACHE_HALF );
}

uint RtCacheTag( int3 cell ) {
	const uint3 high = ( uint3( cell ) >> 6 ) & 255u;
	return high.x | ( high.y << 8 ) | ( high.z << 16 );
}

uint RtCacheFace( uint cascade, int3 cell, uint face ) {
	const uint3 a = uint3( cell ) & ( RT_CACHE_SIZE - 1 );
	return ( cascade * RT_CACHE_CELLS + ( a.z * RT_CACHE_SIZE + a.y ) * RT_CACHE_SIZE + a.x ) * 6 + face;
}

// The face whose axis lies nearest normal.
uint RtCacheMainFace( float3 normal ) {
	const float3 a = abs( normal );
	const uint axis = ( a.x >= a.y && a.x >= a.z ) ? 0 : ( ( a.y >= a.z ) ? 1 : 2 );
	return axis * 2 + ( ( normal[axis] < 0.0 ) ? 1 : 0 );
}

// RGB9E5, as DXGI_FORMAT_R9G9B9E5_SHAREDEXP: 9 bits of mantissa per channel under one exponent.
uint RtCachePack( float3 rgb ) {
	const float most = 65408.0;
	const float3 c = clamp( rgb, 0.0, most );
	const float top = max( c.r, max( c.g, c.b ) );
	int exponent = max( -16, int( floor( log2( max( top, 1e-30 ) ) ) ) ) + 1 + 15;
	float scale = exp2( float( exponent - 15 - 9 ) );
	if ( uint( floor( top / scale + 0.5 ) ) == 512 ) {
		exponent++;
		scale *= 2.0;
	}
	const uint3 m = uint3( floor( c / scale + 0.5 ) );
	return m.r | ( m.g << 9 ) | ( m.b << 18 ) | ( uint( exponent ) << 27 );
}

float3 RtCacheUnpack( uint packed ) {
	const float scale = exp2( float( int( packed >> 27 ) - 15 - 9 ) );
	return float3( packed & 511u, ( packed >> 9 ) & 511u, ( packed >> 18 ) & 511u ) * scale;
}

// The light that falls on a surface at position turned along normal, but straight from a light, unexposed: the
// cells about the point half a cell off the surface, by their distance and the normal's part of each face, from
// the finest cascade that holds them; what it lacks the next fills in.
// held: how much of it the cache holds, 0 nothing.
float3 RtCacheHeld( RtCacheView cache, float3 position, float3 normal, out float held ) {
	held = 0.0;
	if ( cache.entries == 0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	ByteAddressBuffer entries = ResourceDescriptorHeap[cache.entries];
	const float3 parts = normal * normal;
	float3 sum = float3( 0.0, 0.0, 0.0 );
	float left = 1.0;
	[loop]
	for ( uint cascade = 0; cascade < RT_CACHE_CASCADES && left > 0.01; cascade++ ) {
		const float size = RtCacheCellSize( cascade );
		const float3 q = position / size + normal * 0.5 - 0.5;
		const float3 base = floor( q );
		const float3 f = q - base;
		const int3 first = int3( base );
		const int3 eyeCell = RtCacheEyeCell( cache.eye, cascade );
		if ( !RtCacheInWindow( first, eyeCell ) || !RtCacheInWindow( first + 1, eyeCell ) ) {
			continue;
		}
		float3 here = float3( 0.0, 0.0, 0.0 );
		float weight = 0.0;
		[loop]
		for ( uint corner = 0; corner < 8; corner++ ) {
			const int3 step = int3( corner & 1, ( corner >> 1 ) & 1, corner >> 2 );
			const int3 cell = first + step;
			const float3 w3 = lerp( 1.0 - f, f, float3( step ) );
			const float w = w3.x * w3.y * w3.z;
			const uint tag = RtCacheTag( cell );
			[unroll]
			for ( uint axis = 0; axis < 3; axis++ ) {
				if ( parts[axis] < 1e-3 || w <= 0.0 ) {
					continue;
				}
				const uint face = axis * 2 + ( ( normal[axis] < 0.0 ) ? 1 : 0 );
				const uint2 entry = entries.Load2( RtCacheFace( cascade, cell, face ) * 8 );
				if ( ( entry.y & 255u ) != 0 && ( entry.y >> 8 ) == tag ) {
					here += RtCacheUnpack( entry.x ) * ( w * parts[axis] );
					weight += w * parts[axis];
				}
			}
		}
		sum += here * left;
		left *= saturate( 1.0 - weight );
	}
	// what no cascade holds takes the mean of what they do
	held = 1.0 - left;
	return ( left < 1.0 ) ? sum / ( 1.0 - left ) : float3( 0.0, 0.0, 0.0 );
}

float3 RtCacheRead( RtCacheView cache, float3 position, float3 normal ) {
	float held;
	return RtCacheHeld( cache, position, normal, held );
}

// RtCacheRead with one of the eight cells, taken as often as its trilinear weight by corner in [0, 1)^3, at an
// eighth of the loads: for what is filtered or averaged after. A cell the cascade does not hold (past a wall) gives
// way to the nearest, which the trilinear weights favour too.
float3 RtCacheReadAt( RtCacheView cache, float3 position, float3 normal, float3 corner ) {
	if ( cache.entries == 0 ) {
		return float3( 0.0, 0.0, 0.0 );
	}
	ByteAddressBuffer entries = ResourceDescriptorHeap[cache.entries];
	const float3 parts = normal * normal;
	float3 sum = float3( 0.0, 0.0, 0.0 );
	float left = 1.0;
	[loop]
	for ( uint cascade = 0; cascade < RT_CACHE_CASCADES && left > 0.01; cascade++ ) {
		const float size = RtCacheCellSize( cascade );
		const float3 q = position / size + normal * 0.5 - 0.5;
		const float3 base = floor( q );
		const int3 first = int3( base );
		const int3 eyeCell = RtCacheEyeCell( cache.eye, cascade );
		if ( !RtCacheInWindow( first, eyeCell ) || !RtCacheInWindow( first + 1, eyeCell ) ) {
			continue;
		}
		const int3 drawn = int3( corner < q - base );
		const int3 nearest = int3( q - base >= 0.5 );
		float3 here = float3( 0.0, 0.0, 0.0 );
		float weight = 0.0;
		[loop]
		for ( uint attempt = 0; attempt < 2 && weight <= 0.0; attempt++ ) {
			if ( attempt == 1 && all( drawn == nearest ) ) {
				break;
			}
			const int3 cell = first + ( ( attempt == 0 ) ? drawn : nearest );
			const uint tag = RtCacheTag( cell );
			[unroll]
			for ( uint axis = 0; axis < 3; axis++ ) {
				if ( parts[axis] < 1e-3 ) {
					continue;
				}
				const uint face = axis * 2 + ( ( normal[axis] < 0.0 ) ? 1 : 0 );
				const uint2 entry = entries.Load2( RtCacheFace( cascade, cell, face ) * 8 );
				if ( ( entry.y & 255u ) != 0 && ( entry.y >> 8 ) == tag ) {
					here += RtCacheUnpack( entry.x ) * parts[axis];
					weight += parts[axis];
				}
			}
		}
		sum += here * left;
		left *= saturate( 1.0 - weight );
	}
	return ( left < 1.0 ) ? sum / ( 1.0 - left ) : float3( 0.0, 0.0, 0.0 );
}

// What a pass that adds samples to the cache needs.
struct RtCacheWriter {
	uint	accum;		// raw UAV
	uint	touched;	// raw UAV
	uint	capacity;	// faces the touched list holds
	uint	parity;		// the frame's counter
	float3	eye;
};

// A sample of the light that came to position from the half sphere about normal, exposed: into the frame's sums of
// the face nearest normal in every cascade whose window holds it.
void RtCacheAdd( RtCacheWriter writer, float3 position, float3 normal, float3 exposed ) {
	RWByteAddressBuffer accum = ResourceDescriptorHeap[writer.accum];
	RWByteAddressBuffer touched = ResourceDescriptorHeap[writer.touched];
	const uint3 value = uint3( floor( clamp( exposed, 0.0, RT_CACHE_MOST ) * RT_CACHE_FIXED + 0.5 ) );
	const uint face = RtCacheMainFace( normal );
	[loop]
	for ( uint cascade = 0; cascade < RT_CACHE_CASCADES; cascade++ ) {
		const float size = RtCacheCellSize( cascade );
		const int3 cell = int3( floor( position / size + normal * 0.5 ) );
		if ( !RtCacheInWindow( cell, RtCacheEyeCell( writer.eye, cascade ) ) ) {
			continue;
		}
		const uint index = RtCacheFace( cascade, cell, face );
		uint before;
		accum.InterlockedAdd( index * 16 + 12, 1u, before );
		accum.InterlockedAdd( index * 16 + 0, value.r );
		accum.InterlockedAdd( index * 16 + 4, value.g );
		accum.InterlockedAdd( index * 16 + 8, value.b );
		if ( before == 0 ) {
			uint at;
			touched.InterlockedAdd( writer.parity * 4, 1u, at );
			if ( at < writer.capacity ) {
				touched.Store( RT_CACHE_TOUCHED_FIRST + at * 4, index );
			}
		}
	}
}
