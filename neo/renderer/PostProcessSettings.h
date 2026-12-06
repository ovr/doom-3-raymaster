// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include <array>

/*
	The post-process settings of a view. The front end fills them from the
	r_hdr* cvars into viewDef_t (R_DefaultPostProcessSettings); the back end hands those of the main view to
	idRenderBackend::BeginHdrScene and ResolveHdrScene, so a backend reads no cvar. Volumes in a map may
	override them per view later.

	  exposure        auto: the eye adaptation (d3d12_Hdr.h) from a histogram of EV100, its mean between
	                  lowPercent and highPercent clamped to minEV100 .. maxEV100, exposure 2^( compensation + bias
	                  - EV100 ) / 1.2; manual: 2^exposureCompensation
	  white balance   temperature and tint, a Bradford adaptation to the white of 6500 K; 6500 K and 0 are neutral
	  grading         saturation .. offset per range: shadows below shadowsMax, highlights above highlightsMin
	  tonemapper      CLAMP (debug: at 0 EV close to the LDR frame), AGX (agxLook 0 base, 1 punchy),
	                  FILMIC (a film curve in ACEScg: slope 0.88, toe 0.55, shoulder 0.26, white clip 0.04);
	                  each scaled so that the demos keep the LDR frames' mean brightness
	  bloom           bloomQuality + 1 levels from half the viewport down, each a Gaussian reaching its size times
	                  bloomSizeScale percent of the viewport's width, summed by the tints scaled to a luma of 1:
	                  the frame is lerped toward that by bloomIntensity, so a flat field stays as it is
	  local exposure  a base luminance per pixel, lerped by localBlurredBlend from a bilateral grid (64 x 64
	                  pixel cells, 32 bins of log luminance) toward a Gaussian of localBlurredKernel percent of the
	                  viewport's width; the base is scaled around mid grey by localHighlightContrast above it and
	                  localShadowContrast below, the pixel's detail around the base by localDetailStrength; all 1
	                  is the identity and costs nothing
	  anti-aliasing   TAA (the main view of an HDR scene only): its samples move by R_TaaJitter every frame, and the
	                  resolve's first pass blends them into the history of the frames before, this frame's weight at
	                  least taaCurrentFrameWeight; Blackman-Harris over taaFilterSize pixels for this frame's samples;
	                  up to taaResponsive where the stencil's responsive mask is set (translucents that move or
	                  animate), as much as they changed the pixel; 0 = no mask. A view drawn smaller than its output
	                  (the resolution scale) is brought to the output's size by the same pass (TAAU, R13). Then a
	                  contrast-adaptive sharpen of taaSharpness (0 none, 1 its strongest lobe) held inside each
	                  pixel's cross of neighbours; the history stays unsharpened
	  FSR             AMD FSR 3.1 or 4 in TAA's place (r_fsr, where the backend has it): the view is drawn at
	                  R_FsrRenderSize of its output by fsrQuality, its samples move by R_FsrJitter, and FSR brings
	                  it to the output; fsrReactive where the responsive mask is set, then the sharpen of
	                  fsrSharpness. Native AA draws at the output's size
*/

enum class hdrTonemapper_t : uint8 {
	CLAMP,
	AGX,
	FILMIC,
	ACES2, // the ACES 2.0 output transform, Aces2.h
	COUNT
};

// The display a resolve's curve ends on. SDR: sRGB with white at 1. HDR (R28 of RenderBackend.h): the curve reaches
// peakNits, the scene's white is sceneWhiteNits, and 1.0 of the output is uiWhiteNits.
struct hdrOutputDevice_t {
	bool hdr = false;
	float peakNits = 0.0f;
	float sceneWhiteNits = 0.0f;
	float uiWhiteNits = 200.0f;
	bool operator==( const hdrOutputDevice_t & ) const = default;
};

// r_antiAliasing's NONE and TAA; FSR is r_fsr's.
enum class antiAliasing_t : uint8 {
	NONE,
	TAA,
	FSR,
	COUNT
};

// r_fsr - 1: FSR's presets, the output's size per axis over the drawn one 1, 1.5, 1.7, 2, 3.
enum class fsrQuality_t : uint8 {
	NATIVE_AA,
	QUALITY,
	BALANCED,
	PERFORMANCE,
	ULTRA_PERFORMANCE,
	COUNT
};

