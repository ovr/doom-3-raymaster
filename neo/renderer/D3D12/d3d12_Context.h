// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	idD3D12Context: the composition root of the Direct3D 12 backend. Only the facade
	(idRenderBackendD3D12) knows it. It holds every subsystem by value; members are built in the
	order below and destroyed in the reverse order after WaitIdle, so a member may keep references
	to the members declared before it. The context lives on the heap and never moves.

	idRenderBackendD3D12                     the facade; renderBackend points at it
	 └── std::unique_ptr<idD3D12Context>      Init .. Shutdown; implements idD3D12Submitter
	      ├── idD3D12Library                  d3d12.dll, dxgi.dll from System32; dxcompiler.dll, dxil.dll from the exe's folder
	      ├── idD3D12Device                   IDXGIFactory6, IDXGIAdapter1, ID3D12Device5, info queues, features
	      ├── idD3D12LiveObjectReport         the teardown messages, Debug: what is alive once the members below are gone
	      ├── idD3D12Queue                    ID3D12CommandQueue, ID3D12Fence; Waited() = the last explicit wait
	      ├── idD3D12Graveyard                GPU objects that die after the fence of their last list
	      ├── idD3D12CommandStream            ID3D12GraphicsCommandList4 + allocators reused by fence
	      ├── idD3D12ParallelLists            RG7: lists a pass's draws are recorded into beside it, executed after it
	      ├── idD3D12ComputeQueue             RG6: the graph's async passes; the direct queue waits for them at the join
	      ├── idD3D12DebugGroups              r_pix 2: the group stack, ended at a submit and begun again in the next list
	      ├── idD3D12GpuTimers                r_pix 1 and the frame's GPU time: a TIMESTAMP query heap resolved in EndFrame
	      ├── idD3D12PassTimer                r_pix 4: every render graph pass by name, a query heap of its own
	      ├── idD3D12Barriers                 transitions batched until the next draw, clear, copy or submit
	      ├── idD3D12DescriptorPool x 3       SRV, RTV, DSV: the permanent views; the SRVs also in the one
	      │                                   shader-visible heap, which draws index (bindless.hlsli)
	      ├── idD3D12SamplerHeap              the shader-visible sampler heap, a slot per sampler, kept
	      ├── idD3D12UploadPages              "constants": UPLOAD for the root CBVs in 16 MB pages, reused by fence
	      ├── idD3D12UploadPages              "staging": the copy sources of buffers and textures, 64 MB pages
	      ├── idD3D12Uploader                 copies through "staging" into the open list, a submit every 16 MB
	      ├── idD3D12BufferStore              bufferHandle_t → FRAME where r_d3d12FrameBuffers says, STATIC in DEFAULT + a CPU mirror
	      ├── idD3D12TextureStore             textureHandle_t → a committed texture + SRV, the black fallbacks
	      ├── idD3D12HlslCompiler             DXC over base/shaders/*.hlsl, the DXIL cache in shaders/cache
	      ├── idD3D12ShaderLibrary            shaderHandle_t, programHandle_t → DXIL stages, their PSOs
	      ├── idD3D12RootSignature            b0 to b4 of every PSO
	      ├── idD3D12ComputeRootSignature     b0 and b1 of the compute passes
	      ├── idD3D12PipelineJournal          every key drawn with, by program name: renderprogs/dxbc/pipelines.journal
	      ├── optional<idD3D12PipelineLibrary>  ID3D12PipelineLibrary1 over renderprogs/dxbc/pipelines.bin
	      ├── idD3D12PipelineFactory          normalized pipelineKey_t → a PSO kept with its program; the depth bias slots
	      ├── idD3D12SceneTarget              colour + depth in GL row order, the HDR scene, the G-buffer, the light target
	      ├── optional<idD3D12SwapChain>      IDXGISwapChain3, 3 back buffers + RTVs, latency object
	      ├── idD3D12InternalPasses           the present blit with the gamma LUT, the masked clear, the depth copy, r_d3d12ShowImage
	      ├── idD3D12Readback                 copies into a READBACK buffer for ReadOutputPixels
	      ├── idD3D12ScreenCopies             CopyOutputToTexture, CopyDepthToTexture: scene boxes into textures
	      ├── idD3D12DrawRecorder             clears and draws into the open pass: Prepare, Reserve, Record
	      ├── idD3D12ResourcePool             the render graph's transient textures and buffers, kept 30 frames unused
	      ├── idD3D12RenderGraph              the post-process passes: culling, transient resources, barriers
	      ├── idD3D12HdrPipeline              R13: the HDR scene's resolve on the graph, the combine LUT, the tonemap
	      ├── idD3D12Skinning                 R26: the frame's skinned vertices, which draws and BLAS read
	      ├── idD3D12GpuScene                 R15: the geometry records in a DEFAULT buffer, kept by the updates
	      ├── idD3D12LightClusters            R22: the lights of its table by cluster of a view (r_lightClusterDebug)
	      ├── idD3D12SceneDraws               R25: a view's commands from the tables, culled for ExecuteIndirect
	      ├── idD3D12RayTracing               R15: the BLAS cache, the skinned BLAS and the TLAS, built on the graph
	      ├── idD3D12LightGrid                R30: the lights of its table by cell of the world about the eye
	      ├── idD3D12IrradianceCache          R31: the light around the eye in the world, over the frames
	      ├── idD3D12IrradianceVolume         R32: probes in the air about the eye, for what has no surface
	      ├── idD3D12RtPasses                 R15: the passes that trace them (r_rtDebug)
	      ├── idD3D12RtHistory                R18: what the traced passes keep per eye for the next frame
	      ├── idD3D12Nrd                      R18: NRD's instances, textures and pipelines (r_rtDenoiser 1)
	      ├── idD3D12TaaHistory               R13, R18: TAA's outputs per eye, the next frame's history
	      └── idD3D12Fsr                      R13: AMD's FidelityFX DLLs, the FSR versions, an upscaler per eye

	Sync points: every wait is explicit, and everything that frees or reuses memory reads
	idD3D12Queue::Waited(), never the fence, so two runs record the same commands.

	  point                          waits for                     why
	  Present                        the frame before's fence      the vertex cache remaps the set it read (R3, R8);
	                                 (the frame's: in flight 1)    r_d3d12FramesInFlight, three sets
	  ReadOutputPixels               a signal after the copy       the CPU reads the readback buffer
	  staging full between frames    the fence of its oldest chunk  a level load stays in the pages there are
	  Resize, Shutdown               a signal after the last Present  ResizeBuffers and releasing a back buffer need an idle queue

	Resize and EndLevelLoad drop what one frame keeps for the next: the eye adaptation's readbacks and the history.

	vid_restart only changes the window (R_SetNewMode( false )) and reaches the context as a Resize; the
	device and every resource but the swap chain buffers and the scene target live on.

	PSOs: a draw's new key compiles its PSO in the frame and goes into the journal. The journal is written
	after each level load and at Shutdown, the library at Shutdown; the next run's CreateProgram makes the
	journal's PSOs of the program (from the library when it has them), so its frames compile none.
*/

