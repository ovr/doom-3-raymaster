// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "Aces2.h"

#include <array>
#include <cmath>

/*
	Three parts (Aces2.h has the transform's stages and the rows of the tables):

	  the types    float3, float4, float3x3 and the intrinsics of HLSL under their HLSL names, inside the
	               namespace, where they hide the C library's
	  the mirror   the transform, between the two "mirror" marks: the same text as base/shaders/include/aces2.hlsli
	               but for Aces2Row and Aces2Matrix, so the two can be diffed. Change both together.
	  the builder  Aces2_BuildTables: the colour appearance model's constants per set of primaries, the tonescale's,
	               then three searches per hue: the reach gamut's M (AP1 at limit_J_max), the cusp of the
	               limiting gamut (along the edges of its RGB cube), and the gamma of the hull above the cusp

	The builder keeps the reference's float arithmetic and its search tolerances: the 3 x 3 matrices of the
	primaries alone are solved in double and rounded, as there.
*/

namespace aces2 {

using uint = unsigned int;

struct float3 {
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;
	float3() = default;
	float3( float x_, float y_, float z_ ) : x( x_ ), y( y_ ), z( z_ ) {}
};

struct float4 {
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;
	float w = 0.0f;
	float4() = default;
	float4( float x_, float y_, float z_, float w_ ) : x( x_ ), y( y_ ), z( z_ ), w( w_ ) {}
};

// rows
struct float3x3 {
	float3 r0;
	float3 r1;
	float3 r2;
	float3x3() = default;
	float3x3( float3 r0_, float3 r1_, float3 r2_ ) : r0( r0_ ), r1( r1_ ), r2( r2_ ) {}
};

using Aces2Tables = const aces2Tables_t &;

inline float pow( float x, float y ) {
	return ::powf( x, y );
}
inline float sqrt( float x ) {
	return ::sqrtf( x );
}
inline float abs( float x ) {
	return ::fabsf( x );
}
inline float min( float a, float b ) {
	return ::fminf( a, b );
}
inline float max( float a, float b ) {
	return ::fmaxf( a, b );
}
inline float cos( float x ) {
	return ::cosf( x );
}
inline float sin( float x ) {
	return ::sinf( x );
}
inline float atan2( float y, float x ) {
	return ::atan2f( y, x );
}
inline float log10( float x ) {
	return ::log10f( x );
}
inline float lerp( float a, float b, float t ) {
	return ( b - a ) * t + a;
}
inline float dot( float3 a, float3 b ) {
	return a.x * b.x + a.y * b.y + a.z * b.z;
}
inline float3 mul( float3x3 m, float3 v ) {
	return float3( dot( m.r0, v ), dot( m.r1, v ), dot( m.r2, v ) );
}

namespace {

float4 Aces2Row( Aces2Tables tables, uint row ) {
	const float * values = tables.rows.data() + static_cast<size_t>( row ) * 4;
	return float4( values[0], values[1], values[2], values[3] );
}

float3x3 Aces2Matrix( Aces2Tables tables, uint row ) {
	const float4 r0 = Aces2Row( tables, row );
	const float4 r1 = Aces2Row( tables, row + 1 );
	const float4 r2 = Aces2Row( tables, row + 2 );
	return float3x3( float3( r0.x, r0.y, r0.z ), float3( r1.x, r1.y, r1.z ), float3( r2.x, r2.y, r2.z ) );
}

// mirror: begin

static const float ACES2_PI = 3.14159265358979f;
static const float ACES2_CAM_NL_OFFSET = 27.13f;
static const float ACES2_SMOOTH_CUSPS = 0.12f;
static const float ACES2_CUSP_MID_BLEND = 1.3f;
static const float ACES2_FOCUS_GAIN_BLEND = 0.3f;
static const float ACES2_COMPRESSION_THRESHOLD = 0.75f;
static const int ACES2_HUE_UPPER_WRAP = 361;
// the search halves a range of at most 362 entries after its first step
static const uint ACES2_HUE_SEARCH_STEPS = 12u;

float3 Aces2Clamp( float3 v, float lo, float hi ) {
	return float3( min( max( v.x, lo ), hi ), min( max( v.y, lo ), hi ), min( max( v.z, lo ), hi ) );
}

float Aces2ConeFwd( float Rc ) {
	const float F_L_Y = pow( Rc, 0.42f );
	return F_L_Y / ( ACES2_CAM_NL_OFFSET + F_L_Y );
}

float Aces2ConeInv( float Ra ) {
	const float Ra_lim = min( Ra, 0.99f );
	const float F_L_Y = ( ACES2_CAM_NL_OFFSET * Ra_lim ) / ( 1.0f - Ra_lim );
	return pow( F_L_Y, 1.0f / 0.42f );
}

float Aces2SignedConeFwd( float v ) {
	const float Ra = Aces2ConeFwd( abs( v ) );
	return ( v < 0.0f ) ? -Ra : Ra;
}

float Aces2SignedConeInv( float v ) {
	const float Rc = Aces2ConeInv( abs( v ) );
	return ( v < 0.0f ) ? -Rc : Rc;
}

float3 Aces2RgbToAab( float3 rgb, float3x3 toCam, float3x3 toAab ) {
	const float3 rgb_m = mul( toCam, rgb );
	const float3 rgb_a = float3( Aces2SignedConeFwd( rgb_m.x ), Aces2SignedConeFwd( rgb_m.y ), Aces2SignedConeFwd( rgb_m.z ) );
	return mul( toAab, rgb_a );
}

// degrees in [0, 360]; a neutral's hue is 0, where atan2 of two zeros differs from one compiler to the next
float Aces2Hue( float a, float b ) {
	if ( a == 0.0f && b == 0.0f ) {
		return 0.0f;
	}
	const float h = 180.0f * atan2( b, a ) / ACES2_PI;
	return ( h < 0.0f ) ? h + 360.0f : h;
}

float3 Aces2AabToJMh( float3 Aab, float cz ) {
	if ( Aab.x <= 0.0f ) {
		return float3( 0.0f, 0.0f, 0.0f );
	}
	const float J = 100.0f * pow( Aab.x, cz );
	const float M = sqrt( Aab.y * Aab.y + Aab.z * Aab.z );
	return float3( J, M, Aces2Hue( Aab.y, Aab.z ) );
}

float3 Aces2JMhToAab( float3 JMh, float cos_hr, float sin_hr, float inv_cz ) {
	const float A = pow( JMh.x * ( 1.0f / 100.0f ), inv_cz );
	return float3( A, JMh.y * cos_hr, JMh.y * sin_hr );
}

float3 Aces2AabToRgb( float3 Aab, float3x3 fromAab, float3x3 fromCam ) {
	const float3 rgb_a = mul( fromAab, Aab );
	const float3 rgb_m = float3( Aces2SignedConeInv( rgb_a.x ), Aces2SignedConeInv( rgb_a.y ), Aces2SignedConeInv( rgb_a.z ) );
	return mul( fromCam, rgb_m );
}

float Aces2AToY( float A, float A_w_J, float F_L_n ) {
	return Aces2ConeInv( A_w_J * A ) / F_L_n;
}

float Aces2YToJ( float Y, float F_L_n, float inv_A_w_J, float cz ) {
	const float Ra = Aces2ConeFwd( Y * F_L_n );
	return 100.0f * pow( Ra * inv_A_w_J, cz );
}

// luminance in nits of a scene luminance where 100 is the scene's 1.0
float Aces2Tonescale( float Y_in, float s_2, float m_2, float g, float t_1 ) {
	const float f = m_2 * pow( Y_in / ( Y_in + s_2 ), g );
	return max( 0.0f, f * f / ( f + t_1 ) ) * 100.0f;
}

// the M of the hue that the chroma compression counts in: a fit of the reach gamut's shape
float Aces2ChromaCompressNorm( float cos_hr1, float sin_hr1, float chroma_compress_scale ) {
	const float cos_hr2 = 2.0f * cos_hr1 * cos_hr1 - 1.0f;
	const float sin_hr2 = 2.0f * cos_hr1 * sin_hr1;
	const float cos_hr3 = 4.0f * cos_hr1 * cos_hr1 * cos_hr1 - 3.0f * cos_hr1;
	const float sin_hr3 = 3.0f * sin_hr1 - 4.0f * sin_hr1 * sin_hr1 * sin_hr1;
	const float M = 11.34072f * cos_hr1 + 16.46899f * cos_hr2 + 7.88380f * cos_hr3 + 14.66441f * sin_hr1 + -6.37224f * sin_hr2 + 9.19364f * sin_hr3 + 77.12896f;
	return M * chroma_compress_scale;
}

float Aces2ToeFwd( float x, float limit, float k1_in, float k2_in ) {
	if ( x > limit ) {
		return x;
	}
	const float k2 = max( k2_in, 0.001f );
	const float k1 = sqrt( k1_in * k1_in + k2 * k2 );
	const float k3 = ( limit + k1 ) / ( limit + k2 );
	const float minus_b = k3 * x - k1;
	const float minus_ac = k2 * k3 * x;
	return 0.5f * ( minus_b + sqrt( minus_b * minus_b + 4.0f * minus_ac ) );
}

float Aces2ChromaCompress( float J, float M, float J_ts, float Mnorm, float reachMaxM, float limit_J_max, float model_gamma_inv, float sat, float sat_thr, float compr ) {
	if ( M == 0.0f ) {
		return M;
	}
	const float nJ = J_ts / limit_J_max;
	const float snJ = max( 0.0f, 1.0f - nJ );
	const float limit = pow( nJ, model_gamma_inv ) * reachMaxM / Mnorm;
	float M_cp = M * pow( J_ts / J, model_gamma_inv );
	M_cp = M_cp / Mnorm;
	M_cp = limit - Aces2ToeFwd( limit - M_cp, limit - 0.001f, snJ * sat, sqrt( nJ * nJ + sat_thr ) );
	M_cp = Aces2ToeFwd( M_cp, limit, nJ * compr, snJ );
	return M_cp * Mnorm;
}

float Aces2FocusGain( float J, float analytical_threshold, float limit_J_max, float focus_dist ) {
	float gain = limit_J_max * focus_dist;
	if ( J > analytical_threshold ) {
		float gain_adjustment = log10( ( limit_J_max - analytical_threshold ) / max( 0.0001f, limit_J_max - J ) );
		gain_adjustment = gain_adjustment * gain_adjustment + 1.0f;
		gain = gain * gain_adjustment;
	}
	return gain;
}

// where the compression line through ( J, M ) meets the J axis
float Aces2SolveJIntersect( float J, float M, float focusJ, float maxJ, float slope_gain ) {
	const float M_scaled = M / slope_gain;
	const float a = M_scaled / focusJ;
	if ( J < focusJ ) {
		const float b = 1.0f - M_scaled;
		const float c = -J;
		const float det = b * b - 4.0f * a * c;
		const float root = sqrt( det );
		return -2.0f * c / ( b + root );
	}
	const float b = -( 1.0f + M_scaled + maxJ * a );
	const float c = maxJ * M_scaled + J;
	const float det = b * b - 4.0f * a * c;
	const float root = sqrt( det );
	return -2.0f * c / ( b - root );
}

float Aces2SminScaled( float a, float b, float scale_reference ) {
	const float s_scaled = ACES2_SMOOTH_CUSPS * scale_reference;
	const float h = max( s_scaled - abs( a - b ), 0.0f ) / s_scaled;
	return min( a, b ) - h * h * h * s_scaled * ( 1.0f / 6.0f );
}

float Aces2CompressionVectorSlope( float intersectJ, float focusJ, float limitJmax, float slope_gain ) {
	const float direction_scaler = ( intersectJ < focusJ ) ? intersectJ : ( limitJmax - intersectJ );
	return direction_scaler * ( intersectJ - focusJ ) / ( focusJ * slope_gain );
}

// M where the line J = slope * M + J_axis_intersect meets the hull J = J_max * ( M / M_max ) ^ ( 1 / inv_gamma ):
// an estimate, the axis intersection is bent by the hull's curve first
float Aces2BoundaryIntersectionM( float J_axis_intersect, float slope, float inv_gamma, float J_max, float M_max, float J_intersection_reference ) {
	const float normalised_J = J_axis_intersect / J_intersection_reference;
	const float shifted_intersection = J_intersection_reference * pow( normalised_J, inv_gamma );
	return shifted_intersection * M_max / ( J_max - slope * M_max );
}

float Aces2FindGamutBoundaryIntersection( float cusp_J, float cusp_M, float J_max, float gamma_top_inv, float gamma_bottom_inv, float J_intersect_source, float slope, float J_intersect_cusp ) {
	const float M_boundary_lower = Aces2BoundaryIntersectionM( J_intersect_source, slope, gamma_bottom_inv, cusp_J, cusp_M, J_intersect_cusp );
	// the upper hull is flipped: zero at J_max, the slope negated
	const float f_J_intersect_cusp = J_max - J_intersect_cusp;
	const float f_J_intersect_source = J_max - J_intersect_source;
	const float f_JM_cusp_J = J_max - cusp_J;
	const float M_boundary_upper = Aces2BoundaryIntersectionM( f_J_intersect_source, -slope, gamma_top_inv, f_JM_cusp_J, cusp_M, f_J_intersect_cusp );
	return Aces2SminScaled( M_boundary_lower, M_boundary_upper, cusp_M );
}

float Aces2RemapM( float M, float gamut_boundary_M, float reach_boundary_M ) {
	const float boundary_ratio = gamut_boundary_M / reach_boundary_M;
	const float proportion = max( boundary_ratio, ACES2_COMPRESSION_THRESHOLD );
	const float threshold = proportion * gamut_boundary_M;
	if ( M <= threshold || proportion >= 1.0f ) {
		return M;
	}
	const float m_offset = M - threshold;
	const float gamut_offset = gamut_boundary_M - threshold;
	const float reach_offset = reach_boundary_M - threshold;
	const float scale = reach_offset / ( ( reach_offset / gamut_offset ) - 1.0f );
	const float nd = m_offset / scale;
	return threshold + scale * nd / ( 1.0f + nd );
}

float Aces2FocusJ( float cusp_J, float mid_J, float limit_J_max ) {
	return lerp( cusp_J, mid_J, min( 1.0f, ACES2_CUSP_MID_BLEND - ( cusp_J / limit_J_max ) ) );
}

float Aces2ReachMFromTable( float h, Aces2Tables tables ) {
	const uint base = uint( h );
	const float t = h - float( base );
	const uint i_lo = ACES2_ROW_REACH + 1u + base;
	return lerp( Aces2Row( tables, i_lo ).x, Aces2Row( tables, i_lo + 1u ).x, t );
}

// the upper entry of the two the hue lies between; the hues are close to one per degree, so the range is short
uint Aces2LookupHueInterval( float h, Aces2Tables tables, int search_lo, int search_hi ) {
	uint i = 1u + uint( h );
	const int lo = int( i ) + search_lo;
	const int hi = int( i ) + search_hi;
	uint i_lo = uint( ( lo < 0 ) ? 0 : lo );
	uint i_hi = uint( ( hi > ACES2_HUE_UPPER_WRAP ) ? ACES2_HUE_UPPER_WRAP : hi );
	for ( uint n = 0u; n < ACES2_HUE_SEARCH_STEPS; n++ ) {
		if ( i_lo + 1u < i_hi ) {
			if ( h > Aces2Row( tables, ACES2_ROW_CUSP + i ).w ) {
				i_lo = i;
			} else {
				i_hi = i;
			}
			i = ( i_lo + i_hi ) / 2u;
		}
	}
	return ( i_hi < 1u ) ? 1u : i_hi;
}

float3 Aces2GamutCompress( float3 JMh, float reachMaxM, Aces2Tables tables, float limit_J_max, float model_gamma_inv, float focus_dist, float lower_hull_gamma_inv, float mid_J, int search_lo, int search_hi ) {
	const float J = JMh.x;
	const float M = JMh.y;
	const float h = JMh.z;
	if ( J <= 0.0f ) {
		return float3( 0.0f, 0.0f, h );
	}
	if ( M <= 0.0f || J > limit_J_max ) {
		return float3( J, 0.0f, h );
	}

	const uint i_hi = Aces2LookupHueInterval( h, tables, search_lo, search_hi );
	const float4 cusp_lo = Aces2Row( tables, ACES2_ROW_CUSP + i_hi - 1u );
	const float4 cusp_hi = Aces2Row( tables, ACES2_ROW_CUSP + i_hi );
	const float t = ( h - cusp_lo.w ) / ( cusp_hi.w - cusp_lo.w );
	const float cusp_J = lerp( cusp_lo.x, cusp_hi.x, t );
	const float cusp_M = lerp( cusp_lo.y, cusp_hi.y, t );
	const float gamma_top_inv = lerp( cusp_lo.z, cusp_hi.z, t );
	const float focusJ = Aces2FocusJ( cusp_J, mid_J, limit_J_max );
	const float analytical_threshold = lerp( cusp_J, limit_J_max, ACES2_FOCUS_GAIN_BLEND );

	const float slope_gain = Aces2FocusGain( J, analytical_threshold, limit_J_max, focus_dist );
	const float J_intersect_source = Aces2SolveJIntersect( J, M, focusJ, limit_J_max, slope_gain );
	const float gamut_slope = Aces2CompressionVectorSlope( J_intersect_source, focusJ, limit_J_max, slope_gain );
	const float J_intersect_cusp = Aces2SolveJIntersect( cusp_J, cusp_M, focusJ, limit_J_max, slope_gain );
	const float gamut_boundary_M = Aces2FindGamutBoundaryIntersection( cusp_J, cusp_M, limit_J_max, gamma_top_inv, lower_hull_gamma_inv, J_intersect_source, gamut_slope, J_intersect_cusp );
	if ( gamut_boundary_M <= 0.0f ) {
		return float3( J, 0.0f, h );
	}
	const float reachBoundaryM = Aces2BoundaryIntersectionM( J_intersect_source, gamut_slope, model_gamma_inv, limit_J_max, reachMaxM, limit_J_max );
	const float remapped_M = Aces2RemapM( M, gamut_boundary_M, reachBoundaryM );
	return float3( J_intersect_source + remapped_M * gamut_slope, remapped_M, h );
}

float3 Aces2OutputTransform( float3 rec709, Aces2Tables tables ) {
	const float3x3 toAp1 = Aces2Matrix( tables, ACES2_ROW_INPUT );
	const float3x3 toCam = Aces2Matrix( tables, ACES2_ROW_TO_CAM );
	const float3x3 toAab = Aces2Matrix( tables, ACES2_ROW_TO_AAB );
	const float3x3 fromAab = Aces2Matrix( tables, ACES2_ROW_FROM_AAB );
	const float3x3 fromCam = Aces2Matrix( tables, ACES2_ROW_FROM_CAM );
	const float4 limits = Aces2Row( tables, ACES2_ROW_LIMITS );
	const float4 cam = Aces2Row( tables, ACES2_ROW_CAM );
	const float4 model = Aces2Row( tables, ACES2_ROW_SHARED );
	const float4 tonescale = Aces2Row( tables, ACES2_ROW_TONESCALE );
	const float4 chroma = Aces2Row( tables, ACES2_ROW_CHROMA );
	const float4 gamut = Aces2Row( tables, ACES2_ROW_GAMUT );
	const float F_L_n = cam.x;
	const float cz = cam.y;
	const float inv_cz = cam.z;
	const float A_w_J = cam.w;
	const float inv_A_w_J = model.x;
	const float limit_J_max = model.y;
	const float model_gamma_inv = model.z;

	const float3 ap1 = Aces2Clamp( mul( toAp1, rec709 ), 0.0f, limits.x );
	const float3 Aab = Aces2RgbToAab( ap1, toCam, toAab );
	const float3 JMh = Aces2AabToJMh( Aab, cz );

	const float reachMaxM = Aces2ReachMFromTable( JMh.z, tables );
	const float h_rad = ACES2_PI * JMh.z / 180.0f;
	const float cos_hr = cos( h_rad );
	const float sin_hr = sin( h_rad );
	const float Mnorm = Aces2ChromaCompressNorm( cos_hr, sin_hr, chroma.w );

	const float Y_in = Aces2AToY( max( Aab.x, 0.0f ), A_w_J, F_L_n );
	const float Y_ts = Aces2Tonescale( Y_in, tonescale.x, tonescale.y, tonescale.z, tonescale.w );
	const float J_ts = Aces2YToJ( Y_ts, F_L_n, inv_A_w_J, cz );
	const float M_cp = Aces2ChromaCompress( JMh.x, JMh.y, J_ts, Mnorm, reachMaxM, limit_J_max, model_gamma_inv, chroma.x, chroma.y, chroma.z );
	const float3 compressedJMh = Aces2GamutCompress( float3( J_ts, M_cp, JMh.z ), reachMaxM, tables, limit_J_max, model_gamma_inv, gamut.x, gamut.y, gamut.z, int( limits.z ), int( limits.w ) );

	const float3 Aab_out = Aces2JMhToAab( compressedJMh, cos_hr, sin_hr, inv_cz );
	const float3 rgb = Aces2AabToRgb( Aab_out, fromAab, fromCam );
	return Aces2Clamp( rgb, 0.0f, limits.y );
}

// mirror: end

using mat3d_t = std::array<double, 9>;

// CIE xy
struct primaries_t {
	double red[2];
	double green[2];
	double blue[2];
	double white[2];
};

constexpr primaries_t PRIMARIES_AP0 = { { 0.7347, 0.2653 }, { 0.0, 1.0 }, { 0.0001, -0.0770 }, { 0.32168, 0.33767 } };
constexpr primaries_t PRIMARIES_AP1 = { { 0.713, 0.293 }, { 0.165, 0.830 }, { 0.128, 0.044 }, { 0.32168, 0.33767 } };
constexpr primaries_t PRIMARIES_REC709 = { { 0.64, 0.33 }, { 0.30, 0.60 }, { 0.15, 0.06 }, { 0.3127, 0.3290 } };
// the model's own cone space, not CAM16's
constexpr primaries_t PRIMARIES_CAM16 = { { 0.8336, 0.1735 }, { 2.3854, -1.4659 }, { 0.087, -0.125 }, { 0.333, 0.333 } };

constexpr float REFERENCE_LUMINANCE = 100.0f;
constexpr float L_A = 100.0f;
constexpr float Y_B = 20.0f;
constexpr float SURROUND_C = 0.59f; // dim
constexpr float SURROUND_N_C = 0.9f;
constexpr float SMOOTH_M = 0.27f;
constexpr float FOCUS_DISTANCE = 1.35f;
constexpr float FOCUS_DISTANCE_SCALING = 1.75f;
constexpr float CHROMA_COMPRESS = 2.4f;
constexpr float CHROMA_COMPRESS_FACT = 3.3f;
constexpr float CHROMA_EXPAND = 1.3f;
constexpr float CHROMA_EXPAND_FACT = 0.69f;
constexpr float CHROMA_EXPAND_THR = 0.5f;
constexpr float HUE_LIMIT = 360.0f;
constexpr float GAMMA_MINIMUM = 0.0f;
constexpr float GAMMA_MAXIMUM = 5.0f;
constexpr float GAMMA_SEARCH_STEP = 0.4f;
constexpr float GAMMA_ACCURACY = 1e-5f;
constexpr float REACH_CUSP_TOLERANCE = 1e-3f;
constexpr float DISPLAY_CUSP_TOLERANCE = 1e-7f;

// the hue tables: entry 0 wraps below 0 degrees, 1 .. 360 are the hues, 361 and 362 wrap above 360
constexpr uint HUE_NOMINAL = 360;
constexpr uint HUE_FIRST = 1;
constexpr uint HUE_LAST = 360;
constexpr uint HUE_LOWER_WRAP = 0;
constexpr uint HUE_UPPER_WRAP = 361;

constexpr uint CUSP_CORNERS = 6;
constexpr uint TOTAL_CORNERS = CUSP_CORNERS + 2;
constexpr uint GAMMA_TESTS = 5;

using hueTable_t = std::array<float, ACES2_HUE_ENTRIES>;
using cuspTable_t = std::array<float3, ACES2_HUE_ENTRIES>; // J, M, 1 / the upper hull's gamma
using corners_t = std::array<float3, TOTAL_CORNERS>;

mat3d_t Mul( const mat3d_t & a, const mat3d_t & b ) {
	mat3d_t out = {};
	for ( int row = 0; row < 3; row++ ) {
		for ( int column = 0; column < 3; column++ ) {
			out[row * 3 + column] = a[row * 3 + 0] * b[0 * 3 + column] + a[row * 3 + 1] * b[1 * 3 + column] + a[row * 3 + 2] * b[2 * 3 + column];
		}
	}
	return out;
}

mat3d_t Invert( const mat3d_t & m ) {
	const double c00 = m[4] * m[8] - m[5] * m[7];
	const double c01 = m[5] * m[6] - m[3] * m[8];
	const double c02 = m[3] * m[7] - m[4] * m[6];
	const double invDet = 1.0 / ( m[0] * c00 + m[1] * c01 + m[2] * c02 );
	return { c00 * invDet, ( m[2] * m[7] - m[1] * m[8] ) * invDet, ( m[1] * m[5] - m[2] * m[4] ) * invDet,
		c01 * invDet, ( m[0] * m[8] - m[2] * m[6] ) * invDet, ( m[2] * m[3] - m[0] * m[5] ) * invDet,
		c02 * invDet, ( m[1] * m[6] - m[0] * m[7] ) * invDet, ( m[0] * m[4] - m[1] * m[3] ) * invDet };
}

// RGB → XYZ with Y = 1 for RGB = 1
mat3d_t RgbToXyz( const primaries_t & p ) {
	const mat3d_t xyz = { p.red[0], p.green[0], p.blue[0],
		p.red[1], p.green[1], p.blue[1],
		1.0 - p.red[0] - p.red[1], 1.0 - p.green[0] - p.green[1], 1.0 - p.blue[0] - p.blue[1] };
	const mat3d_t inverse = Invert( xyz );
	const double white[3] = { p.white[0] / p.white[1], 1.0, ( 1.0 - p.white[0] - p.white[1] ) / p.white[1] };
	mat3d_t out = {};
	for ( int i = 0; i < 3; i++ ) {
		const double gain = white[0] * inverse[i * 3 + 0] + white[1] * inverse[i * 3 + 1] + white[2] * inverse[i * 3 + 2];
		for ( int j = 0; j < 3; j++ ) {
			out[j * 3 + i] = gain * xyz[j * 3 + i];
		}
	}
	return out;
}

// source RGB → destination RGB with a Bradford adaptation of the source's white to the destination's
mat3d_t RgbToRgbBradford( const primaries_t & source, const primaries_t & destination ) {
	static constexpr mat3d_t BRADFORD = { 0.8951, 0.2664, -0.1614, -0.7502, 1.7135, 0.0367, 0.0389, -0.0685, 1.0296 };
	const mat3d_t sourceToXyz = RgbToXyz( source );
	const mat3d_t destinationToXyz = RgbToXyz( destination );
	double sourceCone[3];
	double destinationCone[3];
	for ( int i = 0; i < 3; i++ ) {
		sourceCone[i] = 0.0;
		destinationCone[i] = 0.0;
		for ( int j = 0; j < 3; j++ ) {
			// the white's XYZ is the sum of a row
			sourceCone[i] += BRADFORD[i * 3 + j] * ( sourceToXyz[j * 3 + 0] + sourceToXyz[j * 3 + 1] + sourceToXyz[j * 3 + 2] );
			destinationCone[i] += BRADFORD[i * 3 + j] * ( destinationToXyz[j * 3 + 0] + destinationToXyz[j * 3 + 1] + destinationToXyz[j * 3 + 2] );
		}
	}
	const mat3d_t scale = { destinationCone[0] / sourceCone[0], 0.0, 0.0, 0.0, destinationCone[1] / sourceCone[1], 0.0, 0.0, 0.0, destinationCone[2] / sourceCone[2] };
	const mat3d_t adapt = Mul( Invert( BRADFORD ), Mul( scale, BRADFORD ) );
	return Mul( Invert( destinationToXyz ), Mul( adapt, sourceToXyz ) );
}

float3x3 ToFloat( const mat3d_t & m ) {
	return float3x3( float3( static_cast<float>( m[0] ), static_cast<float>( m[1] ), static_cast<float>( m[2] ) ),
		float3( static_cast<float>( m[3] ), static_cast<float>( m[4] ), static_cast<float>( m[5] ) ),
		float3( static_cast<float>( m[6] ), static_cast<float>( m[7] ), static_cast<float>( m[8] ) ) );
}

mat3d_t ToDouble( const float3x3 & m ) {
	return { m.r0.x, m.r0.y, m.r0.z, m.r1.x, m.r1.y, m.r1.z, m.r2.x, m.r2.y, m.r2.z };
}

float3x3 InvertFloat( const float3x3 & m ) {
	return ToFloat( Invert( ToDouble( m ) ) );
}

float3x3 MulFloat( const float3x3 & a, const float3x3 & b ) {
	const float3 c0( b.r0.x, b.r1.x, b.r2.x );
	const float3 c1( b.r0.y, b.r1.y, b.r2.y );
	const float3 c2( b.r0.z, b.r1.z, b.r2.z );
	return float3x3( float3( dot( a.r0, c0 ), dot( a.r0, c1 ), dot( a.r0, c2 ) ), float3( dot( a.r1, c0 ), dot( a.r1, c1 ), dot( a.r1, c2 ) ), float3( dot( a.r2, c0 ), dot( a.r2, c1 ), dot( a.r2, c2 ) ) );
}

float3 Scale( float3 v, float s ) {
	return float3( v.x * s, v.y * s, v.z * s );
}

float3 Lerp3( float3 a, float3 b, float t ) {
	return float3( lerp( a.x, b.x, t ), lerp( a.y, b.y, t ), lerp( a.z, b.z, t ) );
}

// The colour appearance model for RGB of a set of primaries: its white is the model's white.
struct jmhParms_t {
	float3x3 toCam;
	float3x3 fromCam;
	float3x3 toAab;
	float3x3 fromAab;
	float F_L_n = 0.0f;
	float cz = 0.0f;
	float inv_cz = 0.0f;
	float A_w_J = 0.0f;
	float inv_A_w_J = 0.0f;
};

float ModelGamma() {
	return SURROUND_C * ( 1.48f + sqrt( Y_B / REFERENCE_LUMINANCE ) );
}

jmhParms_t InitJMhParms( const primaries_t & primaries ) {
	const float3x3 xyzToCam = ToFloat( Invert( RgbToXyz( PRIMARIES_CAM16 ) ) );
	const float3x3 rgbToXyz = ToFloat( RgbToXyz( primaries ) );
	const float3 XYZ_w = mul( rgbToXyz, float3( REFERENCE_LUMINANCE, REFERENCE_LUMINANCE, REFERENCE_LUMINANCE ) );
	const float Y_W = XYZ_w.y;
	const float3 RGB_w = mul( xyzToCam, XYZ_w );

	const float K = 1.0f / ( 5.0f * L_A + 1.0f );
	const float K4 = K * K * K * K;
	const float F_L = 0.2f * K4 * ( 5.0f * L_A ) + 0.1f * pow( ( 1.0f - K4 ), 2.0f ) * pow( 5.0f * L_A, 1.0f / 3.0f );

	jmhParms_t p;
	p.F_L_n = F_L / REFERENCE_LUMINANCE;
	p.cz = ModelGamma();
	p.inv_cz = 1.0f / p.cz;

	// the chromatic adaptation is folded into the matrix: the white's responses all become F_L
	const float3 D_RGB( p.F_L_n * Y_W / RGB_w.x, p.F_L_n * Y_W / RGB_w.y, p.F_L_n * Y_W / RGB_w.z );
	const float3 RGB_WC( D_RGB.x * RGB_w.x, D_RGB.y * RGB_w.y, D_RGB.z * RGB_w.z );
	const float3 RGB_AW( Aces2SignedConeFwd( RGB_WC.x ), Aces2SignedConeFwd( RGB_WC.y ), Aces2SignedConeFwd( RGB_WC.z ) );

	const float scale = 4.0f * REFERENCE_LUMINANCE;
	const float3x3 coneToAab( Scale( float3( 2.0f, 1.0f, 1.0f / 20.0f ), scale ), Scale( float3( 1.0f, -12.0f / 11.0f, 1.0f / 11.0f ), scale ), Scale( float3( 1.0f / 9.0f, 1.0f / 9.0f, -2.0f / 9.0f ), scale ) );
	const float A_w = dot( coneToAab.r0, RGB_AW );
	p.A_w_J = Aces2ConeFwd( F_L );
	p.inv_A_w_J = 1.0f / p.A_w_J;

	const float3x3 rgbToCam = MulFloat( xyzToCam, rgbToXyz );
	p.toCam = float3x3( Scale( Scale( rgbToCam.r0, REFERENCE_LUMINANCE ), D_RGB.x ), Scale( Scale( rgbToCam.r1, REFERENCE_LUMINANCE ), D_RGB.y ), Scale( Scale( rgbToCam.r2, REFERENCE_LUMINANCE ), D_RGB.z ) );
	p.fromCam = InvertFloat( p.toCam );
	p.toAab = float3x3( float3( coneToAab.r0.x / A_w, coneToAab.r0.y / A_w, coneToAab.r0.z / A_w ), Scale( Scale( coneToAab.r1, 43.0f ), SURROUND_N_C ), Scale( Scale( coneToAab.r2, 43.0f ), SURROUND_N_C ) );
	p.fromAab = InvertFloat( p.toAab );
	return p;
}

float3 RgbToJMh( float3 rgb, const jmhParms_t & p ) {
	return Aces2AabToJMh( Aces2RgbToAab( rgb, p.toCam, p.toAab ), p.cz );
}

float3 JMhToRgb( float3 JMh, const jmhParms_t & p ) {
	const float h_rad = ACES2_PI * JMh.z / 180.0f;
	return Aces2AabToRgb( Aces2JMhToAab( JMh, cos( h_rad ), sin( h_rad ), p.inv_cz ), p.fromAab, p.fromCam );
}

float YToJ( float Y, const jmhParms_t & p ) {
	return Aces2YToJ( Y, p.F_L_n, p.inv_A_w_J, p.cz );
}

struct tonescaleParms_t {
	float c_t = 0.0f;
	float s_2 = 0.0f;
	float m_2 = 0.0f;
	float g = 0.0f;
	float t_1 = 0.0f;
	float forward_limit = 0.0f;
	float log_peak = 0.0f;
};

tonescaleParms_t InitTonescaleParms( float peakLuminance ) {
	const float n = peakLuminance;
	const float n_r = 100.0f;		// nits of 1.0
	const float g = 1.15f;			// surround / contrast
	const float c = 0.18f;			// scene mid grey
	const float c_d = 10.013f;		// its nits at a peak of 100
	const float w_g = 0.14f;		// how much mid grey rises per stop of peak
	const float t_1 = 0.04f;		// the toe: flare
	const float r_hit_min = 128.0f; // the scene value that reaches the peak, at 100 and at 10000 nits
	const float r_hit_max = 896.0f;

	const float r_hit = r_hit_min + ( r_hit_max - r_hit_min ) * ( ::logf( n / n_r ) / ::logf( 10000.0f / 100.0f ) );
	const float m_0 = ( n / n_r );
	const float m_1 = 0.5f * ( m_0 + sqrt( m_0 * ( m_0 + 4.0f * t_1 ) ) );
	const float w_i = ::logf( n / 100.0f ) / ::logf( 2.0f );
	const float c_t = c_d / n_r * ( 1.0f + w_i * w_g );
	const float g_ip = 0.5f * ( c_t + sqrt( c_t * ( c_t + 4.0f * t_1 ) ) );
	const float u = pow( ( r_hit / m_1 ) / ( ( r_hit / m_1 ) + 1.0f ), g );
	const float m = m_1 / u;
	const float g_ipp2 = -( m_1 * pow( ( g_ip / m ), ( 1.0f / g ) ) ) / ( pow( g_ip / m, 1.0f / g ) - 1.0f );
	const float w_2 = c / g_ipp2;
	const float u_2 = pow( ( r_hit / m_1 ) / ( ( r_hit / m_1 ) + w_2 ), g );

	tonescaleParms_t t;
	t.c_t = c_t;
	t.s_2 = w_2 * m_1 * REFERENCE_LUMINANCE;
	t.m_2 = m_1 / u_2;
	t.g = g;
	t.t_1 = t_1;
	t.forward_limit = 8.0f * r_hit;
	t.log_peak = log10( n / n_r );
	return t;
}

// The six corners of the RGB cube that are no black and no white, ordered so that their hues rise.
float3 CuspCorner( uint corner ) {
	return float3( ( ( corner + 1 ) % CUSP_CORNERS ) < 3 ? 1.0f : 0.0f, ( ( corner + 5 ) % CUSP_CORNERS ) < 3 ? 1.0f : 0.0f, ( ( corner + 3 ) % CUSP_CORNERS ) < 3 ? 1.0f : 0.0f );
}

// corners[1 .. 6] from the lowest hue up, [0] and [7] their neighbours across 0 and 360 degrees
void RotateCorners( corners_t & corners, const std::array<float3, CUSP_CORNERS> & unsorted, uint minIndex ) {
	for ( uint i = 0; i != CUSP_CORNERS; i++ ) {
		corners[i + 1] = unsorted[( i + minIndex ) % CUSP_CORNERS];
	}
	corners[0] = corners[CUSP_CORNERS];
	corners[CUSP_CORNERS + 1] = corners[1];
}

void WrapCornerHues( corners_t & JMh ) {
	JMh[0].z = JMh[0].z - HUE_LIMIT;
	JMh[CUSP_CORNERS + 1].z = JMh[CUSP_CORNERS + 1].z + HUE_LIMIT;
}

void BuildLimitingCuspCorners( corners_t & rgbCorners, corners_t & jmhCorners, const jmhParms_t & p, float peakLuminance ) {
	std::array<float3, CUSP_CORNERS> rgb;
	std::array<float3, CUSP_CORNERS> jmh;
	uint minIndex = 0;
	for ( uint i = 0; i != CUSP_CORNERS; i++ ) {
		rgb[i] = Scale( CuspCorner( i ), peakLuminance / REFERENCE_LUMINANCE );
		jmh[i] = RgbToJMh( rgb[i], p );
		if ( jmh[i].z < jmh[minIndex].z ) {
			minIndex = i;
		}
	}
	RotateCorners( rgbCorners, rgb, minIndex );
	RotateCorners( jmhCorners, jmh, minIndex );
	WrapCornerHues( jmhCorners );
}

// The reach gamut has no top: its corners are where the cube's edges through black reach limitJ.
void FindReachCorners( corners_t & jmhCorners, const jmhParms_t & p, float limitJ, float maximumSource ) {
	std::array<float3, CUSP_CORNERS> jmh;
	const float limitA = pow( limitJ * ( 1.0f / 100.0f ), p.inv_cz );
	uint minIndex = 0;
	for ( uint i = 0; i != CUSP_CORNERS; i++ ) {
		const float3 rgbVector = CuspCorner( i );
		float lower = 0.0f;
		float upper = maximumSource;
		while ( ( upper - lower ) > REACH_CUSP_TOLERANCE ) {
			const float test = ( lower + upper ) / 2.0f;
			const float A = Aces2RgbToAab( Scale( rgbVector, test ), p.toCam, p.toAab ).x;
			if ( A < limitA ) {
				lower = test;
			} else {
				upper = test;
			}
			if ( A == limitA ) {
				break;
			}
		}
		jmh[i] = RgbToJMh( Scale( rgbVector, upper ), p );
		if ( jmh[i].z < jmh[minIndex].z ) {
			minIndex = i;
		}
	}
	RotateCorners( jmhCorners, jmh, minIndex );
	WrapCornerHues( jmhCorners );
}

// The hues of both sets of corners merged, each once; returns how many.
uint ExtractSortedCubeHues( std::array<float, 2 * CUSP_CORNERS> & sortedHues, const corners_t & reachJMh, const corners_t & displayJMh ) {
	uint count = 0;
	uint reachIndex = 1;
	uint displayIndex = 1;
	while ( reachIndex < CUSP_CORNERS + 1 || displayIndex < CUSP_CORNERS + 1 ) {
		const float reachHue = reachJMh[reachIndex].z;
		const float displayHue = displayJMh[displayIndex].z;
		if ( reachHue == displayHue ) {
			sortedHues[count] = reachHue;
			reachIndex++;
			displayIndex++;
		} else if ( reachHue < displayHue ) {
			sortedHues[count] = reachHue;
			reachIndex++;
		} else {
			sortedHues[count] = displayHue;
			displayIndex++;
		}
		count++;
	}
	return count;
}

void BuildHueSampleInterval( uint samples, float lower, float upper, hueTable_t & hueTable, uint base ) {
	const float delta = ( upper - lower ) / static_cast<float>( samples );
	for ( uint i = 0; i != samples; i++ ) {
		hueTable[base + i] = lower + static_cast<float>( i ) * delta;
	}
}

// About one hue per degree, but every corner of both gamuts is an entry: the cusp has its kinks there.
void BuildHueTable( hueTable_t & hueTable, const std::array<float, 2 * CUSP_CORNERS> & sortedHues, uint uniqueHues ) {
	const float idealSpacing = static_cast<float>( HUE_NOMINAL ) / HUE_LIMIT;
	std::array<uint, 2 * CUSP_CORNERS + 2> samplesCount = {};
	uint lastIndex = ~0u;
	uint minIndex = ( sortedHues[0] == 0.0f ) ? 0 : 1;
	for ( uint hueIndex = 0; hueIndex != uniqueHues; hueIndex++ ) {
		const uint rounded = static_cast<uint>( ::roundf( sortedHues[hueIndex] * idealSpacing ) );
		uint nominalIndex = ( rounded > minIndex ) ? rounded : minIndex;
		nominalIndex = ( nominalIndex < HUE_NOMINAL - 1 ) ? nominalIndex : HUE_NOMINAL - 1;
		if ( lastIndex == nominalIndex ) {
			// two corners in one entry: move the one before down if it has room, else this one up
			if ( hueIndex > 1 && samplesCount[hueIndex - 2] != ( samplesCount[hueIndex - 1] - 1 ) ) {
				samplesCount[hueIndex - 1] = samplesCount[hueIndex - 1] - 1;
			} else {
				nominalIndex = nominalIndex + 1;
			}
		}
		samplesCount[hueIndex] = ( nominalIndex < HUE_NOMINAL - 1 ) ? nominalIndex : HUE_NOMINAL - 1;
		lastIndex = minIndex = nominalIndex;
	}

	uint totalSamples = 0;
	uint i = 0;
	BuildHueSampleInterval( samplesCount[i], 0.0f, sortedHues[i], hueTable, totalSamples + 1 );
	totalSamples += samplesCount[i];
	for ( ++i; i != uniqueHues; ++i ) {
		const uint samples = samplesCount[i] - samplesCount[i - 1];
		BuildHueSampleInterval( samples, sortedHues[i - 1], sortedHues[i], hueTable, totalSamples + 1 );
		totalSamples += samples;
	}
	BuildHueSampleInterval( HUE_NOMINAL - totalSamples, sortedHues[i - 1], HUE_LIMIT, hueTable, totalSamples + 1 );

	hueTable[HUE_LOWER_WRAP] = hueTable[HUE_LAST] - HUE_LIMIT;
	hueTable[HUE_UPPER_WRAP] = hueTable[HUE_FIRST] + HUE_LIMIT;
	hueTable[HUE_UPPER_WRAP + 1] = hueTable[HUE_FIRST + 1] + HUE_LIMIT;
}

// The cusp of a hue lies on an edge of the cube between two corners: a bisection along that edge.
// previous is the edge and the place the hue before ended at: the hues rise, so the search goes on from there.
float3 FindDisplayCuspForHue( float hue, const corners_t & rgbCorners, const corners_t & jmhCorners, const jmhParms_t & p, std::array<float, 2> & previous ) {
	uint upperCorner = 1;
	for ( uint i = upperCorner; i != TOTAL_CORNERS; i++ ) {
		if ( jmhCorners[i].z > hue ) {
			upperCorner = i;
			break;
		}
	}
	const uint lowerCorner = upperCorner - 1;
	if ( jmhCorners[lowerCorner].z == hue ) {
		return jmhCorners[lowerCorner];
	}

	const float3 cuspLower = rgbCorners[lowerCorner];
	const float3 cuspUpper = rgbCorners[upperCorner];
	float lowerT = ( static_cast<float>( upperCorner ) == previous[0] ) ? previous[1] : 0.0f;
	float upperT = 1.0f;
	while ( ( upperT - lowerT ) > DISPLAY_CUSP_TOLERANCE ) {
		const float sampleT = ( lowerT + upperT ) / 2.0f;
		const float3 JMh = RgbToJMh( Lerp3( cuspLower, cuspUpper, sampleT ), p );
		// a hue outside the two corners' has crossed 0 or 360 degrees
		if ( JMh.z < jmhCorners[lowerCorner].z ) {
			upperT = sampleT;
		} else if ( JMh.z >= jmhCorners[upperCorner].z ) {
			lowerT = sampleT;
		} else if ( JMh.z > hue ) {
			upperT = sampleT;
		} else {
			lowerT = sampleT;
		}
	}
	const float sampleT = ( lowerT + upperT ) / 2.0f;
	previous[0] = static_cast<float>( upperCorner );
	previous[1] = sampleT;
	return RgbToJMh( Lerp3( cuspLower, cuspUpper, sampleT ), p );
}

void BuildCuspTable( cuspTable_t & cuspTable, const hueTable_t & hueTable, const corners_t & rgbCorners, const corners_t & jmhCorners, const jmhParms_t & p ) {
	std::array<float, 2> previous = { 0.0f, 0.0f };
	for ( uint i = HUE_FIRST; i != HUE_UPPER_WRAP; i++ ) {
		const float3 JMh = FindDisplayCuspForHue( hueTable[i], rgbCorners, jmhCorners, p, previous );
		// M grows by what the smoothed minimum of the two hulls cuts off the cusp
		cuspTable[i] = float3( JMh.x, JMh.y * ( 1.0f + SMOOTH_M * ACES2_SMOOTH_CUSPS ), 0.0f );
	}
	cuspTable[HUE_LOWER_WRAP] = cuspTable[HUE_LAST];
	cuspTable[HUE_UPPER_WRAP] = cuspTable[HUE_FIRST];
	cuspTable[HUE_UPPER_WRAP + 1] = cuspTable[HUE_FIRST + 1];
}

bool AnyBelowZero( float3 rgb ) {
	return rgb.x < 0.0f || rgb.y < 0.0f || rgb.z < 0.0f;
}

// Per degree of hue, the M at which the reach gamut's RGB turns negative at limit_J_max.
void MakeReachMTable( hueTable_t & reachTable, const jmhParms_t & p, float limit_J_max ) {
	constexpr float SEARCH_RANGE = 50.0f;
	constexpr float SEARCH_MAXIMUM = 1300.0f;
	for ( uint i = 0; i < HUE_NOMINAL; i++ ) {
		const float hue = static_cast<float>( i );
		float low = 0.0f;
		float high = low + SEARCH_RANGE;
		bool outside = false;
		while ( !outside && high < SEARCH_MAXIMUM ) {
			outside = AnyBelowZero( JMhToRgb( float3( limit_J_max, high, hue ), p ) );
			if ( !outside ) {
				low = high;
				high = high + SEARCH_RANGE;
			}
		}
		while ( static_cast<double>( high - low ) > 1e-2 ) {
			const float sampleM = ( high + low ) / 2.0f;
			if ( AnyBelowZero( JMhToRgb( float3( limit_J_max, sampleM, hue ), p ) ) ) {
				high = sampleM;
			} else {
				low = sampleM;
			}
		}
		reachTable[i + HUE_FIRST] = high;
	}
	reachTable[HUE_LOWER_WRAP] = reachTable[HUE_LAST];
	reachTable[HUE_UPPER_WRAP] = reachTable[HUE_FIRST];
	reachTable[HUE_UPPER_WRAP + 1] = reachTable[HUE_FIRST + 1];
}

// The widest distance of a hue's entry from its degree: what the lookup has to search around its first guess.
std::array<int, 2> HueLinearitySearchRange( const hueTable_t & hueTable ) {
	std::array<int, 2> range = { 0, 1 };
	for ( uint i = HUE_FIRST; i != HUE_UPPER_WRAP; i++ ) {
		const int delta = static_cast<int>( i ) - static_cast<int>( HUE_FIRST + static_cast<uint>( hueTable[i] ) );
		range[0] = ( delta < range[0] ) ? delta : range[0];
		range[1] = ( delta + 1 > range[1] ) ? delta + 1 : range[1];
	}
	return range;
}

struct gammaTest_t {
	float J_intersect_source = 0.0f;
	float slope = 0.0f;
	float J_intersect_cusp = 0.0f;
};

// true when the hull of topGamma_inv lies outside the limiting gamut at all the test points above the cusp
bool EvaluateGammaFit( float3 cusp, float hue, const std::array<gammaTest_t, GAMMA_TESTS> & tests, float topGamma_inv, float peakLuminance, float limit_J_max, float lower_hull_gamma_inv, const jmhParms_t & limit ) {
	const float luminanceLimit = peakLuminance / REFERENCE_LUMINANCE;
	for ( const gammaTest_t & test : tests ) {
		const float approxLimit_M = Aces2FindGamutBoundaryIntersection( cusp.x, cusp.y, limit_J_max, topGamma_inv, lower_hull_gamma_inv, test.J_intersect_source, test.slope, test.J_intersect_cusp );
		const float approxLimit_J = test.J_intersect_source + test.slope * approxLimit_M;
		const float3 rgb = JMhToRgb( float3( approxLimit_J, approxLimit_M, hue ), limit );
		if ( !( rgb.x > luminanceLimit || rgb.y > luminanceLimit || rgb.z > luminanceLimit ) ) {
			return false;
		}
	}
	return true;
}

// Per hue, the smallest gamma whose curve from the cusp up to limit_J_max stays outside the real hull.
void MakeUpperHullGamma( cuspTable_t & cuspTable, const hueTable_t & hueTable, float peakLuminance, float limit_J_max, float mid_J, float focus_dist, float lower_hull_gamma_inv, const jmhParms_t & limit ) {
	static constexpr std::array<float, GAMMA_TESTS> TEST_POSITIONS = { 0.01f, 0.1f, 0.5f, 0.8f, 0.99f };
	for ( uint i = HUE_FIRST; i != HUE_UPPER_WRAP; i++ ) {
		const float hue = hueTable[i];
		const float3 cusp = cuspTable[i];
		const float analytical_threshold = lerp( cusp.x, limit_J_max, ACES2_FOCUS_GAIN_BLEND );
		const float focusJ = Aces2FocusJ( cusp.x, mid_J, limit_J_max );
		std::array<gammaTest_t, GAMMA_TESTS> tests;
		for ( uint n = 0; n != GAMMA_TESTS; n++ ) {
			const float testJ = lerp( cusp.x, limit_J_max, TEST_POSITIONS[n] );
			const float slope_gain = Aces2FocusGain( testJ, analytical_threshold, limit_J_max, focus_dist );
			tests[n].J_intersect_source = Aces2SolveJIntersect( testJ, cusp.y, focusJ, limit_J_max, slope_gain );
			tests[n].slope = Aces2CompressionVectorSlope( tests[n].J_intersect_source, focusJ, limit_J_max, slope_gain );
			tests[n].J_intersect_cusp = Aces2SolveJIntersect( cusp.x, cusp.y, focusJ, limit_J_max, slope_gain );
		}

		float low = GAMMA_MINIMUM;
		float high = low + GAMMA_SEARCH_STEP;
		bool outside = false;
		while ( !outside && high < GAMMA_MAXIMUM ) {
			if ( EvaluateGammaFit( cusp, hue, tests, 1.0f / high, peakLuminance, limit_J_max, lower_hull_gamma_inv, limit ) ) {
				outside = true;
			} else {
				low = high;
				high = high + GAMMA_SEARCH_STEP;
			}
		}
		while ( ( high - low ) > GAMMA_ACCURACY ) {
			const float testGamma = ( high + low ) / 2.0f;
			if ( EvaluateGammaFit( cusp, hue, tests, 1.0f / testGamma, peakLuminance, limit_J_max, lower_hull_gamma_inv, limit ) ) {
				high = testGamma;
			} else {
				low = testGamma;
			}
		}
		cuspTable[i].z = 1.0f / high;
	}
	cuspTable[HUE_LOWER_WRAP].z = cuspTable[HUE_LAST].z;
	cuspTable[HUE_UPPER_WRAP].z = cuspTable[HUE_FIRST].z;
	cuspTable[HUE_UPPER_WRAP + 1].z = cuspTable[HUE_FIRST + 1].z;
}

const primaries_t & GamutPrimaries( aces2Gamut_t gamut ) {
	switch ( gamut ) {
		case aces2Gamut_t::REC709:
		default:				   return PRIMARIES_REC709;
	}
}

void SetRow( aces2Tables_t & tables, uint row, float x, float y, float z, float w ) {
	float * values = tables.rows.data() + static_cast<size_t>( row ) * 4;
	values[0] = x;
	values[1] = y;
	values[2] = z;
	values[3] = w;
}

void SetMatrix( aces2Tables_t & tables, uint row, const float3x3 & m ) {
	SetRow( tables, row, m.r0.x, m.r0.y, m.r0.z, 0.0f );
	SetRow( tables, row + 1, m.r1.x, m.r1.y, m.r1.z, 0.0f );
	SetRow( tables, row + 2, m.r2.x, m.r2.y, m.r2.z, 0.0f );
}

aces2Tables_t BuildTables( const aces2Parms_t & parms ) {
	const float peakLuminance = min( max( parms.peakNits, 100.0f ), 10000.0f );
	const primaries_t & limitPrimaries = GamutPrimaries( parms.limitingGamut );

	const jmhParms_t input = InitJMhParms( PRIMARIES_AP0 );
	const jmhParms_t reach = InitJMhParms( PRIMARIES_AP1 );
	const jmhParms_t limit = InitJMhParms( limitPrimaries );
	const tonescaleParms_t tonescale = InitTonescaleParms( peakLuminance );

	const float limit_J_max = YToJ( peakLuminance, input );
	const float model_gamma_inv = 1.0f / ModelGamma();
	const float mid_J = YToJ( tonescale.c_t * REFERENCE_LUMINANCE, input );
	const float focus_dist = FOCUS_DISTANCE + FOCUS_DISTANCE * FOCUS_DISTANCE_SCALING * tonescale.log_peak;
	const float lower_hull_gamma_inv = 1.0f / ( 1.14f + 0.07f * tonescale.log_peak );

	const float compr = CHROMA_COMPRESS + ( CHROMA_COMPRESS * CHROMA_COMPRESS_FACT ) * tonescale.log_peak;
	const float sat = max( 0.2f, CHROMA_EXPAND - ( CHROMA_EXPAND * CHROMA_EXPAND_FACT ) * tonescale.log_peak );
	const float sat_thr = CHROMA_EXPAND_THR / peakLuminance;
	const float chroma_compress_scale = pow( 0.03379f * peakLuminance, 0.30596f ) - 0.45135f;

	hueTable_t reachTable = {};
	MakeReachMTable( reachTable, reach, limit_J_max );

	corners_t reachCorners;
	corners_t limitRgbCorners;
	corners_t limitJmhCorners;
	std::array<float, 2 * CUSP_CORNERS> sortedHues = {};
	FindReachCorners( reachCorners, reach, limit_J_max, tonescale.forward_limit );
	BuildLimitingCuspCorners( limitRgbCorners, limitJmhCorners, limit, peakLuminance );
	const uint uniqueHues = ExtractSortedCubeHues( sortedHues, reachCorners, limitJmhCorners );

	hueTable_t hueTable = {};
	cuspTable_t cuspTable;
	BuildHueTable( hueTable, sortedHues, uniqueHues );
	BuildCuspTable( cuspTable, hueTable, limitRgbCorners, limitJmhCorners, limit );
	const std::array<int, 2> searchRange = HueLinearitySearchRange( hueTable );
	MakeUpperHullGamma( cuspTable, hueTable, peakLuminance, limit_J_max, mid_J, focus_dist, lower_hull_gamma_inv, limit );

	// the input's JMh is of AP0; the clamp is in AP1, so AP1 → AP0 is folded into the matrix after it
	const mat3d_t ap1ToAp0 = Mul( Invert( RgbToXyz( PRIMARIES_AP0 ) ), RgbToXyz( PRIMARIES_AP1 ) );

	aces2Tables_t tables;
	tables.rows.assign( static_cast<size_t>( ACES2_ROW_COUNT ) * 4, 0.0f );
	SetMatrix( tables, ACES2_ROW_INPUT, ToFloat( RgbToRgbBradford( PRIMARIES_REC709, PRIMARIES_AP1 ) ) );
	SetMatrix( tables, ACES2_ROW_TO_CAM, ToFloat( Mul( ToDouble( input.toCam ), ap1ToAp0 ) ) );
	SetMatrix( tables, ACES2_ROW_TO_AAB, input.toAab );
	SetMatrix( tables, ACES2_ROW_FROM_AAB, limit.fromAab );
	SetMatrix( tables, ACES2_ROW_FROM_CAM, limit.fromCam );
	SetRow( tables, ACES2_ROW_LIMITS, tonescale.forward_limit, peakLuminance / REFERENCE_LUMINANCE, static_cast<float>( searchRange[0] ), static_cast<float>( searchRange[1] ) );
	SetRow( tables, ACES2_ROW_CAM, input.F_L_n, input.cz, input.inv_cz, input.A_w_J );
	SetRow( tables, ACES2_ROW_SHARED, input.inv_A_w_J, limit_J_max, model_gamma_inv, 0.0f );
	SetRow( tables, ACES2_ROW_TONESCALE, tonescale.s_2, tonescale.m_2, tonescale.g, tonescale.t_1 );
	SetRow( tables, ACES2_ROW_CHROMA, sat, sat_thr, compr, chroma_compress_scale );
	SetRow( tables, ACES2_ROW_GAMUT, focus_dist, lower_hull_gamma_inv, mid_J, 0.0f );
	for ( uint i = 0; i != ACES2_HUE_ENTRIES; i++ ) {
		SetRow( tables, ACES2_ROW_CUSP + i, cuspTable[i].x, cuspTable[i].y, cuspTable[i].z, hueTable[i] );
		SetRow( tables, ACES2_ROW_REACH + i, reachTable[i], 0.0f, 0.0f, 0.0f );
	}
	return tables;
}

} // namespace

} // namespace aces2

aces2Tables_t Aces2_BuildTables( const aces2Parms_t & parms ) {
	return aces2::BuildTables( parms );
}

void Aces2_OutputTransform( const aces2Tables_t & tables, const float rec709In[3], float rec709Out[3] ) {
	const aces2::float3 out = aces2::Aces2OutputTransform( aces2::float3( rec709In[0], rec709In[1], rec709In[2] ), tables );
	rec709Out[0] = out.x;
	rec709Out[1] = out.y;
	rec709Out[2] = out.z;
}
