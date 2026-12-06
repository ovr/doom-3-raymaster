// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	The Combine LUT of the HDR resolve: one thread per texel of a 32^3 LUT that maps
	the exposed scene colour (linear Rec.709) to the sRGB-encoded output. Per texel:

	  decode       t = id / 31, c = k * ( 2^( t * L ) - 1 ): log spacing, c = 1 exactly on texel 17 (d3d12_Hdr.h)
	  white bal.   a 3 x 3 Bradford adaptation from the white of r_hdrWhiteTemp / Tint to the white of 6500 K
	  grade        saturation, contrast, gamma, gain and offset for shadows, midtones and
	               highlights, the global values folded in on the CPU, weighted by luma
	  curve        times the curve's scale (d3d12Lut::CurveScale), then 0 clamp, 1 AgX (minimal AgX, base or
	               punchy look), 2 a film curve in ACEScg, 3 the ACES 2.0 output transform (include/aces2.hlsli)
	  output       sRGB: AgX's curve is display-encoded already, the others go through the sRGB OETF

	For an HDR display (curve.y, the display's peak over the scene's white, above 0) the curves keep going where
	they would level off at white. Up to a pivot, where a curve's slope in log-log has fallen to 0.75, the
	result is the SDR one; above it that slope goes on, and from halfway to the peak it rolls off toward the
	peak. The output is then the display's linear value times curve.z (scene white over UI white), sRGB-encoded
	with the same curve above 1: what internal/blit.hlsl turns into nits. ACES 2.0 has a transform for every
	peak instead: the one of the peak with white at its 100 nits, taken as the scene's white.
*/

#include "../include/srgb.hlsli"

cbuffer LutParms : register( b0 ) {
	float4 whiteBalance0;	// rows of the matrix; w unused
	float4 whiteBalance1;
	float4 whiteBalance2;
	float4 grade[15];		// [region * 5 + n]: saturation, contrast, gamma, gain, offset; shadows, midtones, highlights
	float4 options;			// x shadowsMax, y highlightsMin, z tonemapper, w AgX look
	float4 encoding;		// x k, y L, z white balance on, w grade on
	float4 curve;			// x the scale before the curve; HDR display: y peak / scene white, z scene white / UI white
	float4 aces2;			// x the peak of aces2Rows in nits, 0: they are not there
	float4 aces2Rows[747];	// ACES2_ROW_COUNT, neo/renderer/Aces2.h
};

#define ACES2_ROWS_IN_CBUFFER 1
#include "../include/aces2.hlsli"

cbuffer LutTarget : register( b1 ) {
	uint lutUav;
};

static const float3 LUMA_709 = float3( 0.2126, 0.7152, 0.0722 );

float3 ColorCorrect( float3 c, uint region ) {
	const float4 saturation = grade[region * 5 + 0];
	const float4 contrast = grade[region * 5 + 1];
	const float4 gamma = grade[region * 5 + 2];
	const float4 gain = grade[region * 5 + 3];
	const float4 offset = grade[region * 5 + 4];
	const float luma = dot( c, LUMA_709 );
	c = max( 0.0, lerp( luma.xxx, c, saturation.xyz * saturation.w ) );
	c = pow( c * ( 1.0 / 0.18 ), contrast.xyz * contrast.w ) * 0.18;
	c = pow( c, 1.0 / ( gamma.xyz * gamma.w ) );
	return c * ( gain.xyz * gain.w ) + ( offset.xyz + offset.w );
}

float3 ColorCorrectAll( float3 c ) {
	const float luma = dot( c, LUMA_709 );
	const float shadows = 1.0 - smoothstep( 0.0, options.x, luma );
	const float highlights = smoothstep( options.y, 1.0, luma );
	const float midtones = 1.0 - shadows - highlights;
	return ColorCorrect( c, 0 ) * shadows + ColorCorrect( c, 1 ) * midtones + ColorCorrect( c, 2 ) * highlights;
}

// Minimal AgX (Benjamin Wrensch's fit of Troy Sobotka's AgX): the inset matrix, a log2 encoding of -12.47 to
// +4.03 EV around 0.18, the sigmoid as a polynomial, the look as an ASC CDL, then the outset matrix.
static const float3x3 AGX_INSET = float3x3(
	0.842479062253094, 0.0423282422610123, 0.0423756549057051,
	0.0784335999999992, 0.878468636469772, 0.0784336,
	0.0792237451477643, 0.0791661274605434, 0.879142973793104 );
