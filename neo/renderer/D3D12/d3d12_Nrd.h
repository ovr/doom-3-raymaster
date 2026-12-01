// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	NVIDIA NRD (third_party/NRD, USE_NRD) as the denoiser of the ray traced passes, r_rtDenoiser 1 (R18). NRD hands
	out compute dispatches of its own compiled DXIL; each becomes a COMPUTE pass of the render graph:

	  root signatures    per pipeline's (textures, storage textures): b0 space1 a root CBV, s0 and s1 space1 NRD's
	                     two samplers static, a table of t0.. and u0.. in space0. NRD's DXIL binds registers, ours
	                     does not: these are the only root signatures besides the backend's two.
	  descriptor tables  a range of the shader-visible heap per pipeline and texture set, copied once from the
	                     textures' views and kept while the textures live (guides made again take their eye's
	                     along): no slot is written again.
	  denoiser           per signal and eye, an NRD instance with its pools, inputs and outputs at the scene's size
	                     (a texel per pixel; per stride pixels in the indirect light's grid), committed and imported
	                     into the graphs: REBLUR_SPECULAR, REBLUR_DIFFUSE_SH, SIGMA_SHADOW_TRANSLUCENCY. NRD runs on
	                     the viewport's part of them (rectSize): a resolution scale that moves makes nothing again;
	                     CLEAR_AND_RESTART for a new epoch, a skipped frame, r_rtHistory 0, new textures and after
	                     a level load, which keeps them (RESTART keeps NRD's textures, which a first frame reads). A
	                     screenshot (rtView_t::store false)
	                     has instances of its own that start anew each time; they stay while screenshots come
	                     (com_aviDemo takes one a frame) and go SCREENSHOT_IDLE stored frames after the last.
	  guides             per eye and set (the pixels; the grid), NRD's IN_VIEWZ, IN_NORMAL_ROUGHNESS and IN_MV
	                     (internal/nrdGuides.hlsl), written once per frame for the signals that share them. The
	                     pixels' also hold REBLUR_SPECULAR's IN_VIEWZ, the sky's where a pixel is not glossy: NRD
	                     skips the tiles without a glossy pixel.

	NRD's textures hold rows from the top, as the D3D clip space of the matrices it is given: GL's projection
	with its z made 0 .. 1, GL's model view (NRD takes it as the right-handed one it is). View z is the clip w,
	the time between frames the view's (rtView_t::frameMs): NRD's own timer would make no two runs alike.
	Lengths are world units, 39.37 to a metre: NRD's defaults in metres are scaled by it. A grid's texel is its
	block's first pixel and the grid may reach past the viewport: its projection and motion are mapped to that.
*/

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../RayTracingSettings.h"
#include "d3d12_Descriptors.h"
#include "d3d12_Pipelines.h"
#include "d3d12_RenderGraph.h"

class idD3D12InternalPasses;
class idD3D12SceneTarget;
class idD3D12DebugGroups;

// NRD's cameraJitter of rtView_t's (pixels, +y up) for a denoiser of stride pixels a texel: NRD's sample lies at its
// texel's uv plus it, and its uv counts down, so x turns.
[[nodiscard]] std::array<float, 2>	D3D12_NrdCameraJitter( const float jitter[2], uint32 stride );

class idD3D12Nrd {
public:
									idD3D12Nrd( const idD3D12Device & device, const idD3D12Library & library, idD3D12Graveyard & graveyard,
										idD3D12DescriptorPool & srvPool, idD3D12InternalPasses & passes, const idD3D12ComputeRootSignature & computeRoot );
									~idD3D12Nrd();
									idD3D12Nrd( const idD3D12Nrd & ) = delete;
	idD3D12Nrd &					operator=( const idD3D12Nrd & ) = delete;

	[[nodiscard]] static bool		Available();	// built with NRD

	// What rt composite's NRD stage reads: NRD's output, rows from the top, for a glossy pixel, the ray for a mirror.
	struct reflectionOutput_t {
		d3d12GraphResource_t		denoised;			// OUT_SPEC_RADIANCE_HITDIST
		d3d12GraphResource_t		normalRoughness;	// the guide: a glossy pixel's material id
		d3d12GraphResource_t		rays;				// invalid when the frame traces nothing
	};
	// The glossy reflections of rect (the viewport, inside the scene) through REBLUR_SPECULAR of view's eye: rays is
	// rt reflect's texture of rect (with settings.checkerboard only WHITE's glossy cells), invalid when the frame traces
	// nothing (then NRD's last output stands). nullopt without a G-buffer, an output of the frame before, or a lost
	// device.
	[[nodiscard]] std::optional<reflectionOutput_t>	Reflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene,
										const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & rect, d3d12GraphResource_t rays );
	struct indirectOutput_t {
		d3d12GraphResource_t		amount;
		d3d12GraphResource_t		aux;
	};
	// The indirect light's grid (a texel per stride pixels of rect) through REBLUR_DIFFUSE_SH: amount and chroma are
	// rt indirect's, invalid when the frame traces nothing. Returns what rt indirect upsample reads, in rt indirect's
	// layout; nullopt as Reflections.
	[[nodiscard]] std::optional<indirectOutput_t>	Indirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene,
										const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & rect, uint32 stride,
										d3d12GraphResource_t amount, d3d12GraphResource_t chroma );
	// The traced shadows of rect (the viewport, inside the scene) through SIGMA_SHADOW_TRANSLUCENCY: sceneColor holds
	// the traced lights without shadows, lights the light target with the penumbrae in its alpha (R16), read unless
	// view.held (then NRD's last output stands). Returns OUT_SHADOW_TRANSLUCENCY, rows from the top, which rt shadow
	// apply's NRD stage reads; nullopt as Reflections.
	[[nodiscard]] std::optional<d3d12GraphResource_t>	Shadows( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene,
										const rtShadowSettings_t & settings, const rtView_t & view, const renderRect_t & rect,
										d3d12GraphResource_t sceneColor, d3d12GraphResource_t lights );
	// After the resolve: the validation view of the last signal run with settings.validation over viewport of the
	// output, once, executed. Nothing when there is none of that size.
	void							DrawValidation( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const renderRect_t & viewport,
										idD3D12DebugGroups * groups );
	void							Drop();		// every instance and texture through the graveyard: Resize, Shutdown
	// EndLevelLoad: every history starts again as with new textures (CLEAR_AND_RESTART), the instances and their
	// textures stay at their size; making them again cost the first frame of a map 25-65 ms.
	void							Restart();
	[[nodiscard]] uint64			Bytes() const { return bytes; }
	[[nodiscard]] uint32			Made() const { return creations; }	// instances and guide sets made since Init

private:
	enum class signal_t : uint8 { REFLECTION, INDIRECT, SHADOW, COUNT };
	static constexpr int			EYES = 3;	// the left (or only) eye, the right one, a screenshot's
	static constexpr size_t			PIXELS = 0;	// guide sets: a texel per pixel, the bumped normal
	static constexpr size_t			GRID = 1;	// the indirect light's grid, the plane
	static constexpr size_t			GUIDE_SETS = 2;
	[[nodiscard]] static constexpr size_t GuideCount( size_t set ) { return ( set == PIXELS ) ? 4 : 3; }
	static constexpr uint32			SCREENSHOT_IDLE = 60;	// stored frames a screenshot's instances outlive it

	struct texture_t {
		idComPtr<ID3D12Resource>	resource;
		d3d12ResourceState_t		state;
		d3d12Descriptor_t			srv;
		d3d12Descriptor_t			uav;
		uint64						bytes = 0;
	};
	struct guides_t {
		std::array<texture_t, 4>	textures;	// IN_VIEWZ, IN_NORMAL_ROUGHNESS, IN_MV; the pixels' also REBLUR_SPECULAR's IN_VIEWZ
		uint32						width = 0;			// the textures', written over the viewport's part
		uint32						height = 0;
		uint32						stride = 1;			// pixels a side per texel
		uint32						epoch = 0;
		uint32						sequence = 0;
		std::array<float, 3>		limits = { 0.0f, 0.0f, 0.0f };
		bool						written = false;	// for epoch, sequence and limits
	};
	// Where NRD's texel centres lie in the viewport: uv = scale uv' + offset, v from the top.
	struct texelMap_t {
		float						scale[2] = { 1.0f, 1.0f };
		float						offset[2] = { 0.0f, 0.0f };
	};
	struct table_t {
		d3d12Descriptor_t			first;
		uint32						count = 0;
	};
	struct denoiser_t;
	struct rootSignature_t {
		uint32						textures = 0;
		uint32						storage = 0;
		idComPtr<ID3D12RootSignature>	signature;
	};

	[[nodiscard]] denoiser_t *		Denoiser( signal_t signal, int eye, uint32 width, uint32 height, uint32 stride, bool validation );
	// The textures' size for rect of scene: the scene's, in texels of stride pixels.
	[[nodiscard]] static std::array<uint32, 2>	TextureSize( const idD3D12SceneTarget & scene, const renderRect_t & rect, uint32 stride );
	[[nodiscard]] guides_t *		Guides( int eye, size_t set, uint32 width, uint32 height, uint32 stride );
	// Imports guides into the graph and adds nrd guides over rect unless they hold view's frame with limits already.
	// limits: the roughness that reflects nothing, the fade below it, the mirror's (R20's glossy pixels are material
	// 1); nullopt for a signal that reads no material: whatever the guides were last written with.
	[[nodiscard]] bool				WriteGuides( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, guides_t & guides, size_t set,
										const rtView_t & view, const renderRect_t & rect, const std::optional<std::array<float, 3>> & limits,
										std::unordered_map<const texture_t *, d3d12GraphResource_t> & imported );
	// The denoiser's dispatches of the frame over rectWidth x rectHeight texels of its textures, a graph pass each, after
	// SetCommonSettings for view.
	[[nodiscard]] bool				AddDispatches( idD3D12RenderGraph & graph, denoiser_t & denoiser, guides_t & guides, const rtView_t & view,
										bool restart, uint32 rectWidth, uint32 rectHeight, const texelMap_t & map,
										std::unordered_map<const texture_t *, d3d12GraphResource_t> & imported );
	// view's instances, a stored frame's eye or a screenshot's 2; counts the stored frames since the last screenshot.
	[[nodiscard]] int				Eye( const rtView_t & view );
	void							BuryScreenshot();
	void							BuryTables( denoiser_t & denoiser );
	[[nodiscard]] bool				CreateTexture( texture_t & texture, DXGI_FORMAT format, uint32 width, uint32 height, const wchar_t * name );
	void							BuryTexture( texture_t & texture );
	void							BuryDenoiser( denoiser_t & denoiser );
	void							BuryGuides( guides_t & guides );
	[[nodiscard]] ID3D12RootSignature *	RootSignature( uint32 textures, uint32 storage );
	[[nodiscard]] ID3D12PipelineState *	Pipeline( const void * dxil, uint64 size, ID3D12RootSignature & root );
	[[nodiscard]] const d3d12ComputePipeline_t *	ComputePipeline( d3d12ComputePipeline_t & pipeline, const char * stage, const wchar_t * name );
	[[nodiscard]] d3d12GraphResource_t	Import( idD3D12RenderGraph & graph, const char * name, texture_t & texture, uint32 width, uint32 height,
										std::unordered_map<const texture_t *, d3d12GraphResource_t> & imported );

	const idD3D12Device &			device;
	const idD3D12Library &			library;
	idD3D12Graveyard &				graveyard;
	idD3D12DescriptorPool &			srvPool;
	idD3D12InternalPasses &			passes;
	const idD3D12ComputeRootSignature &	computeRoot;
	std::array<std::array<std::unique_ptr<denoiser_t>, static_cast<size_t>( signal_t::COUNT )>, EYES>	denoisers;
	std::array<std::array<guides_t, GUIDE_SETS>, EYES>	guides;
	std::vector<rootSignature_t>	rootSignatures;
	std::unordered_map<const void *, idComPtr<ID3D12PipelineState>>	pipelines;	// by NRD's DXIL
	d3d12ComputePipeline_t			guidesPipeline;
	d3d12ComputePipeline_t			reflectPack;
	d3d12ComputePipeline_t			indirectPack;
	d3d12ComputePipeline_t			indirectUnpack;
	d3d12ComputePipeline_t			shadowPack;
	idComPtr<ID3D12PipelineState>	validation;		// on first use
	uint64							bytes = 0;
	uint32							creations = 0;
	int								validationEye = -1;		// whose signal left a validation view to draw
	signal_t						validationSignal = signal_t::REFLECTION;
	uint32							screenshotIdle = SCREENSHOT_IDLE;	// stored frames since the last screenshot
	uint32							idleEpoch = 0;			// the last stored frame counted, of eye 0
	uint32							idleSequence = 0;
};
