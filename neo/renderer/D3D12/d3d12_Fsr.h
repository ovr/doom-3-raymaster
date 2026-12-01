// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	AMD FSR (USE_FSR) through the FFX API of AMD's FidelityFX SDK (the submodule third_party/FidelityFX-SDK,
	Kits/FidelityFX). AMD's signed amd_fidelityfx_loader_dx12.dll and
	amd_fidelityfx_upscaler_dx12.dll are never linked: both load at Init from the exe's folder only, the
	upscaler first, so that the loader takes the module already there. Unlike the exe they need the VC++
	runtime DLLs (MSVCP140), from System32. The upscaler holds FSR 4 (the ML upscaler: RX 9000, and RX 7000
	on INT8) and FSR 3.1; a newer driver may add versions of its own, whose names end in '*'. Without the SDK
	in the build, the DLLs, the runtime or a version for the device, FSR is not offered.

	An upscaler context per eye, made by the first Prepare that needs it, for an output size and a version: its
	history and resources are FSR's own. A context of another size or version, and every one at Drop, waits in a
	list until the fence of the last list that could use it has passed (Retire); the destructor, after the
	device went idle, destroys the rest. Every call into the DLLs mutes the debug layer's #989 (BeginForeignCalls).
*/

#include "../PostProcessSettings.h"
#include "../RayTracingSettings.h"
#include "d3d12_Local.h"

class idD3D12Device;

class idD3D12Fsr {
public:
	struct version_t {
		uint64						id = 0;			// for ffxOverrideVersion
		idStr						name;			// "FSR " and the loader's name, "FSR 4.1.2" or a driver's "FSR 4.1.3 *"
		std::array<int, 3>			number = {};	// major, minor, patch read from the name
	};
	// A dispatch in FFX's terms: rows top down, the inputs from (0, 0) at the render size, the states the graph's
	// SRV (all shader resource) and UAV.
	struct dispatch_t {
		ID3D12Resource *			color = nullptr;		// pre-exposed linear HDR, RGBA16F
		ID3D12Resource *			depth = nullptr;		// R32F, 1 - near / distance: an infinite far plane, 1 nothing drawn
		ID3D12Resource *			motion = nullptr;		// RG16F, pixels from this frame's position to the frame before's
		ID3D12Resource *			reactive = nullptr;		// R8, nullptr for none
		ID3D12Resource *			exposure = nullptr;		// R32F 1 x 1: what the tonemap multiplies the radiance by
		ID3D12Resource *			output = nullptr;		// RGBA16F at the output size
		std::array<uint32, 2>		renderSize = {};
		std::array<uint32, 2>		outputSize = {};
		std::array<float, 2>		jitter = {};			// pixels, +y down: a sample lies at its centre less it
		float						preExposure = 1.0f;
		float						frameMs = 0.0f;			// the view's time since the frame before
		float						cameraNear = 1.0f;
		float						fovY = 1.0f;			// radians
		uint32						epoch = 0;				// another than the last dispatch's starts the history again
		uint32						sequence = 0;			// the frame of the epoch: one that skips does too
	};

	explicit						idD3D12Fsr( const idD3D12Device & device );	// loads the DLLs and lists the versions for device
									~idD3D12Fsr();
									idD3D12Fsr( const idD3D12Fsr & ) = delete;
	idD3D12Fsr &					operator=( const idD3D12Fsr & ) = delete;

	[[nodiscard]] bool				Available() const { return !versions.empty(); }
	[[nodiscard]] std::span<const version_t>	Versions() const { return versions; }
	// The newest version of a major one (4 the ML upscaler), 0 of all: what the loader takes without an override.
	[[nodiscard]] const version_t *	Newest( int major = 0 ) const;
	// r_fsrVersion's: FSR4 or FSR3 the newest of that major, AUTO (or a major there is none of) the newest of all, by
	// its id: Auto and the version it names share a context, so a switch between them keeps the history.
	[[nodiscard]] const version_t *	Pick( fsrVersion_t version ) const;
	// "FSR 4.1.2, FSR 3.1.6, FSR 2.3.4" or why there is no FSR, for the log.
	[[nodiscard]] const idStr &		Status() const { return status; }