static const float3x3 AGX_OUTSET = float3x3(
	1.19687900512017, -0.0528968517574562, -0.0529716355144438,
	-0.0980208811401368, 1.15190312990417, -0.0980434501171241,
	-0.0990297440797205, -0.0989611768448433, 1.15107367264116 );

// What an HDR display shows of x, where the SDR curve gives sdr: the line through the pivot with the curve's
// slope there (log-log), rolled off toward white from halfway to it. All display linear, white above pivotSdr.
float3 ExtendCurve( float3 sdr, float3 x, float pivotX, float pivotSdr, float pivotSlope, float white ) {
	const float knee = lerp( pivotSdr, white, 0.5 );
	const float3 straight = pivotSdr * pow( max( x / pivotX, 1.0 ), pivotSlope );
	const float3 rolled = knee + ( white - knee ) * ( 1.0 - exp( ( knee - straight ) / ( white - knee ) ) );
	return select( x > pivotX, select( straight > knee, rolled, straight ), sdr );
}

// d ln( curve ) / d ln( x ) from the curve at x and at x * SLOPE_STEP.
static const float SLOPE_STEP = 1.001;
float CurveSlope( float at, float next ) {
	return log( next / at ) / log( SLOPE_STEP );
}

float3 AgxSigmoid( float3 x ) {
	const float3 x2 = x * x;
	const float3 x4 = x2 * x2;
	return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}

float3 Agx( float3 c, bool punchy ) {
	const float minEv = -12.47393;
	const float maxEv = 4.026069;
	c = mul( max( c, 1e-10 ), AGX_INSET );		// the rows are the columns of the GLSL original
	c = ( clamp( log2( c ), minEv, maxEv ) - minEv ) / ( maxEv - minEv );
	c = AgxSigmoid( c );
	if ( punchy ) {
		const float luma = dot( c, LUMA_709 );
		c = pow( max( c, 0.0 ), 1.35 );
		c = luma + 1.4 * ( c - luma );
	}
	return mul( c, AGX_OUTSET );
}

// AgX's curve alone, on the inset colour: display linear.
float3 AgxCurve( float3 inset ) {
	const float minEv = -12.47393;
	const float maxEv = 4.026069;
	return SRGBToLinear( AgxSigmoid( ( clamp( log2( inset ), minEv, maxEv ) - minEv ) / ( maxEv - minEv ) ) );
}

// Agx for an HDR display: display-encoded as Agx's, with values above 1.
float3 AgxHdr( float3 c, bool punchy, float white ) {
	const float PIVOT = 0.2074;		// where AgxCurve's slope is 0.75
	const float3 inset = mul( max( c, 1e-10 ), AGX_INSET );
	const float pivotSdr = AgxCurve( PIVOT.xxx ).x;
	const float pivotSlope = CurveSlope( pivotSdr, AgxCurve( ( PIVOT * SLOPE_STEP ).xxx ).x );
	c = LinearToSRGB( ExtendCurve( AgxCurve( inset ), inset, PIVOT, pivotSdr, pivotSlope, white ) );
	if ( punchy ) {
		const float luma = dot( c, LUMA_709 );
		c = pow( max( c, 0.0 ), 1.35 );
		c = luma + 1.4 * ( c - luma );
	}
	return mul( c, AGX_OUTSET );
}

// The filmic curve of UE4/5 (a fit of the ACES 1.0 RRT + ODT): in ACEScg (AP1), a log10 toe, a straight
// segment and a shoulder, desaturated before and after. Without the RRT's glow and red modifier.
static const float3x3 SRGB_TO_AP1 = float3x3(
	0.613097, 0.339523, 0.047379,
	0.070194, 0.916354, 0.013452,
	0.020616, 0.109570, 0.869815 );
static const float3x3 AP1_TO_SRGB = float3x3(
	1.704859, -0.621715, -0.083299,
	-0.130078, 1.140734, -0.010560,
	-0.023964, -0.128975, 1.153013 );
static const float3 AP1_LUMA = float3( 0.2722287168, 0.6740817658, 0.0536895174 );