// r_fsrVersion: AUTO the newest the device has, FSR4 the ML upscaler, FSR3 the analytic one (3.1).
enum class fsrVersion_t : uint8 {
	AUTO,
	FSR4,
	FSR3,
	COUNT
};

// x, y, z per channel and w over all three.
struct colorGrade_t {
	idVec4 saturation = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
	idVec4 contrast = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
	idVec4 gamma = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
	idVec4 gain = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
	idVec4 offset = idVec4( 0.0f, 0.0f, 0.0f, 0.0f );
};

struct postProcessSettings_t {
	bool hdr = false;				   // r_hdr: the main view draws into the HDR scene, where the backend has one
	float exposureCompensation = 0.0f; // EV
	bool autoExposure = true;
	float autoExposureBias = -2.5f; // EV of the auto exposure only: where the frame's mean lands
	float minEV100 = -3.25f;		// the range of the target: dark scenes brighten by 0.5 EV at most
	float maxEV100 = -1.25f;
	float lowPercent = 0.1f; // the part of the histogram's weight averaged, 0..1
	float highPercent = 0.9f;
	float speedUp = 3.0f; // toward a brighter frame, per second: 1 - 2^( -seconds * speed )
	float speedDown = 1.0f;
	float meteringMask = 0.5f;	  // 0 every pixel alike .. 1 the corners weigh exp( -2 )
	float histogramMinEV = -8.0f; // EV100 of the first bin's start and the last bin's end
	float histogramMaxEV = 8.0f;
	uint8 visualize = 0; // 1 the histogram and EVs, 2 false colour, 3 the bloom, 4 the local exposure, 5 nits
	float whiteTemp = 6500.0f;
	float whiteTint = 0.0f;
	colorGrade_t global;
	colorGrade_t shadows;
	colorGrade_t midtones;
	colorGrade_t highlights;
	float shadowsMax = 0.09f;
	float highlightsMin = 0.5f;
	hdrTonemapper_t tonemapper = hdrTonemapper_t::AGX;
	hdrOutputDevice_t output; // the display the curve ends on
	uint8 agxLook = 0;
	bool dither = true;		// ±0.5 of the output's last bit before it is quantized
	uint8 bloomQuality = 5; // 0 none, 1..5: 2..6 levels
	float bloomIntensity = 0.1f;
	float bloomSizeScale = 4.0f;
	std::array<float, 6> bloomSizes = { 0.3f, 1.0f, 2.0f, 10.0f, 30.0f, 64.0f };
	std::array<idVec3, 6> bloomTints = { idVec3( 0.3465f, 0.3465f, 0.3465f ), idVec3( 0.138f, 0.138f, 0.138f ), idVec3( 0.1176f, 0.1176f, 0.1176f ),
		idVec3( 0.066f, 0.066f, 0.066f ), idVec3( 0.066f, 0.066f, 0.066f ), idVec3( 0.061f, 0.061f, 0.061f ) };
	bool localExposure = true;
	float localHighlightContrast = 0.8f; // 1 neutral, below 1 compresses the highlights' range
	float localShadowContrast = 1.0f;
	float localDetailStrength = 1.0f;
	float localBlurredBlend = 0.6f;	  // 0 the grid alone, 1 the Gaussian alone
	float localBlurredKernel = 50.0f; // percent of the viewport's width, 6 sigma
	antiAliasing_t antiAliasing = antiAliasing_t::NONE;
	uint8 taaSamples = 8; // the jitter's cycle, Halton(2,3)
	float taaCurrentFrameWeight = 0.04f;
	float taaFilterSize = 1.0f; // pixels: 1 the Blackman-Harris of a pixel's width
	float taaResponsive = 0.3f; // this frame's weight inside the responsive mask
	float taaSharpness = 0.5f;	// the sharpen after TAA: 0 none, 1 its strongest lobe
	uint8 taaVisualize = 0;		// 1 where the history is rejected (red) or clipped (blue), 2 the mask (green)
	fsrQuality_t fsrQuality = fsrQuality_t::NATIVE_AA;
	fsrVersion_t fsrVersion = fsrVersion_t::AUTO; // FSR4 only where the backend has it
	float fsrSharpness = 0.5f;					  // the sharpen after FSR, as taaSharpness
	float fsrReactive = 0.9f;					  // FSR's reactive mask where the responsive mask is set

