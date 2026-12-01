// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	TAA (R13, R18), the first pass of the HDR resolve (internal/taa.hlsl), per pixel of the output's rectangle, which
	under TAAU is larger than the drawn one (the weights below are then in the output's pixels and the frame's share
	follows how near its samples fell):

	  SceneColor (this frame's jittered samples; the sRGB encoding decoded per tap where it still holds it)
	    └─ 3 x 3 about the pixel: Blackman-Harris at each sample's distance (its centre less the jitter), the
	       moments in YCoCg, the nearest depth ──┐
	  GBuffer motion at the nearest depth, where GB3 says something was drawn; else the camera
	  (reprojection: this frame's clip space without the jitter to the frame before's, depth 1 a direction) ─┤
	  History (the frame before's output): Catmull-Rom inside its rectangle, a plain Load where nothing
	  moved, scaled by the ratio of the preExposures, clipped to the moments' box ───────────────────────────┤
	  Stencil, the responsive mask (BeginTaaResponsive, the draws with GLS_TAA_RESPONSIVE), held as much as
	  they changed the pixel against the scene before them (BeginTaaResponsive's copy in the other HDR
	  surface): up to a box half as wide and postProcessSettings_t::taaResponsive of this frame ───────────┤
	                                         [blend, the weights by luma]─→ output: the next frame's history

	idD3D12TaaHistory holds the outputs, per eye a pair of RGBA16F surfaces of the scene's size: a frame reads the
	one the frame before of its TAA epoch wrote (rtView_t::taaEpoch, taaSequence - 1) and writes the other, which
	remembers the rectangle, the preExposure, the epoch and the sequence it holds. A screenshot (store false) writes a
	transient of the graph and leaves both. Drop buries everything: Resize, EndLevelLoad, Shutdown.

	A weighted frame (TAAU; natively with d3d12Taa::NATIVE_WEIGHT) also reads and writes each surface's weight
	(RG16F, made the first time a frame asks): the history's accumulated weight W, in frames whose samples cover the
	pixel whole, and the frames since its box last held a still thin feature (the lock). This frame's weight w, its
	coverage (1 natively), blends at w / (W' + w) with W' = min( W, (1 - a) / a ), a the current frame's weight: a
	pixel every frame covers whole blends at a once converged, a reset or a rare sample takes a larger share. Where the
	history moved W' loses as much as the clamp took it against the box's size; a still pixel keeps it.
*/

#include <array>
#include <optional>

#include "../RayTracingSettings.h"
#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"

class idD3D12TaaHistory {
public:
	struct texture_t {
		idComPtr<ID3D12Resource>	resource;
		d3d12ResourceState_t		state;
		d3d12Descriptor_t			srv;
		d3d12Descriptor_t			uav;
	};
	struct surface_t {
		idComPtr<ID3D12Resource>	resource;
		d3d12ResourceState_t		state;
		d3d12Descriptor_t			srv;
		d3d12Descriptor_t			uav;
		texture_t					weight;				// no resource until a weighted frame asks
		renderRect_t				rect = {};			// the output's rectangle it holds
		float						preExposure = 1.0f;
		uint32						epoch = 0;
		uint32						sequence = 0;
		bool						held = false;
		bool						weightHeld = false;	// weight holds the frame's too
	};
	struct use_t {
		surface_t *					previous = nullptr;	// the frame before's; nullptr: nothing to read
		surface_t *					next = nullptr;		// this frame's; nullptr: it could not be made (a lost device)
	};

									idD3D12TaaHistory( const idD3D12Device & device, idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool );
									~idD3D12TaaHistory() { Drop(); }
									idD3D12TaaHistory( const idD3D12TaaHistory & ) = delete;
	idD3D12TaaHistory &				operator=( const idD3D12TaaHistory & ) = delete;

	// The pair of view's eye, made when it is missing or of another size (then nothing to read); weighted makes its
	// weights when they are missing.
	[[nodiscard]] use_t				Use( const rtView_t & view, uint32 width, uint32 height, bool weighted );
	// The next of the eye's last Use holds view's frame now: rect of the output, drawn with preExposure; its weight
	// too when weighted.
	void							Written( const rtView_t & view, const renderRect_t & rect, float preExposure, bool weighted );
	void							Drop();
	// What the eye's last Written filled; nullptr when it holds nothing.
	[[nodiscard]] surface_t *		Latest( int eye );
	[[nodiscard]] uint64			Bytes() const { return bytes; }

private:
	struct pair_t {
		std::array<surface_t, 2>	surfaces;
		uint32						width = 0;
		uint32						height = 0;
		int							next = 0;
		int							latest = -1;
	};
	void							Bury( pair_t & pair );
	[[nodiscard]] bool				Create( pair_t & pair );
	[[nodiscard]] bool				CreateWeights( pair_t & pair );
	[[nodiscard]] bool				CreateTexture( texture_t & texture, DXGI_FORMAT format, uint32 width, uint32 height, const wchar_t * name );

	const idD3D12Device &			device;
	idD3D12Graveyard &				graveyard;
	idD3D12DescriptorPool &			srvPool;
	std::array<pair_t, 2>			eyes;
	uint64							bytes = 0;
};

namespace d3d12Taa {
constexpr uint32					HISTORY = 1u;		// TaaParms flags: the history may be read
constexpr uint32					ENCODED = 2u;		// gammaRect holds the sRGB encoding
constexpr uint32					GBUFFER = 4u;		// the G-buffer holds the frame: motion and what was drawn
constexpr uint32					VISUALIZE = 8u;		// visualizeUav gets r_taaVisualize's view
constexpr uint32					RESPONSIVE = 16u;	// the stencil's D3D12_TAA_RESPONSIVE_STENCIL bit is the mask
constexpr uint32					VISUALIZE_RESPONSIVE = 32u;	// the view shows the mask (r_taaVisualize 2)
constexpr uint32					RESPONSIVE_BASE = 64u;	// baseSrv: the scene before the marked draws
constexpr uint32					UPSCALE = 128u;		// outputRect is larger than inputRect (TAAU)
constexpr uint32					WEIGHT = 256u;		// blend by the history's accumulated weight
constexpr uint32					WEIGHT_HISTORY = 512u;	// weightSrv: the history's weight
constexpr uint32					WEIGHT_STORE = 1024u;	// weightUav: this frame's
// The native TAA blends by the accumulated weight as TAAU does: off, so its frames stay those of before (the tests turn
// it on through d3d12TaaInput_t::nativeWeight).
constexpr bool						NATIVE_WEIGHT = false;
// TAAU: frames a still thin feature's history holds after its box last held it, while this frame's samples miss it.
// 8 held the trails of sparks and the rims a dying muzzle flash had lit; 2 broke a 45 degree rod into dots.
constexpr float						LOCK_FRAMES = 3.0f;
constexpr DXGI_FORMAT				WEIGHT_FORMAT = DXGI_FORMAT_R16G16_FLOAT;
// Rows: GL's clip space of this frame, without the jitter, to the frame before's; the identity to the bit when the
// camera did not move, so a still pixel reads its history with a Load.
[[nodiscard]] std::array<float, 16>	Reprojection( const rtView_t & view );
}

// What a resolve's TAA reads besides the scene: the view's jitter, camera and history, the scene's rectangle
// that still holds the sRGB encoding of the gamma composite (the decode pass is spared), whether the stencil
// holds the scene's responsive mask, whether the other HDR surface holds the scene before its marked draws, and
// TAAU's output rectangle, larger than the viewport (nullopt: the viewport's).
struct d3d12TaaInput_t {
	idD3D12TaaHistory &				history;
	const rtView_t &				view;
	std::optional<renderRect_t>		encoded;
	bool							responsive = false;
	bool							responsiveBase = false;
	std::optional<renderRect_t>		output;
	bool							nativeWeight = d3d12Taa::NATIVE_WEIGHT;	// a native frame blends by the weight too
};

// b0 of internal/taa.hlsl.
struct d3d12TaaParms_t {
	float							reprojection[16];	// rows
	float							inputRect[4];		// x, y, width, height of this frame's samples in the scene
	float							outputRect[4];		// of the output in its texture
	float							historyRect[4];		// of the history's output in its texture
	int32							gammaRect[4];		// left, top, right, bottom (exclusive): the taps there are sRGB
	float							jitter[2];			// rtView_t's, pixels +y up
	float							filterScale;		// 1 / taaFilterSize
	float							currentWeight;
	float							historyScale;		// preExposure / the history's
	float							lumaScale;			// exposure / preExposure: the luma the tonemap sees
	uint32							flags;				// d3d12Taa
	uint32							sceneSrv;
	uint32							depthSrv;
	uint32							motionSrv;			// GB2
	uint32							albedoSrv;			// GB3
	uint32							historySrv;
	uint32							outputUav;
	uint32							visualizeUav;
	uint32							stencilSrv;			// the depth's stencil plane
	float							responsiveWeight;	// of this frame inside the mask
	uint32							baseSrv;			// with RESPONSIVE_BASE
	uint32							weightSrv;			// with WEIGHT_HISTORY
	uint32							weightUav;			// with WEIGHT_STORE
	float							lockFrames;			// LOCK_FRAMES
};
static_assert( sizeof( d3d12TaaParms_t ) == 208 );