#include "d3d12_Buffers.h"
#include "d3d12_Copies.h"
#include "d3d12_Draw.h"
#include "d3d12_Fsr.h"
#include "d3d12_GpuScene.h"
#include "d3d12_Hdr.h"
#include "d3d12_LightClusters.h"
#include "d3d12_SceneDraws.h"
#include "d3d12_Skinning.h"
#include "d3d12_ScreenFog.h"
#include "d3d12_Nrd.h"
#include "d3d12_Programs.h"
#include "d3d12_RayTracing.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_RtHistory.h"
#include "d3d12_RtPasses.h"
#include "d3d12_RtWorld.h"
#include "d3d12_Textures.h"
#include "d3d12_Timers.h"

class idD3D12Context final : public idD3D12Submitter {
public:
	// Builds into a local object and returns it only complete: a failed Init leaves nothing behind.
	[[nodiscard]] static std::expected<std::unique_ptr<idD3D12Context>, idStr> Create( const renderBackendInit_t & init );
	~idD3D12Context(); // WaitIdle (skipped when lost), CollectAll, the last messages
	idD3D12Context( const idD3D12Context & ) = delete;
	idD3D12Context & operator=( const idD3D12Context & ) = delete;

	ID3D12GraphicsCommandList4 & List() override; // a new list gets the heap, the root signature and an empty bound state
	uint64 SubmitChunk() override;				  // flushes the barriers; closes the chunks of the rings
	void WaitFor( uint64 fence ) override;
	void WaitIdle() override;
	uint64 PendingFence() const override { return queue.LastSignaled() + 1; }
	// The list that commands recorded now land in, also before it is opened.
	uint64 ListSerial() const override { return commands.IsOpen() ? commands.Serial() : commands.Serial() + 1; }
	uint64 WaitedFence() const override { return queue.Waited(); }
	void SetUnsignaled( bool on ) override { unsignaled = on; }
	std::span<ID3D12GraphicsCommandList4 * const> OpenParallel( int count, const char * pass ) override;