	// The eye's context for an output of up to width x height and version (nullptr the newest); one of another
	// size or version retires after fence. False when FFX refuses it (said in the log): it is not asked for the
	// same one again before Drop.
	[[nodiscard]] bool				Prepare( int eye, uint32 width, uint32 height, const version_t * version, bool debugChecking, uint64 fence );
	// Records the eye's FSR into list; Prepare made its context this frame. The history starts again at a new
	// epoch, render or output size, after a frame it did not see (a sequence that skips) and after a failure.
	[[nodiscard]] bool				Dispatch( ID3D12GraphicsCommandList4 & list, int eye, const dispatch_t & dispatch );
	// The name of the version the eye's context runs ("FSR 4.1.2"), empty without one.
	[[nodiscard]] const idStr &		Running( int eye ) const;
	// FFX's own render size, jitter phases and jitter offset for the eye's context (the tests hold ours to them).
	[[nodiscard]] std::optional<std::array<uint32, 2>>	QueryRenderSize( int eye, uint32 width, uint32 height, fsrQuality_t quality ) const;
	[[nodiscard]] std::optional<uint32>	QueryJitterPhases( int eye, uint32 renderWidth, uint32 outputWidth ) const;
	[[nodiscard]] std::optional<std::array<float, 2>>	QueryJitter( int eye, uint32 index, uint32 phases ) const;
	void							Drop( uint64 fence );		// every context retires after fence: Resize, EndLevelLoad
	void							Retire( uint64 waitedFence );
	// FFX refused an eye's context since the last Drop: FSR is not offered so long (caps.fsr).
	[[nodiscard]] bool				Refused() const { return refusals[0].has_value() || refusals[1].has_value(); }
	// FFX's errors and warnings so far, of every context (FfxMessage; the tests hold them to none).
	[[nodiscard]] static uint32		Messages();

private:
	struct library_t;
	struct context_t;
	struct refusal_t {
		uint32						width = 0;
		uint32						height = 0;
		uint64						version = 0;
		bool						debugChecking = false;
		bool						operator==( const refusal_t & ) const = default;
	};
	const idD3D12Device &			device;
	std::unique_ptr<library_t>		library;
	std::vector<version_t>			versions;
	idStr							status;
	std::array<std::unique_ptr<context_t>, 2>	eyes;
	std::vector<std::pair<std::unique_ptr<context_t>, uint64>>	retired;	// with the fence each waits for
	std::array<std::optional<refusal_t>, 2>	refusals;	// per eye: what FFX refused, until Drop
};

/*
	FSR in the HDR resolve (d3d12_Hdr.h), TAA's first pass replaced:

	  SceneColor, Depth, GB2/GB3, Stencil (the responsive mask), the scene before the marked draws, EyeAdaptation
	    └─[FSR inputs, compute, the drawn view]─→ colour, depth, motion, reactive, exposure: FFX's terms, from (0, 0)
	        with the rows top down (d3d12FsrInputsParms_t)
	          └─[FSR: FFX records into the list, External]─→ upscaled (the output's size, rows top down)
	              └─[FSR output, compute]─→ the scene's size, in the output's rectangle with GL's rows: what the
	                  sharpen and the rest read; the colour FSR was given, at its nearest texel, where FFX's dispatch failed
*/
// What a resolve's FSR reads besides the scene, as d3d12TaaInput_t: the view's jitter, camera, eye and epoch, the
// scene's rectangle still in the sRGB encoding, the responsive mask and the scene before its draws, the output.
struct d3d12FsrInput_t {
	idD3D12Fsr &					fsr;
	const rtView_t &				view;
	std::optional<renderRect_t>		encoded;
	bool							responsive = false;
	bool							responsiveBase = false;
	renderRect_t					output;
};

namespace d3d12Fsr {
constexpr uint32					ENCODED = 1u;			// FsrInputsParms flags: gammaRect holds the sRGB encoding
constexpr uint32					GBUFFER = 2u;			// the G-buffer holds the frame
constexpr uint32					RESPONSIVE = 4u;		// the stencil holds the responsive mask: reactiveUav is written
constexpr uint32					RESPONSIVE_BASE = 8u;	// baseSrv: the scene before the marked draws
constexpr float						METERS_PER_UNIT = 0.0254f;	// a unit is an inch
}

// b0 of internal/fsrInputs.hlsl.
struct d3d12FsrInputsParms_t {
	float							reprojection[16];	// rows, d3d12Taa::Reprojection
	int32							inputRect[4];		// x, y, width, height of the drawn view in the scene
	int32							gammaRect[4];		// left, top, right, bottom (exclusive): the taps there are sRGB
	uint32							flags;				// d3d12Fsr
	uint32							sceneSrv;
	uint32							depthSrv;
	uint32							motionSrv;			// GB2
	uint32							albedoSrv;			// GB3
	uint32							stencilSrv;
	uint32							baseSrv;
	uint32							eyeSrv;				// EyeAdaptation
	uint32							colorUav;
	uint32							depthUav;
	uint32							motionUav;
	uint32							reactiveUav;
	uint32							exposureUav;
	float							reactive;			// fsrReactive
	float							lumaScale;			// exposure / preExposure: the luma the tonemap sees
	uint32							unused;
};
static_assert( sizeof( d3d12FsrInputsParms_t ) == 160 );

// b0 of internal/fsrOutput.hlsl.
struct d3d12FsrOutputParms_t {
	int32							outputRect[4];		// x, y, width, height in the scene
	int32							inputRect[4];		// the scene's rectangle FSR read
	uint32							inputSrv;			// FFX's output, rows top down from (0, 0); with drawn FSR's colour input
	uint32							outputUav;
	uint32							sceneSrv;			// the alpha: FFX's is not the scene's (FSR 4 leaves it below 1)
	uint32							drawn;				// 1: FFX's dispatch failed, inputSrv has inputRect's size
};
static_assert( sizeof( d3d12FsrOutputParms_t ) == 48 );
