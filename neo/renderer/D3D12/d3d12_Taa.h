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

	idD3D12TaaHistory holds the outputs, per eye the latest, an RGBA16F transient of the scene's size the render graph
	keeps (RG5): a frame reads it when the frame before of its TAA epoch wrote it (rtView_t::taaEpoch, taaSequence - 1),
	and it goes back to the pool after that read; the frame's own output is kept in its place with the rectangle, the
	preExposure, the epoch and the sequence. A second resolve of the same frame in the same graph gets the same two. A
	screenshot (store false) writes a transient that is not kept and keeps what it read. Drop gives everything back:
	Resize, EndLevelLoad, Shutdown.

	A weighted frame (TAAU; natively with d3d12Taa::NATIVE_WEIGHT) also reads and writes the output's weight
	(RG16F, kept beside it): the history's accumulated weight W, in frames whose samples cover the
	pixel whole, and the frames since its box last held a still thin feature (the lock). This frame's weight w, its
	coverage (1 natively), blends at w / (W' + w) with W' = min( W, (1 - a) / a ), a the current frame's weight: a
	pixel every frame covers whole blends at a once converged, a reset or a rare sample takes a larger share. Where the
	history moved W' loses as much as the clamp took it against the box's size; a still pixel keeps it.
*/

#include <array>
#include <optional>

#include "../RayTracingSettings.h"
#include "d3d12_RenderGraph.h"

class idD3D12TaaHistory {
public:
	// An eye's latest output, kept by the render graph.
	struct latest_t {
		d3d12KeptResource_t color;
		d3d12KeptResource_t weight; // with a weighted frame
		renderRect_t rect = {};		// the output's rectangle it holds
		float preExposure = 1.0f;
		uint32 width = 0;
		uint32 height = 0;
		uint32 epoch = 0;
		uint32 sequence = 0;
		bool held = false;
		bool weightHeld = false; // weight holds the frame's too
	};
	// Nodes of the graph Use was given.
	struct use_t {
		d3d12GraphResource_t previous;		 // the frame before's output; invalid: nothing to read
		d3d12GraphResource_t previousWeight; // its weight, to a weighted frame that holds it
		renderRect_t previousRect = {};
		float previousPreExposure = 1.0f;
		d3d12GraphResource_t next;		 // this frame's output, kept with view.store
		d3d12GraphResource_t nextWeight; // its weight: weighted, view.store
	};

	idD3D12TaaHistory() = default;
	~idD3D12TaaHistory() { Drop(); }
	idD3D12TaaHistory( const idD3D12TaaHistory & ) = delete;
	idD3D12TaaHistory & operator=( const idD3D12TaaHistory & ) = delete;

	// What view's eye reads and writes, in graph: the frame before's output when it is of this size (else nothing).
	[[nodiscard]] use_t Use( idD3D12RenderGraph & graph, const rtView_t & view, uint32 width, uint32 height, bool weighted );
	// The next of the eye's last Use holds view's frame now: rect of the output, drawn with preExposure; its weight
	// too when weighted.
	void Written( const rtView_t & view, const renderRect_t & rect, float preExposure, bool weighted );
	void Drop();
	// What the eye's last Written filled, once its graph executed; nullptr when it holds nothing.
	[[nodiscard]] latest_t * Latest( int eye );
	[[nodiscard]] uint64 Bytes() const; // in the render graph's pool, between its frames

private:
	struct eye_t {
		latest_t latest;
		// the last Use, to a second of the same frame in the same graph
		const idD3D12RenderGraph * graph = nullptr;
		uint64 generation = 0;
		uint32 epoch = 0;
		uint32 sequence = 0;
		bool store = false;
		bool weighted = false;
		use_t use;
	};
	std::array<eye_t, 2> eyes;
};

namespace d3d12Taa {
constexpr uint32 HISTORY = 1u;				 // TaaParms flags: the history may be read
constexpr uint32 ENCODED = 2u;				 // gammaRect holds the sRGB encoding
constexpr uint32 GBUFFER = 4u;				 // the G-buffer holds the frame: motion and what was drawn
constexpr uint32 VISUALIZE = 8u;			 // visualizeUav gets r_taaVisualize's view
constexpr uint32 RESPONSIVE = 16u;			 // the stencil's D3D12_TAA_RESPONSIVE_STENCIL bit is the mask
constexpr uint32 VISUALIZE_RESPONSIVE = 32u; // the view shows the mask (r_taaVisualize 2)
constexpr uint32 RESPONSIVE_BASE = 64u;		 // baseSrv: the scene before the marked draws
constexpr uint32 WEIGHT = 256u;				 // blend by the history's accumulated weight
constexpr uint32 WEIGHT_HISTORY = 512u;		 // weightSrv: the history's weight
constexpr uint32 WEIGHT_STORE = 1024u;		 // weightUav: this frame's
// The native TAA blends by the accumulated weight as TAAU does: off, so its frames stay those of before (the tests turn
// it on through d3d12TaaInput_t::nativeWeight).
constexpr bool NATIVE_WEIGHT = false;
// TAAU: frames a still thin feature's history holds after its box last held it, while this frame's samples miss it.
// 8 held the trails of sparks and the rims a dying muzzle flash had lit; 2 broke a 45 degree rod into dots.
constexpr float LOCK_FRAMES = 3.0f;
constexpr DXGI_FORMAT WEIGHT_FORMAT = DXGI_FORMAT_R16G16_FLOAT;
// Rows: GL's clip space of this frame, without the jitter, to the frame before's; the identity to the bit when the
// camera did not move, so a still pixel reads its history with a Load.
[[nodiscard]] std::array<float, 16> Reprojection( const rtView_t & view );
}

// What a resolve's TAA reads besides the scene: the view's jitter, camera and history, the scene's rectangle
// that still holds the sRGB encoding of the gamma composite (the decode pass is spared), whether the stencil
// holds the scene's responsive mask, whether the other HDR surface holds the scene before its marked draws, and
// TAAU's output rectangle, larger than the viewport (nullopt: the viewport's).
struct d3d12TaaInput_t {
	idD3D12TaaHistory & history;
	const rtView_t & view;
	std::optional<renderRect_t> encoded;
	bool responsive = false;
	bool responsiveBase = false;
	std::optional<renderRect_t> output;
	bool nativeWeight = d3d12Taa::NATIVE_WEIGHT; // a native frame blends by the weight too
};

// b0 of internal/taa.hlsl.
struct d3d12TaaParms_t {
	float reprojection[16]; // rows
	float inputRect[4];		// x, y, width, height of this frame's samples in the scene
	float outputRect[4];	// of the output in its texture
	float historyRect[4];	// of the history's output in its texture
	int32 gammaRect[4];		// left, top, right, bottom (exclusive): the taps there are sRGB
	float jitter[2];		// rtView_t's, pixels +y up
	float filterScale;		// 1 / taaFilterSize
	float currentWeight;
	float historyScale; // preExposure / the history's
	float lumaScale;	// exposure / preExposure: the luma the tonemap sees
	uint32 flags;		// d3d12Taa
	uint32 sceneSrv;
	uint32 depthSrv;
	uint32 motionSrv; // GB2
	uint32 albedoSrv; // GB3
	uint32 historySrv;
	uint32 outputUav;
	uint32 visualizeUav;
	uint32 stencilSrv;		// the depth's stencil plane
	float responsiveWeight; // of this frame inside the mask
	uint32 baseSrv;			// with RESPONSIVE_BASE
	uint32 weightSrv;		// with WEIGHT_HISTORY
	uint32 weightUav;		// with WEIGHT_STORE
	float lockFrames;		// LOCK_FRAMES
};
static_assert( sizeof( d3d12TaaParms_t ) == 208 );
