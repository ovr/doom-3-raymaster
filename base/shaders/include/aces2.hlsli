// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The ACES 2.0 output transform: scene-linear Rec.709 (D65, 0.18 mid grey) to display-linear RGB of the
	limiting primaries, 1.0 = 100 nits, 0 .. peak / 100. The display encoding is the caller's.

	  StructuredBuffer<float4> tables = ResourceDescriptorHeap[index];
	  const float3 display = Aces2OutputTransform( scene, tables );

	tables is aces2Tables_t::rows of neo/renderer/Aces2.h, which has the stages and the rows; Aces2_BuildTables
	fills it for a peak luminance. Between the two "mirror" marks this file is the text of
	neo/renderer/Aces2.cpp, whose Aces2_OutputTransform is the reference on the CPU: change both together.

	A port of OpenColorIO 2.6's ACES2 (BSD-3-Clause, Copyright Contributors to the OpenColorIO Project).
*/

// ACES2_ROWS_IN_CBUFFER: the includer has the rows as float4 aces2Rows[ACES2_ROW_COUNT] in a cbuffer, and
// passes any number for tables.
#if defined( ACES2_ROWS_IN_CBUFFER )
typedef uint Aces2Tables;
#else
typedef StructuredBuffer<float4> Aces2Tables;
#endif

static const uint ACES2_HUE_ENTRIES = 363u;
static const uint ACES2_ROW_INPUT = 0u;
static const uint ACES2_ROW_TO_CAM = 3u;
static const uint ACES2_ROW_TO_AAB = 6u;
static const uint ACES2_ROW_FROM_AAB = 9u;
static const uint ACES2_ROW_FROM_CAM = 12u;
static const uint ACES2_ROW_LIMITS = 15u;
static const uint ACES2_ROW_CAM = 16u;
static const uint ACES2_ROW_SHARED = 17u;
static const uint ACES2_ROW_TONESCALE = 18u;
static const uint ACES2_ROW_CHROMA = 19u;
static const uint ACES2_ROW_GAMUT = 20u;
static const uint ACES2_ROW_CUSP = 21u;
static const uint ACES2_ROW_REACH = ACES2_ROW_CUSP + ACES2_HUE_ENTRIES;
static const uint ACES2_ROW_COUNT = ACES2_ROW_REACH + ACES2_HUE_ENTRIES;

#if defined( ACES2_ROWS_IN_CBUFFER )
float4 Aces2Row( Aces2Tables tables, uint row ) {
	return aces2Rows[row];
}
#else
float4 Aces2Row( Aces2Tables tables, uint row ) {
	return tables[row];
}
#endif

float3x3 Aces2Matrix( Aces2Tables tables, uint row ) {
	return float3x3( Aces2Row( tables, row ).xyz, Aces2Row( tables, row + 1u ).xyz, Aces2Row( tables, row + 2u ).xyz );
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