	[[nodiscard]] bool Taa() const { return hdr && antiAliasing == antiAliasing_t::TAA; }
	[[nodiscard]] bool Fsr() const { return hdr && antiAliasing == antiAliasing_t::FSR; }
	// the samples jitter and the resolve's first pass blends the frames: TAA or FSR
	[[nodiscard]] bool TemporalAa() const { return Taa() || Fsr(); }
};

// How the eye adaptation moves at a resolve: by seconds of the main view's time, or at once to the target.
struct hdrExposureStep_t {
	float seconds = 0.0f;
	bool reset = true;
};

// What the eye adaptation of a resolve the CPU has read back measured and chose.
struct hdrExposure_t {
	float exposure = 1.0f; // radiance times exposure is what the tonemapper sees
	float measuredEV100 = 0.0f;
	float adaptedEV100 = 0.0f;
	float targetEV100 = 0.0f;
	float preExposure = 1.0f; // what that frame's scene was drawn with
};

// The linear scene value a pre-exposed float scene holds per unit of radiance: SceneColor = radiance * PreExposure.
[[nodiscard]] inline float R_ManualExposure( const postProcessSettings_t & settings ) {
	return idMath::Pow( 2.0f, settings.exposureCompensation );
}

// linear → sRGB, the exact curve, also above 1 (include/srgb.hlsli).
[[nodiscard]] inline float R_LinearToSRGB( float c ) {
	return ( c <= 0.0031308f ) ? Max( c, 0.0f ) * 12.92f : 1.055f * idMath::Pow( c, 1.0f / 2.4f ) - 0.055f;
}

// sRGB → linear, the exact curve; above 1 the same formula goes on, so an overbright colour keeps its ratio.
[[nodiscard]] inline float R_SRGBToLinear( float c ) {
	return ( c <= 0.04045f ) ? c * ( 1.0f / 12.92f ) : idMath::Pow( ( c + 0.055f ) * ( 1.0f / 1.055f ), 2.4f );
}

inline constexpr float R_PQ_MAX_NITS = 10000.0f;

// nits, 0 .. 10000 → ST 2084 (PQ), 0 .. 1 (include/hdr10.hlsli).
[[nodiscard]] inline float R_NitsToPQ( float nits ) {
	const float y = idMath::Pow( idMath::ClampFloat( 0.0f, 1.0f, nits / R_PQ_MAX_NITS ), 0.1593017578125f );
	return idMath::Pow( ( 0.8359375f + 18.8515625f * y ) / ( 1.0f + 18.6875f * y ), 78.84375f );
}

// Linear Rec.709 → linear Rec.2020 (BT.2087), row by row.
inline constexpr float R_REC709_TO_REC2020[3][3] = { { 0.627404f, 0.329283f, 0.043313f }, { 0.069097f, 0.919540f, 0.011362f },
	{ 0.016391f, 0.088013f, 0.895595f } };

// Halton's radical inverse of index in base, in [0, 1).
[[nodiscard]] inline float R_Halton( uint32 index, uint32 base ) {
	float result = 0.0f;
	float fraction = 1.0f;
	for ( ; index > 0; index /= base ) {
		fraction /= static_cast<float>( base );
		result += fraction * static_cast<float>( index % base );
	}
	return result;
}

// TAA's jitter of the frame at sequence: pixels of GL's window, +y up, each in (-0.5, 0.5). The clip matrices move
// every point by it, so a pixel's sample lies at its centre minus the jitter. Index 0 of Halton would be a corner.
[[nodiscard]] inline std::array<float, 2> R_TaaJitter( uint32 sequence, uint32 samples ) {
	const uint32 index = sequence % Max( samples, 1u ) + 1;
	return { R_Halton( index, 2 ) - 0.5f, R_Halton( index, 3 ) - 0.5f };
}

// The jitter in GL's clip space of a viewport of width x height: what a clip matrix's rows 0 and 1 add of row 3.
[[nodiscard]] inline std::array<float, 2> R_TaaJitterClip( const std::array<float, 2> & pixels, int width, int height ) {
	return { 2.0f * pixels[0] / static_cast<float>( Max( width, 1 ) ), 2.0f * pixels[1] / static_cast<float>( Max( height, 1 ) ) };
}

