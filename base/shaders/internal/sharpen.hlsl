// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	The sharpen after TAA (d3d12_Hdr.h): a thread per pixel of TAA's output rectangle, a contrast-adaptive sharpen of
	the cross about it (the pixel c and its four neighbours, clamped to the rectangle) in the perceptual domain
	p = x / ( 1 + x ) of the pre-exposed scene, where a highlight weighs no more than 1:

	  out = ( c + lobe * ring ) / ( 1 + 4 lobe ),  ring the neighbours' sum, lobe in [ -LIMIT, 0 ]

	The lobe is the most that every channel allows before out would leave the cross's min and max (no ringing, no
	halo), at most LIMIT, times strength, and up to half less where the centre stands apart from its whole ring
	(noise). Back by p / ( 1 - p ), kept in the cross's range, rounded to the nearest half; a lobe of 0 keeps the texel.
*/

#include "../include/srgb.hlsli"

cbuffer SharpenParms : register( b0 ) {
	int4 rect;			// x, y, width, height of TAA's output in its texture
	float strength;		// the lobe's scale, 0 .. 1 (r_taaSharpness)
	uint inputSrv;
	uint outputUav;
	uint unused;
};

// The strongest lobe: out = 4 c - 0.75 ring, the divisor 1 + 4 lobe a quarter.
static const float LIMIT = 0.1875;

float Luma( float3 c ) {
	return dot( c, float3( 0.2126, 0.7152, 0.0722 ) );
}

// A NaN or an infinity becomes 0.
float4 Tap( Texture2D<float4> input, int2 pixel ) {
	const float4 c = input.Load( int3( clamp( pixel, rect.xy, rect.xy + rect.zw - 1 ), 0 ) );
	return select( isfinite( c ), c, float4( 0.0, 0.0, 0.0, 0.0 ) );
}

float3 Perceptual( float3 x ) {
	return x / ( 1.0 + x );
}

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( id.xy >= uint2( rect.zw ) ) ) {
		return;
	}
	const int2 pixel = rect.xy + int2( id.xy );
	Texture2D<float4> input = ResourceDescriptorHeap[inputSrv];
	const float4 centre = Tap( input, pixel );
	const float3 c = clamp( centre.rgb, 0.0, HALF_MAX );
	const float3 n = clamp( Tap( input, pixel + int2( 0, 1 ) ).rgb, 0.0, HALF_MAX );
	const float3 s = clamp( Tap( input, pixel - int2( 0, 1 ) ).rgb, 0.0, HALF_MAX );
	const float3 w = clamp( Tap( input, pixel - int2( 1, 0 ) ).rgb, 0.0, HALF_MAX );
	const float3 e = clamp( Tap( input, pixel + int2( 1, 0 ) ).rgb, 0.0, HALF_MAX );
	const float3 low = min( c, min( min( n, s ), min( w, e ) ) );
	const float3 high = max( c, max( max( n, s ), max( w, e ) ) );
	const float3 pc = Perceptual( c );
	const float3 pn = Perceptual( n );
	const float3 ps = Perceptual( s );
	const float3 pw = Perceptual( w );
	const float3 pe = Perceptual( e );
	const float3 lo = Perceptual( low );
	const float3 hi = Perceptual( high );
	const float3 ring = pn + ps + pw + pe;

	// Per channel the largest -lobe that keeps out at most hi where c lies above the ring's mean, at least lo where
	// below; the other bound then allows more than LIMIT. A flat cross allows nothing.
	const float3 toHigh = ( hi - pc ) / max( 4.0 * hi - ring, 1e-20 );
	const float3 toLow = ( pc - lo ) / max( ring - 4.0 * lo, 1e-20 );
	const float3 allowed = min( toHigh, toLow );
	float lobe = -min( min( allowed.r, min( allowed.g, allowed.b ) ), LIMIT ) * strength;
	const float lc = Luma( pc );
	const float ln = Luma( pn );
	const float ls = Luma( ps );
	const float lw = Luma( pw );
	const float le = Luma( pe );
	const float range = max( lc, max( max( ln, ls ), max( lw, le ) ) ) - min( lc, min( min( ln, ls ), min( lw, le ) ) );
	const float apart = saturate( abs( 0.25 * ( ln + ls + lw + le ) - lc ) / max( range, 1e-20 ) );
	lobe *= 1.0 - 0.5 * apart;

	float3 result = c;
	if ( lobe < 0.0 ) {
		const float3 p = clamp( ( pc + lobe * ring ) / ( 1.0 + 4.0 * lobe ), lo, hi );
		result = HalfNearest( clamp( p / ( 1.0 - p ), low, high ) );
	}
	RWTexture2D<float4> output = ResourceDescriptorHeap[outputUav];
	output[pixel] = float4( result, centre.a );
}