// The curve alone, on a colour in AP1.
float3 FilmCurve( float3 color ) {
	const float slope = 0.88;
	const float toe = 0.55;
	const float shoulder = 0.26;
	const float blackClip = 0.0;
	const float whiteClip = 0.04;

	// 0.18 in gives 0.18 out on the toe
	const float toeScale = 1.0 + blackClip - toe;
	const float shoulderScale = 1.0 + whiteClip - shoulder;
	const float bt = ( 0.18 + blackClip ) / toeScale - 1.0;
	const float toeMatch = log10( 0.18 ) - 0.5 * log( ( 1.0 + bt ) / ( 1.0 - bt ) ) * ( toeScale / slope );
	const float straightMatch = ( 1.0 - toe ) / slope - toeMatch;
	const float shoulderMatch = shoulder / slope - straightMatch;

	const float3 logColor = log10( max( color, 1e-10 ) );
	const float3 straightColor = slope * ( logColor + straightMatch );
	float3 toeColor = -blackClip + ( 2.0 * toeScale ) / ( 1.0 + exp( ( -2.0 * slope / toeScale ) * ( logColor - toeMatch ) ) );
	float3 shoulderColor = ( 1.0 + whiteClip ) - ( 2.0 * shoulderScale ) / ( 1.0 + exp( ( 2.0 * slope / shoulderScale ) * ( logColor - shoulderMatch ) ) );
	toeColor = select( logColor < toeMatch, toeColor, straightColor );
	shoulderColor = select( logColor > shoulderMatch, shoulderColor, straightColor );

	float3 t = saturate( ( logColor - toeMatch ) / ( shoulderMatch - toeMatch ) );
	t = ( shoulderMatch < toeMatch ) ? 1.0 - t : t;
	t = ( 3.0 - 2.0 * t ) * t * t;
	return lerp( toeColor, shoulderColor, t );
}

// white: 0 for an SDR display, else what an HDR display's peak is in display linear.
float3 Filmic( float3 c, float white ) {
	const float PIVOT = 0.4372;		// where FilmCurve's slope is 0.75
	float3 color = max( 0.0, mul( SRGB_TO_AP1, c ) );
	color = lerp( dot( color, AP1_LUMA ).xxx, color, 0.96 );
	float3 toned = FilmCurve( color );
	if ( white > 0.0 ) {
		const float pivotSdr = FilmCurve( PIVOT.xxx ).x;
		const float pivotSlope = CurveSlope( pivotSdr, FilmCurve( ( PIVOT * SLOPE_STEP ).xxx ).x );
		toned = ExtendCurve( toned, color, PIVOT, pivotSdr, pivotSlope, white );
	}
	toned = lerp( dot( toned, AP1_LUMA ).xxx, toned, 0.93 );
	return max( 0.0, mul( AP1_TO_SRGB, max( 0.0, toned ) ) );
}

[numthreads( 4, 4, 4 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( id >= 32 ) ) {
		return;
	}
	RWTexture3D<float4> lut = ResourceDescriptorHeap[lutUav];
	float3 c = encoding.x * ( exp2( ( float3( id ) / 31.0 ) * encoding.y ) - 1.0 );
	if ( encoding.z != 0.0 ) {
		c = max( 0.0, float3( dot( whiteBalance0.xyz, c ), dot( whiteBalance1.xyz, c ), dot( whiteBalance2.xyz, c ) ) );
	}
	if ( encoding.w != 0.0 ) {
		c = max( 0.0, ColorCorrectAll( c ) );
	}
	c *= curve.x;
	float3 output;
	const uint tonemapper = uint( options.z );
	const float white = curve.y;
	if ( white > 0.0 ) {
		float3 display;
		if ( tonemapper == 1 ) {
			display = SRGBToLinear( max( AgxHdr( c, options.w != 0.0, white ), 0.0 ) );
		} else if ( tonemapper == 2 ) {
			display = Filmic( c, white );
		} else if ( tonemapper == 3 ) {
			display = Aces2OutputTransform( c, 0 );
		} else {
			display = ExtendCurve( c, c, 1.0, 1.0, 1.0, white );
		}
		lut[id] = float4( LinearToSRGB( min( display, white ) * curve.z ), 1.0 );
		return;
	}
	if ( tonemapper == 1 ) {
		output = Agx( c, options.w != 0.0 );
	} else if ( tonemapper == 2 ) {
		output = LinearToSRGB( saturate( Filmic( c, 0.0 ) ) );
	} else if ( tonemapper == 3 ) {
		output = LinearToSRGB( saturate( Aces2OutputTransform( c, 0 ) ) );
	} else {
		output = LinearToSRGB( saturate( c ) );
	}
	lut[id] = float4( saturate( output ), 1.0 );
}
