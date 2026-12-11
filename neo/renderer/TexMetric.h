// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

// Plan D's metric: which levels of a texture a frame may read, from the texture coordinates a pixel spans.

// The texture coordinates per world unit a read of a triangle takes: the smaller singular value of the coordinates'
// Jacobian, but no less than the larger over the anisotropy's most (16) nor more than the root of their product,
// RtSample's cone. Negative: the triangle has no area, nothing reads it.
inline float R_TriangleTexDensity( const idVec3 & a, const idVec3 & b, const idVec3 & c, const idVec2 & ta, const idVec2 & tb,
	const idVec2 & tc ) {
	const idVec3 e1 = b - a;
	const idVec3 e2 = c - a;
	const float twiceArea = e1.Cross( e2 ).Length();
	const float length1 = e1.Length();
	if ( twiceArea < 1e-6f || length1 < 1e-6f ) {
		return -1.0f;
	}
	// the plane's frame: x along e1, y across it; there e1 = ( length1, 0 ), e2 = ( ex, ey )
	const float ex = ( e2 * e1 ) / length1;
	const float ey = twiceArea / length1;
	const idVec2 d1 = tb - ta;
	const idVec2 d2 = tc - ta;
	// J = [ d1 d2 ] * inverse( [ ( length1, 0 ) ( ex, ey ) ] )
	const float j00 = d1.x / length1;
	const float j10 = d1.y / length1;
	const float j01 = ( d2.x - j00 * ex ) / ey;
	const float j11 = ( d2.y - j10 * ex ) / ey;
	const float sum = j00 * j00 + j01 * j01 + j10 * j10 + j11 * j11;
	const float det = idMath::Fabs( j00 * j11 - j01 * j10 );
	const float larger = idMath::Sqrt( 0.5f * ( sum + idMath::Sqrt( Max( 0.0f, sum * sum - 4.0f * det * det ) ) ) );
	const float smaller = ( larger > 0.0f ) ? det / larger : 0.0f;
	return Min( Max( smaller, larger / 16.0f ), idMath::Sqrt( det ) );
}

// The finest level a read reaches where a pixel spans span texture coordinates (0: unknown, level 0), with the
// samplers' and the view's LOD biases when negative; a level finer still for the rounding of derivatives.
inline int R_SpanLevel( float span, int width, int height, int numLevels, float lodBias ) {
	if ( !( span > 0.0f ) ) {
		return 0;
	}
	const float lod = log2f( span * static_cast<float>( Max( 1, Min( width, height ) ) ) ) + Min( 0.0f, lodBias );
	if ( !( lod >= 1.0f ) ) {
		return 0;
	}
	return Min( static_cast<int>( lod ) - 1, Max( 0, numLevels - 1 ) );
}