	void BeginFrame( int width, int height );									   // follows a window resized on its own, starts the frame timer
	void EndFrame();															   // ends the pass, resolves the timers, submits; no wait
	[[nodiscard]] presentResult_t Present( presentMode_t mode );				   // blit, submit, present, wait, retire, latency
	void ReadOutputPixels( int x, int y, int width, int height, byte * rgb );	   // R8: after EndFrame
	void Resize( int width, int height );										   // between frames; 0 x 0 (minimized) is ignored
	void SetSrgb( bool enable );												   // SRGB_OUTPUT: the scene's sRGB view for draws and clears
	void SetGamma( const d3d12GammaRamp_t & ramp );								   // the present blit's LUT; captures stay before it
	[[nodiscard]] outputMode_t SetOutputMode( const outputSettings_t & settings ); // R28, between frames
	[[nodiscard]] outputDisplay_t OutputDisplay() const;
	// The library's CreateProgram, then the PSOs of the program's journal keys.
	[[nodiscard]] programHandle_t CreateProgram( shaderHandle_t vertex, shaderHandle_t fragment, const char * name, programInfo_t & info );
	void EndLevelLoad();					   // prints what the load's PSOs cost, writes the journal
	void ShowImage( textureHandle_t texture ); // r_d3d12ShowImage into the scene, before EndFrame
	// glCopyTexImage2D of a scene box, in a frame; the next draw opens the pass again.
	void CopyOutputToTexture( textureHandle_t texture, int x, int y, int width, int height );
	void CopyDepthToTexture( textureHandle_t texture, int x, int y, int width, int height );
	// R13, in a frame: draws, clears and colour copies go to the HDR scene until its resolve or its end.
	void BeginHdrScene( const postProcessSettings_t & settings );
	// With settings.Taa(), view's TAA first: a scene still in its gamma composite is decoded by its taps; with
	// settings.Fsr() FSR. True when either brought the view to output, larger than viewport (TAAU, FSR's upscale).
	[[nodiscard]] bool ResolveHdrScene( const postProcessSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
		const renderRect_t & output, const hdrExposureStep_t & step );
	void EndHdrScene();
	// The gamma composite of the view inside viewport: to the scene's sRGB encoding or back.
	void SetHdrSceneGamma( bool gamma, const renderRect_t & viewport );
	// R13, in the HDR scene after the lights: the responsive bit of the stencil cleared inside viewport, then the
	// draws with GLS_TAA_RESPONSIVE set it until the resolve, whose TAA reads it.
	void BeginTaaResponsive( const renderRect_t & viewport );
	[[nodiscard]] std::optional<hdrExposure_t> LastHdrExposure() const;
	// R14, in the HDR scene's linear phase: the viewport of the G-buffer cleared, then the draws go there.
	[[nodiscard]] bool BeginGBuffer( const renderRect_t & viewport );
	void EndGBuffer();
	// R29: the draws and clears until EndScenePass, into the phase's colour target, are passes of that name.
	void BeginScenePass( const char * name );
	void EndScenePass();
	// R16, in the HDR scene's linear phase: rect of the light target cleared, then the draws go to the scene and to it.
	[[nodiscard]] bool BeginTracedLights( const renderRect_t & rect );
	void EndTracedLights();
	// After the bracket: the light target's part of viewport of SceneColor taken out of it (r_rtShadows), filtered
	// over view's history when the settings say so (R18).
	void ResolveTracedShadows( const rtShadowSettings_t & settings, const rtView_t & view, const renderRect_t & viewport );
	// After the resolve: one target of the G-buffer over viewport of the output (r_gbufferDebug).
	void DrawGBufferDebug( gbufferDebug_t mode, const renderRect_t & viewport );
	// R15, in a frame: ends the pass; an applied update builds the acceleration structures.
	[[nodiscard]] bool UpdateGpuScene( const gpuSceneUpdate_t & update, gpuSceneStats_t & stats );
	[[nodiscard]] bool SetGpuSceneSpaces( std::span<const gpuSceneSpace_t> spaces );
	// R23: ends the pass; the bracket's targets are bound again by the next draw.
	[[nodiscard]] bool DrawScreenLights( const screenLightSettings_t & settings, const rtView_t & view, const renderRect_t & viewport );
	// R24: ends the pass; the next draw binds the scene again.
	[[nodiscard]] bool DrawScreenFog( const screenFog_t & fog, const rtView_t & view, const renderRect_t & viewport );
	// R26, in a frame before its first draw: ends the pass.
	[[nodiscard]] bool SkinVertices( std::span<const skinJob_t> jobs );
	// R25, between BeginGBuffer and EndGBuffer.
	[[nodiscard]] bool BeginSceneDraws( std::span<const sceneDraw_t> draws, bufferHandle_t vertexBuffer, bufferHandle_t indexBuffer );
	[[nodiscard]] bool DrawSceneDraws( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & dc, int first, int count );
	// R22: ends the pass.
	[[nodiscard]] bool BuildLightClusters( const rtView_t & view, const renderRect_t & viewport );
	void DrawLightClusterDebug( const rtView_t & view, const renderRect_t & viewport );
	// After the resolve: r_rtDebug's rays over viewport of the output, nothing while the last update was refused.
	void DrawRayTracingDebug( rtDebug_t mode, const rtView_t & view, const renderRect_t & viewport );
	// In the HDR scene's linear phase, after the G-buffer: the rays and filters that the Draw of viewport adds.
	void TraceRayTracedReflections( const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport );
	void TraceRayTracedIndirect( const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport );
	// In the HDR scene's linear phase: the reflections over viewport of SceneColor (r_rtReflections), over view's history.
	void DrawRayTracedReflections( const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport );
	// In the HDR scene's linear phase: one bounce of light over viewport of SceneColor (r_rtIndirect), over view's history.
	void DrawRayTracedIndirect( const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport );
	d3d12TextureCheckResult_t CheckTextures(); // d3d12_checkImages: between frames, waits
	void PrintInfo() const;
	// The recorder's pass ended and the graph's passes recorded: a sync point (a submit, a readback, the blit), or the
	// frame's end, which executes the frame (RG3).
	void FlushGraph( bool frameEnd = false );
	void PushGroup( const char * name );	   // r_pix 2, in a frame
	void WriteTimestamp( int set, int index ); // r_pix 1, in a frame
	void PopGroup();
	// The frame before the last Present.
	[[nodiscard]] const d3d12FrameStats_t & LastFrameStats() const { return lastFrame; }

