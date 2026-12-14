// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R31: the frame's samples of the irradiance cache (include/rtCache.hlsli) into its faces, a thread per face the
	frame touched. A face takes the mean of its samples, unexposed, as if they were that many more after those it
	holds (at most 255), but at least 1 / `most` of it: a new face at once, a face that many samples reach often
	averages more of them, and no face lags more than `most` frames. Its sums go back to zero, and so does the
	counter of the next frame, which this one does not use. CLEAR: a thread per face, every face and sum empty and
	both counters 0 (a new buffer holds whatever its memory held).
*/

#include "../include/rtCache.hlsli"

cbuffer CacheResolveParms : register( b0 ) {
	float4 eye;			// xyz the eye, w 1 / preExposure
	uint entriesUav;
	uint accumUav;
	uint touchedUav;
	uint capacity;
	uint parity;		// the frame's counter
	uint most;			// frames: a face takes at least 1 / most of the frame's mean
	uint2 unused;
};

// Rows of RT_CACHE_ROW threads: a dispatch has at most 65535 groups a side.
static const uint RT_CACHE_ROW = 65536;

[numthreads( 64, 1, 1 )]
void CSMain( uint3 dispatch : SV_DispatchThreadID ) {
	const uint thread = dispatch.y * RT_CACHE_ROW + dispatch.x;
	RWByteAddressBuffer entries = ResourceDescriptorHeap[entriesUav];
#if CLEAR
	if ( thread < RT_CACHE_FACES * RT_CACHE_CASCADES ) {
		RWByteAddressBuffer accum = ResourceDescriptorHeap[accumUav];
		entries.Store2( thread * 8, uint2( 0, 0 ) );
		accum.Store4( thread * 16, uint4( 0, 0, 0, 0 ) );
	}
	if ( thread == 0 ) {
		RWByteAddressBuffer touched = ResourceDescriptorHeap[touchedUav];
		touched.Store2( 0, uint2( 0, 0 ) );
	}
#else
	RWByteAddressBuffer accum = ResourceDescriptorHeap[accumUav];
	RWByteAddressBuffer touched = ResourceDescriptorHeap[touchedUav];
	if ( thread == 0 ) {
		touched.Store( ( 1u - parity ) * 4, 0u );
	}
	if ( thread >= min( touched.Load( parity * 4 ), capacity ) ) {
		return;
	}
	const uint index = touched.Load( RT_CACHE_TOUCHED_FIRST + thread * 4 );
	const uint4 sums = accum.Load4( index * 16 );
	accum.Store4( index * 16, uint4( 0, 0, 0, 0 ) );
	if ( sums.w == 0 ) {
		return;
	}

	// the world cell of the address in this frame's window
	const uint cascade = index / RT_CACHE_FACES;
	const uint cellIndex = ( index % RT_CACHE_FACES ) / 6;
	const int3 address = int3( cellIndex % RT_CACHE_SIZE, ( cellIndex / RT_CACHE_SIZE ) % RT_CACHE_SIZE, cellIndex / ( RT_CACHE_SIZE * RT_CACHE_SIZE ) );
	const int3 low = RtCacheEyeCell( eye.xyz, cascade ) - RT_CACHE_HALF;
	const int3 cell = low + ( ( address - low ) & int( RT_CACHE_SIZE - 1 ) );
	const uint tag = RtCacheTag( cell );

	const uint2 entry = entries.Load2( index * 8 );
	const bool held = ( entry.y & 255u ) != 0 && ( entry.y >> 8 ) == tag;
	const float before = held ? float( entry.y & 255u ) : 0.0;
	const float3 kept = held ? RtCacheUnpack( entry.x ) : float3( 0.0, 0.0, 0.0 );
	const float3 mean = float3( sums.xyz ) * ( eye.w / ( RT_CACHE_FIXED * float( sums.w ) ) );
	const float part = max( float( sums.w ) / ( before + float( sums.w ) ), 1.0 / float( max( most, 1u ) ) );
	const float3 value = kept + ( mean - kept ) * part;
	const uint count = min( uint( before ) + sums.w, 255u );
	entries.Store2( index * 8, uint2( RtCachePack( value ), ( tag << 8 ) | count ) );
#endif
}