// TAAU's jitter cycle for a view drawn at input and shown at output size: samples times the ratio of the areas (rounded
// up, at most 64), so an output pixel sees as many samples fall near it as without the upscale.
[[nodiscard]] inline uint32 R_TaaUpscaleSamples( uint32 samples, int inputWidth, int inputHeight, int outputWidth, int outputHeight ) {
	const uint64 input = static_cast<uint64>( Max( inputWidth, 1 ) ) * static_cast<uint64>( Max( inputHeight, 1 ) );
	const uint64 output = static_cast<uint64>( Max( outputWidth, 1 ) ) * static_cast<uint64>( Max( outputHeight, 1 ) );
	return static_cast<uint32>( Min<uint64>( ( Max( samples, 1u ) * output + input - 1 ) / input, 64 ) );
}

// TAAU's texture LOD bias: log2 of the scale (the axes' geometric mean), so textures keep the output size's detail.
// In quarter mips from 0 down to -2: every value is a set of sampler slots.
[[nodiscard]] inline float R_TaaLodBias( int inputWidth, int inputHeight, int outputWidth, int outputHeight ) {
	const double input = static_cast<double>( Max( inputWidth, 1 ) ) * static_cast<double>( Max( inputHeight, 1 ) );
	const double output = static_cast<double>( Max( outputWidth, 1 ) ) * static_cast<double>( Max( outputHeight, 1 ) );
	// math.h's double functions: <cmath> here would give every renderer file float overloads of the C maths, and their
	// other rounding changes frames
	const double quarters = ::round( 2.0 * ::log2( input / output ) );
	return static_cast<float>( Min( Max( quarters, -8.0 ), 0.0 ) ) * 0.25f;
}

// FSR's output size per axis over the drawn one (FFX's ratio of the quality mode).
[[nodiscard]] inline float R_FsrRatio( fsrQuality_t quality ) {
	static constexpr std::array<float, static_cast<size_t>( fsrQuality_t::COUNT )> RATIOS = { 1.0f, 1.5f, 1.7f, 2.0f, 3.0f };
	const size_t index = static_cast<size_t>( quality );
	return ( index < RATIOS.size() ) ? RATIOS[index] : 1.0f;
}

// The size FSR draws a view of the output's size at: the output over the ratio, truncated as FFX's query does.
[[nodiscard]] inline std::array<int, 2> R_FsrRenderSize( fsrQuality_t quality, int outputWidth, int outputHeight ) {
	const float ratio = R_FsrRatio( quality );
	return { Max( static_cast<int>( static_cast<float>( outputWidth ) / ratio ), 1 ), Max( static_cast<int>( static_cast<float>( outputHeight ) / ratio ), 1 ) };
}

// FSR's jitter cycle for a view drawn inputWidth and shown outputWidth wide: 8 times the ratio squared, as FFX's.
[[nodiscard]] inline uint32 R_FsrJitterPhases( int inputWidth, int outputWidth ) {
	const float ratio = static_cast<float>( Max( outputWidth, 1 ) ) / static_cast<float>( Max( inputWidth, 1 ) );
	return Max( static_cast<uint32>( 8.0f * ( ratio * ratio ) ), 1u );
}

// FSR's jitter of the frame at sequence as R_TaaJitter's (+y up): FFX's own Halton sequence, whose y points down.
[[nodiscard]] inline std::array<float, 2> R_FsrJitter( uint32 sequence, uint32 phases ) {
	const uint32 index = sequence % Max( phases, 1u ) + 1;
	return { R_Halton( index, 2 ) - 0.5f, 0.5f - R_Halton( index, 3 ) };
}

// Mips more than the scale's that FSR's textures are biased by: AMD advises 1 (Native AA -1, Quality -1.58).
constexpr float FSR_EXTRA_LOD_BIAS = 1.0f;

// FSR's texture LOD bias: log2 of the scale per axis less FSR_EXTRA_LOD_BIAS, in quarter mips from 0 down to -3.
[[nodiscard]] inline float R_FsrLodBias( int inputWidth, int outputWidth ) {
	const double ratio = static_cast<double>( Max( inputWidth, 1 ) ) / static_cast<double>( Max( outputWidth, 1 ) );
	const double quarters = ::round( 4.0 * ( ::log2( ratio ) - FSR_EXTRA_LOD_BIAS ) );
	return static_cast<float>( Min( Max( quarters, -12.0 ), 0.0 ) ) * 0.25f;
}