	idD3D12Library library;
	idD3D12Device device;
	idD3D12LiveObjectReport liveObjects;
	idD3D12Queue queue;
	idD3D12Graveyard graveyard;
	idD3D12CommandStream commands;
	idD3D12ParallelLists parallel;	  // RG7
	idD3D12ComputeQueue computeQueue; // RG6
	idD3D12DebugGroups groups;
	idD3D12GpuTimers timers;
	idD3D12PassTimer passTimer;
	idD3D12Barriers barriers;
	idD3D12DescriptorPool srvPool;
	idD3D12DescriptorPool rtvPool;
	idD3D12DescriptorPool dsvPool;
	idD3D12SamplerHeap samplers;
	idD3D12UploadPages constants;
	idD3D12UploadPages staging;
	idD3D12Uploader uploader;
	idD3D12BufferStore buffers;
	idD3D12TextureStore textures;
	idD3D12HlslCompiler hlslCompiler;
	idD3D12ShaderLibrary shaders;
	idD3D12RootSignature rootSignature;
	idD3D12ComputeRootSignature computeRootSignature;
	idD3D12PipelineJournal journal;
	std::optional<idD3D12PipelineLibrary> pipelineLibrary;
	idD3D12PipelineFactory pipelines;
	idD3D12SceneTarget scene;
	std::optional<idD3D12SwapChain> swapChain;
	idD3D12InternalPasses passes;
	idD3D12Readback readback;
	idD3D12ScreenCopies copies;
	idD3D12DrawRecorder recorder;
	idD3D12ResourcePool resourcePool;
	idD3D12RenderGraph graph;
	idD3D12HdrPipeline hdr;
	idD3D12Skinning skinning;
	idD3D12GpuScene gpuScene;
	idD3D12LightClusters lightClusters;
	idD3D12SceneDraws sceneDraws;
	idD3D12ScreenFog screenFog;
	idD3D12RayTracing rayTracing;
	idD3D12LightGrid lightGrid;
	idD3D12IrradianceCache irradianceCache;
	idD3D12IrradianceVolume irradianceVolume;
	idD3D12RtPasses rtPasses;
	idD3D12RtHistory rtHistory;
	idD3D12Nrd nrd;
	idD3D12TaaHistory taaHistory;
	idD3D12Fsr fsr;

private:
	idD3D12Context( idD3D12Library && loadedLibrary, idD3D12Device && createdDevice );
	[[nodiscard]] std::expected<void, idStr> CreateOutput( HWND window, int width, int height );
	// A new scene target of the swap chain's size, and everything that kept frames of the old one forgets them.
	void RecreateScene( bool floatOutput );
	void CreateDefaults();			   // the fallback textures, the internal passes and the default buffers
	void Retire( uint64 waitedFence ); // ring chunks and graves up to an explicitly waited fence
	// The scene, resolved, into the back buffer through the present blit; leaves it in RENDER_TARGET.
	void BlitToBackBuffer( idD3D12SwapChain::backBuffer_t & back );
	// The part of a rectangle of shared code inside the scene; nullopt when nothing of it is.
	[[nodiscard]] std::optional<D3D12_RECT> SceneRect( const renderRect_t & rect ) const;
	void EndFrameStats();								// at Present: the counters of the frame into lastFrame
	void SavePipelines( bool withLibrary );				// the journal when it changed; the library too
	void BindList( ID3D12GraphicsCommandList4 & list ); // the heaps, then the graphics root signature
	// What an entry point records itself: a pass of the frame's graph, executed at once (D3D12_RecordPass).
	void RecordPass( const char * name, d3d12GraphPass_t type, std::span<const d3d12GraphUse_t> uses, std::function<void()> record ) {
		D3D12_RecordPass( &graph, &groups, name, type, uses, std::move( record ) );
	}
	void RecordPass( const char * name, d3d12GraphPass_t type, std::initializer_list<d3d12GraphUse_t> uses, std::function<void()> record ) {
		D3D12_RecordPass( &graph, &groups, name, type, uses, std::move( record ) );
	}
	// A surface of the scene as the recorder's passes import it, so the frame keeps one node of it.
	[[nodiscard]] d3d12GraphResource_t SceneImport( const char * name, idD3D12SceneTarget::surface_t & surface ) {
		return graph.Import( name, { surface.resource.Get(), &surface.state, surface.srv, {}, {}, static_cast<uint32>( scene.Width() ), static_cast<uint32>( scene.Height() ) } );
	}

	d3d12FrameStats_t frame;
	d3d12FrameStats_t lastFrame;
	uint64 shownFence = 0; // the last Present's frame: the next Present waits for it
	HWND outputWindow = nullptr;
	outputSettings_t shown;	   // R28: the last SetOutputMode, with the mode the swap chain took
	bool hdrScene = false;	   // between BeginHdrScene and its resolve or end
	bool graphDumping = false; // r_d3d12GraphDump when the frame began
	bool unsignaled = false;   // RG6: between a fork and its join, SubmitChunk executes with no signal
	// RG7: the chunks of a pass's draws
	idParallelJobList * recordJobs = nullptr;
	float preExposure = 1.0f;
	renderRect_t gammaViewport = {}; // of the last SetHdrSceneGamma
	// the other HDR surface holds the scene as BeginTaaResponsive found it, which TAA's responsive mask weighs the
	// marked draws by; a gamma switch writes it
	bool taaBase = false;
};
