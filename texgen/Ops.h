// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include "Image.h"

/*
	The maps a material needs that follow from other maps by arithmetic, no model: the same bytes
	on every machine. A normal map is 0.5 + 0.5 n with +x right and +y up (the engine's, as OpenGL
	has it; rows from the top, so +y is toward row 0). A height is 0 the deepest, 1 the highest.
*/
namespace texgen {

// every pixel a unit vector with z >= 0; a zero vector becomes straight up
void Renormalize( Image & normal );

// z from x and y, for a map that stores two channels: sqrt( 1 - x^2 - y^2 )
void RestoreZ( Image & normal );

// the height whose slopes the normals are, by Frankot and Chellappa's projection onto the
// integrable surfaces, scaled to 0..1. A picture that does not repeat is mirrored first.
[[nodiscard]] Image HeightFromNormal( const Image & normal, Edge edge );

// the slopes of the height as a normal map; strength is the height of 1 in pixels
[[nodiscard]] Image NormalFromHeight( const Image & height, float strength, Edge edge );

// how much of the sky a point of the height field sees, 1 all of it: horizon angles over
// `directions` directions, `radius` pixels far; strength as in NormalFromHeight
[[nodiscard]] Image OcclusionFromHeight( const Image & height, float strength, int radius, int directions, Edge edge );

// the detail of a second normal map laid over a base one (reoriented normal mapping);
// amount scales the detail's slope
[[nodiscard]] Image CombineNormals( const Image & base, const Image & detail, float amount );

// what the G-buffer makes of a specular map: 1 - sqrt( luminance of the linear colour ) * gloss
[[nodiscard]] Image RoughnessFromSpecular( const Image & specular, float gloss );

// 1 where the specular colour is far above a dielectric's 0.04 and the diffuse is dark beside it
[[nodiscard]] Image MetalnessFromSpecular( const Image & diffuse, const Image & specular );

// sRGB bytes scaled to 0..1 <-> linear
[[nodiscard]] float SrgbToLinear( float c );
[[nodiscard]] float LinearToSrgb( float c );

} // namespace texgen
