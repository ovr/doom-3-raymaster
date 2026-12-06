// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include <cstdint>
#include <vector>

/*
	The ACES 2.0 output transform: scene-linear Rec.709 (D65, 0.18 mid grey) to display-linear RGB of the
	limiting primaries, absolute, 1.0 = 100 nits (0 .. peakNits / 100). The display encoding is the caller's.

	  input        Rec.709 → AP1 (Bradford, D65 → the ACES white), clamped to 0 .. the tonescale's forward limit
	  JMh          AP1 → the adapted cone responses of the colour appearance model → Aab → J (lightness),
	               M (colourfulness), h (hue, degrees)
	  tonescale    on J, through luminance: the curve of the peak luminance
	  chroma       M follows the tonescale and is compressed toward the reach gamut (AP1) of the hue
	  gamut        M is compressed along a line to a focus point on the J axis, to the limiting gamut's hull:
	               below the cusp of the hue a power curve, above it the fitted one
	  output       JMh → Aab → RGB of the limiting primaries, clamped to 0 .. peak

	Aces2_BuildTables solves everything that depends on the peak and the gamut; the transform itself
	(Aces2_OutputTransform, and include/aces2.hlsli line by line) reads only aces2Tables_t::rows, float4 rows:

	  ACES2_ROW_INPUT      3 rows  Rec.709 → AP1, xyz
	  ACES2_ROW_TO_CAM     3 rows  AP1 → adapted cone responses
	  ACES2_ROW_TO_AAB     3 rows  compressed cone responses → Aab
	  ACES2_ROW_FROM_AAB   3 rows  Aab → compressed cone responses, limiting gamut
	  ACES2_ROW_FROM_CAM   3 rows  adapted cone responses → RGB of the limiting gamut
	  ACES2_ROW_LIMITS     x the input's upper bound, y peak / 100, z and w the hue search range (whole numbers)
	  ACES2_ROW_CAM        x F_L_n, y cz, z 1 / cz, w A_w_J
	  ACES2_ROW_SHARED     x 1 / A_w_J, y limit_J_max (J of the peak), z 1 / the model's gamma
	  ACES2_ROW_TONESCALE  x s_2, y m_2, z g, w t_1
	  ACES2_ROW_CHROMA     x sat, y sat_thr, z compr, w chroma_compress_scale
	  ACES2_ROW_GAMUT      x focus_dist, y 1 / the lower hull's gamma, z mid_J
	  ACES2_ROW_CUSP       ACES2_HUE_ENTRIES rows, sorted by hue: x the cusp's J, y its M, z 1 / the upper hull's
	                       gamma, w the hue; entry 0 wraps below 0, entries 361 and 362 above 360
	  ACES2_ROW_REACH      ACES2_HUE_ENTRIES rows: x the reach gamut's M at limit_J_max, entry 1 + n at n degrees

	A port of OpenColorIO 2.6's ACES2 (BSD-3-Clause, Copyright Contributors to the OpenColorIO Project), itself a
	port of the Academy's CTL: its float maths in its order, so the two differ by rounding alone. The hue lookup
	keeps its quirk too: a hue just below an entry that lies above its degree is extrapolated from the next pair.
*/

// The primaries the gamut compression holds the output in, and the output's.
enum class aces2Gamut_t : std::uint8_t {
	REC709,
	COUNT
};

struct aces2Parms_t {
	float peakNits = 100.0f; // 100 SDR; clamped to 100 .. 10000
	aces2Gamut_t limitingGamut = aces2Gamut_t::REC709;
};

inline constexpr unsigned int ACES2_HUE_ENTRIES = 363;
inline constexpr unsigned int ACES2_ROW_INPUT = 0;
inline constexpr unsigned int ACES2_ROW_TO_CAM = 3;
inline constexpr unsigned int ACES2_ROW_TO_AAB = 6;
inline constexpr unsigned int ACES2_ROW_FROM_AAB = 9;
inline constexpr unsigned int ACES2_ROW_FROM_CAM = 12;
inline constexpr unsigned int ACES2_ROW_LIMITS = 15;
inline constexpr unsigned int ACES2_ROW_CAM = 16;
inline constexpr unsigned int ACES2_ROW_SHARED = 17;
inline constexpr unsigned int ACES2_ROW_TONESCALE = 18;
inline constexpr unsigned int ACES2_ROW_CHROMA = 19;
inline constexpr unsigned int ACES2_ROW_GAMUT = 20;
inline constexpr unsigned int ACES2_ROW_CUSP = 21;
inline constexpr unsigned int ACES2_ROW_REACH = ACES2_ROW_CUSP + ACES2_HUE_ENTRIES;
inline constexpr unsigned int ACES2_ROW_COUNT = ACES2_ROW_REACH + ACES2_HUE_ENTRIES;

struct aces2Tables_t {
	std::vector<float> rows; // ACES2_ROW_COUNT rows of 4 floats: one buffer of float4
};

// A few milliseconds: call it when the peak or the gamut changes, not per frame.
[[nodiscard]] aces2Tables_t Aces2_BuildTables( const aces2Parms_t & parms );

// The transform on the CPU, from the tables alone: what include/aces2.hlsli is held to.
void Aces2_OutputTransform( const aces2Tables_t & tables, const float rec709In[3], float rec709Out[3] );
