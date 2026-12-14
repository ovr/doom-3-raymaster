// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The passes that trace the GPU scene (R15), on the render graph, over what idD3D12RayTracing built last:

	  rt reflect       COMPUTE  r_rtReflections (R20): a ray per pixel of the main view (internal/rtReflect.hlsl), from
	                            the depth and the G-buffer, a mirror's about the normal, a rougher pixel's of its lobe,
	                            its hit lit by the scene's lights → RGBA16F of the viewport, before the Fresnel;
	                            the glossy pixels' then go through NRD (idD3D12Nrd) or into r_rtReference's mean
	  rt composite     RASTER   that (NRD's output it reads itself) times the surface's Fresnel, the scale and
	                            preExposure, added to the HDR scene (internal/rtComposite.hlsl)
	  rt debug         RASTER   r_rtDebug: a ray per pixel of the main view (internal/rtDebug.hlsl) over the output
	  rt shadow ratio  RASTER   r_rtShadows, after the traced lights (R16): per pixel and channel what the shadows
	                            leave, 1 - the light target over the scene (internal/rtShadowRatio.hlsl) → RGBA16F,
	                            into r_rtReference's mean or as it is; NRD (R18) packs it itself, then only for r_rtDebug 6
	  rt shadow apply  RASTER   the scene times what is left, SIGMA's output read itself (internal/rtShadowApply.hlsl)
	  rt guides        COMPUTE  R19: the indirect light's grid of the main view, a texel per stride pixels, its depth's
	                            plane packed and the depth's slope (internal/rtGuides.hlsl, include/rtGuide.hlsli)
	  rt indirect      COMPUTE  r_rtIndirect (R19): a ray of one bounce per texel of that grid (internal/rtIndirect.hlsl)
	                            → what came and from where (include/rtBounce.hlsli); then through NRD or into
	                            r_rtReference's means
	  rt indirect upsample  RASTER  every pixel takes the texels of its surface by its own normal, times its albedo,
	                            added to the HDR scene (internal/rtUpsample.hlsl)
	  rt ... mean      COMPUTE  r_rtReference: a signal into its plain mean over the frames while the eye stands still
	                            (internal/rtAccumulate.hlsl), which idD3D12RtHistory keeps

	The rays read the scene through ResourceDescriptorHeap (include/raytracing.hlsli): the TLAS, the records, the
	instance table, the static and the skinned vertices, the static indexes, the lights, the records' and lights'
	textures (made readable first) and two linear samplers, repeating and clamped, held for the context's life.

	A render program that traces (the program table's `traces`) reads the same through b4 in its pixel stage:
	DrawResources is what the draw recorder asks per such draw. Its noise is renderer/BlueNoise.h as a texture.
*/

#include <array>

#include "../RayTracingSettings.h"
#include "d3d12_GpuScene.h"
#include "d3d12_RayTracing.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_RtWorld.h"

class idD3D12InternalPasses;
class idD3D12LightClusters;
class idD3D12Nrd;
class idD3D12RtHistory;
enum class rtHistorySlot_t : uint8;
class idD3D12SceneTarget;
class idD3D12SamplerHeap;
class idD3D12TextureStore;

class idD3D12RtPasses {
public:
	idD3D12RtPasses( const idD3D12Device & device, const idD3D12ComputeRootSignature & computeRoot,
		idD3D12InternalPasses & passes, idD3D12SamplerHeap & samplers, idD3D12BufferStore & buffers,
		idD3D12TextureStore & textures, idD3D12Barriers & barriers );
	idD3D12RtPasses( const idD3D12RtPasses & ) = delete;
	idD3D12RtPasses & operator=( const idD3D12RtPasses & ) = delete;
	void CreateDefaults();									 // the samplers and the noise texture
	void SetNrd( idD3D12Nrd * denoiser ) { nrd = denoiser; } // nullptr: nothing is filtered
	// R30, R31, R32: the lights of the hits by cell, the irradiance cache and volume; nullptr: none
	void SetWorld( idD3D12LightGrid * grid, idD3D12IrradianceCache * irradiance, idD3D12IrradianceVolume * probes = nullptr ) {
		lightGrid = grid;
		cache = irradiance;
		volume = probes;
	}
	void DestroyDefaults(); // the noise texture, before the texture store's DestroyAll

	// b4 of a draw that traces: the heap indices of what the last build holds, their transitions queued for the
	// open list. All zero (nothing valid) while the last build cannot be traced.
	[[nodiscard]] d3d12TraceResources_t DrawResources( idD3D12RenderGraph & graph, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene,
		std::vector<d3d12GraphRead_t> & reads );

	// After the resolve: view's rays over viewport of the output, executed. Nothing while the last build is not
	// valid or the device is lost.
	// rtDebug_t::CACHE reads what the irradiance cache holds, exposed by preExposure.
	void Debug( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene,
		rtDebug_t mode, const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups );
	// R23, in the bracket of the traced lights: clusters built for viewport, then the lights that trace their shadows
	// added to the scene and what the casters take of them to the light target, for the pixels the G-buffer's id
	// gives it, executed. False: nothing was added (no G-buffer, nothing to trace, a lost device).
	[[nodiscard]] bool ScreenLights( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RayTracing & rt,
		idD3D12GpuScene & gpuScene, idD3D12LightClusters & clusters, const screenLightSettings_t & settings,
		const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups );
	// In the HDR scene's linear phase, after the G-buffer: the reflections of viewport added to its colour, or put
	// in its place (settings.alone), the glossy ones through NRD or r_rtReference's mean in history, executed. While
	// the last build cannot be traced the glossy pixels take what those hold; nothing without them or a G-buffer.
	// Trace (the rays and their filter: the G-buffer, the GPU scene and the history only) may go before the lights,
	// Composite after them, with the same viewport and in the same frame; Reflections is both.
	void TraceReflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history,
		idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene, const rtReflectionSettings_t & settings,
		const rtView_t & view, const renderRect_t & viewport, idD3D12DebugGroups * groups );
	void CompositeReflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene,
		const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
		float preExposure, idD3D12DebugGroups * groups );
	void Reflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history, idD3D12RayTracing & rt,
		idD3D12GpuScene & gpuScene, const rtReflectionSettings_t & settings, const rtView_t & view,
		const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups );
	// In the HDR scene's linear phase, after the bracket of the traced lights: viewport of the scene loses what the
	// light target holds of it, executed (settings.show: what is left, in the scene's place). Nothing without one.
	// settings.Penumbrae() and a G-buffer of the frame: what is left goes through NRD, which takes the light target's
	// penumbrae as well; settings.reference: into its mean in history.
	void Shadows( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history,
		const rtShadowSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
		float preExposure, idD3D12DebugGroups * groups );
	// In the HDR scene's linear phase, after the lights and the G-buffer: one bounce of light added to viewport of
	// the scene (settings.alone: in its place, without the albedo), through NRD or r_rtReference's means, executed.
	// While the last build cannot be traced the frame takes what those hold; nothing without them or a G-buffer.
	// Trace and Composite as the reflections'.
	void TraceIndirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history,
		idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene, const rtIndirectSettings_t & settings,
		const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups );
	void CompositeIndirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene,
		const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
		float preExposure, idD3D12DebugGroups * groups );
	void Indirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history, idD3D12RayTracing & rt,
		idD3D12GpuScene & gpuScene, const rtIndirectSettings_t & settings, const rtView_t & view,
		const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups );

private:
	// What the upsample reads of the indirect light's grid (include/rtGuide.hlsli), in one graph.
	struct guideUses_t {
		d3d12GraphResource_t guides;
		d3d12GraphResource_t slope;
	};
	// What a trace leaves its composite: held in the graph of generation, which Reset (the frame's end) ends.
	struct reflectionTrace_t {
		uint64 generation = 0;
		renderRect_t viewport;
		renderRect_t rect;
		d3d12GraphResource_t filtered;
		d3d12GraphResource_t rays; // NRD's: the mirrors' rays, invalid without
		d3d12GraphResource_t normalRoughness;
		bool nrdOutput = false;
	};
	struct indirectTrace_t {
		uint64 generation = 0;
		renderRect_t viewport;
		renderRect_t rect;
		uint32 stride = 1;
		uint32 width = 0; // the grid's
		uint32 height = 0;
		d3d12GraphResource_t filtered;
		d3d12GraphResource_t spread;
		guideUses_t guides;
	};
	// RG6: how the traces read the depth; with async compute an R32F copy, made once per batch, which the compute
	// queue can read.
	struct traceDepth_t {
		d3d12GraphResource_t resource;
		d3d12GraphAccess_t access = d3d12GraphAccess_t::DEPTH_READ;
	};
	[[nodiscard]] traceDepth_t TraceDepth( idD3D12RenderGraph & graph, d3d12GraphResource_t depth, uint32 width, uint32 height );
	// Adds rt guides over rect of the scene, a texel per stride pixels a side. nullopt without a G-buffer.
	[[nodiscard]] std::optional<guideUses_t> AddGuides( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const rtView_t & view,
		const renderRect_t & viewport, const renderRect_t & rect, uint32 stride );
	// r_rtReference: signal into its plain mean over the frames in slot of history (internal/rtAccumulate.hlsl).
	// signal invalid: a frame without rays, the mean stays; restart: it starts again. Invalid when there is neither
	// a mean nor a signal.
	[[nodiscard]] d3d12GraphResource_t Accumulate( idD3D12RenderGraph & graph, idD3D12RtHistory & history, const rtView_t & view,
		rtHistorySlot_t slot, uint32 width, uint32 height, d3d12GraphResource_t signal, bool restart );
	[[nodiscard]] ID3D12PipelineState * DebugPipeline( bool floatOutput );
	[[nodiscard]] ID3D12PipelineState * CompositePipeline( bool add, bool nrdOutput );
	[[nodiscard]] ID3D12PipelineState * ShadowRatioPipeline();
	[[nodiscard]] ID3D12PipelineState * ShadowApplyPipeline( bool show, bool nrdOutput );
	[[nodiscard]] ID3D12PipelineState * UpsamplePipeline( bool add );
	[[nodiscard]] const d3d12ComputePipeline_t * ComputePipeline( d3d12ComputePipeline_t & pipeline, const char * stage, const wchar_t * name );
	// Whether the last build can be traced. When it can and a texture may have left its read state since the last
	// time, a pass makes what the rays sample (the scene's textures, the noise) readable again, after what came before.
	[[nodiscard]] bool Traceable( idD3D12RenderGraph & graph, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene );

	const idD3D12Device & device;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12SamplerHeap & samplers;
	idD3D12BufferStore & buffers;
	idD3D12TextureStore & textures;
	idD3D12Barriers & barriers;
	textureHandle_t noise = textureHandle_t::NONE;
	// scene id, sequence and the store's state changes at the last "rt textures readable": a draw asks per draw
	std::optional<std::array<uint64, 3>> readable;
	std::array<idComPtr<ID3D12PipelineState>, 2> debug;		// [the float output]; on first use, as all of them
	std::array<idComPtr<ID3D12PipelineState>, 4> composite; // by NRD's output, then add
	d3d12ComputePipeline_t reflect;
	d3d12ComputePipeline_t reflectPbr; // RT_PBR=1: a scene with a material that has maps of its own or an RGB diffuse
	d3d12ComputePipeline_t indirectPbr;
	d3d12ComputePipeline_t indirectBounces; // BOUNCES=1: r_rtReferenceBounces
	d3d12ComputePipeline_t indirectBouncesPbr;
	d3d12ComputePipeline_t volumeTrace; // R32, on first use
	d3d12ComputePipeline_t volumeTracePbr;
	idComPtr<ID3D12PipelineState> shadowRatio;
	std::array<idComPtr<ID3D12PipelineState>, 4> shadowApply; // by NRD's output, then show
	d3d12ComputePipeline_t guides;
	idComPtr<ID3D12PipelineState> screenLight; // into the scene and the light target
	d3d12ComputePipeline_t indirect;
	d3d12ComputePipeline_t accumulate;
	d3d12ComputePipeline_t depthCopy;
	std::array<idComPtr<ID3D12PipelineState>, 2> upsample; // by add
	uint32 linearSampler = 0;
	uint32 clampSampler = 0;
	idD3D12Nrd * nrd = nullptr;
	idD3D12LightGrid * lightGrid = nullptr;
	idD3D12IrradianceCache * cache = nullptr;
	idD3D12IrradianceVolume * volume = nullptr;
	std::optional<reflectionTrace_t> reflectionTrace;
	std::optional<indirectTrace_t> indirectTrace;
	struct depthCopied_t {
		uint64 generation = 0;
		int batch = 0;
		d3d12GraphResource_t depth;
		int written = -1; // the depth's last writer in the batch
		uint32 width = 0;
		uint32 height = 0;
		d3d12GraphResource_t copy;
		[[nodiscard]] bool Same( const depthCopied_t & other ) const {
			return generation == other.generation && batch == other.batch && depth == other.depth && written == other.written && width == other.width
				&& height == other.height;
		}
	};
	std::optional<depthCopied_t> depthCopied;
};
