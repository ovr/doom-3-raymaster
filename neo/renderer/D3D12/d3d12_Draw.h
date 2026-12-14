// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include <functional>
#include <span>

#include "d3d12_Buffers.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_Textures.h"

class idD3D12DebugGroups;
class idD3D12Skinning;

/*
	A draw in three steps, so nothing submits once recording has begun:

	  Prepare   the normalized key and its PSO, the heap indices of the slots' views and samplers (the b3
	            root constants): no ring room, no command
	  Reserve   the parms packed into "constants", which add a page rather than wait
	  Record    the barriers of the textures the draw samples, then the PSO, the dynamic state, the root
	            parameters and DrawIndexedInstanced, each sent only when it differs from d3d12BoundState_t

	Prepare and Reserve run when shared code draws: a command_t keeps what Record needs, since the latch and
	drawCall_t::parms change with the next call, and names no handle, so a texture, buffer or program may die before
	the frame records it (RG3). With a render graph (SetGraph) the run of draws and clears between two EndPass calls
	is one of its RASTER passes, named and targeted by the open scene pass (R29), or the phase's colour target outside
	one: the graph transitions and binds them, and the pass records the commands. What the draws read that the frame
	writes or that is out of its read state (the GPU scene's tables, what the rays read, skinned vertices, staged
	buffers, a run's commands, sampled textures) the pass uses, and the graph transitions it. Without a graph a
	command is recorded when it is made, into targets BeginPass binds, after the transitions of its reads.

	A list is submitted before the 65th draw of a frame (the Nth, r_d3d12SubmitDraws N, if fewer), then before
	every N more, so the GPU starts on a frame while the CPU still records it. Without a graph that submit comes
	before Prepare; with one the pass submits where it records that draw, and the frame's graph stays whole (RG3).

	RG7, a graph pass of at least 2 x PARALLEL_COMMANDS commands with jobs (SetJobs) and lists to spare: the
	commands in chunks, each recorded with a bound state of its own, the first into the pass's list, the others at
	once into lists beside it, which its submit executes right after it. A chunk's submit is not made.
*/

struct d3d12DrawStats_t {
	int draws = 0;
	int skipped = 0;		  // program NONE or dead, a dead buffer, a lost device, no scissor left, no tables to draw from
	int unskinned = 0;		  // of them: skinned vertices the frame's skinning lacks (R26)
	int sceneDraws = 0;		  // draws from the GPU scene's tables (R21)
	int indirect = 0;		  // ExecuteIndirect calls for runs of them (R25), counted in draws
	int indirectCommands = 0; // the commands of those runs, culled or not, counted in sceneDraws
	int psoBinds = 0;
	int resourceBinds = 0;	 // b3 root constants set
	int unboundSlots = 0;	 // draws with a sampled slot without a texture of its kind (R11)
	int incompleteBinds = 0; // draws sampling a copy GL sees as incomplete, black (T6)
	int chunkSubmits = 0;	 // lists submitted because they had their draws
	int parallelLists = 0;	 // lists a pass's chunks went to beside its own (RG7)
	int unnamedPasses = 0;	 // graph passes of draws outside a scene pass (R29)
	uint64 parmBytes = 0;	 // taken from "constants"
};

// What one frame cost, Present to Present: r_d3d12Stats sums these.
struct d3d12FrameStats_t {
	d3d12DrawStats_t draw;
	int psoCreated = 0;
	int nearestBiases = 0;	  // draws with the nearest depth bias of a full table
	int submits = 0;		  // ExecuteCommandLists
	int waits = 0;			  // explicit fence waits
	int barriers = 0;		  // transitions that reached a list
	uint64 uploadBytes = 0;	  // copied through staging
	uint64 constantsPeak = 0; // the most of "constants" in use at once
	uint64 stagingPeak = 0;
	int pagesAdded = 0;			// to either, for want of room
	uint64 inPlaceBytes = 0;	// written into FRAME buffers the GPU reads in place
	int samplersMade = 0;		// sampler heap slots written
	int debugGroups = 0;		// pushed
	int timestamps = 0;			// r_pix slots written
	uint64 gpuMicroseconds = 0; // the frame timer: BeginFrame to EndFrame on the GPU
	int colorCopies = 0;		// CopyOutputToTexture
	int depthCopies = 0;		// CopyDepthToTexture
	int copySurfaces = 0;		// copy targets created for a new size
	int graphExecutes = 0;		// of the render graph
	int graphPasses = 0;		// kept
	int graphCulled = 0;
	int graphTransients = 0;
	int graphMerged = 0;
	int graphSplits = 0;	  // transitions begun after a pass, ended before the next use (RG4)
	int graphActivations = 0; // placed resources aliased in (RG5)
	int graphForks = 0;		  // async sections (RG6)
	int graphAsyncPasses = 0; // passes on the compute queue
	// RG7: runs of passes recorded on the job threads, their passes, and the CPU time in the Executes
	int graphRuns = 0;
	int graphRunPasses = 0;
	uint64 graphRecordMicroseconds = 0;
	// RG0: transitions queued, by who asked for them
	d3d12BarrierSources_t transitions = {};
};

// R25: a run of a view's commands (idD3D12SceneDraws) for ExecuteIndirect, and what they use.
struct d3d12SceneRun_t {
	ID3D12CommandSignature * signature = nullptr;
	ID3D12Resource * commands = nullptr;
	d3d12ResourceState_t * state = nullptr;
	uint64 offset = 0; // bytes
	uint32 count = 0;
	std::span<const uint32> materials; // of each command, whose textures are made readable
	std::shared_ptr<const std::vector<uint32>> materialsOwner;
};

// What a scene pass draws into, with the scene's depth.
enum class d3d12PassTarget_t : uint8 {
	COLOR,	 // the phase's: the HDR scene (R13), else the output, in its sRGB view with SRGB_OUTPUT
	GBUFFER, // R14: the G-buffer's targets and the HDR scene sixth
	LIGHTS,	 // R16: the HDR scene and the light target
};

// What the open list has bound. Empty means unknown: a new list and every internal pass clear it.
struct d3d12BoundState_t {
	bool passOpen = false; // scene RTV + DSV set, colour in RENDER_TARGET, depth in DEPTH_WRITE
	std::optional<pipelineKey_t> key;
	std::optional<primitive_t> topology;
	std::optional<std::array<int, 4>> viewport; // x, y, width, height
	std::optional<std::array<int, 4>> scissor;	// left, top, right, bottom inside the scene
	std::optional<uint8> stencilRef;
	std::optional<std::pair<float, float>> depthBounds;			   // (0, 1) is the test off
	std::optional<std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2>> parms; // b0, b1
	std::optional<d3d12DrawResources_t> resources;				   // b3
	std::optional<d3d12TraceResources_t> trace;					   // b4
	std::optional<d3d12VolumeResources_t> volume;				   // b5
	std::optional<std::array<uint64, 2>> vertexBuffer;			   // the view: its address, its size and stride
	std::optional<std::array<uint64, 2>> indexBuffer;			   // its address and size
	bool defaultAttribs = false;								   // slot 1
};

// The latch and the calls of the contract → commands into the open pass.
class idD3D12DrawRecorder {
public:
	idD3D12DrawRecorder( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Barriers & barriers,
		idD3D12SceneTarget & scene, idD3D12InternalPasses & passes, idD3D12PipelineFactory & pipelines,
		idD3D12ShaderLibrary & shaders, idD3D12BufferStore & buffers, idD3D12TextureStore & textures,
		idD3D12UploadPages & constants, idD3D12SamplerHeap & samplers );
	// As glClear: inside the latched scissor, through the latched write masks; a partial colour mask is a pass.
	void Clear( const renderLatch_t & latch, const clearDesc_t & clear );
	// key: idRenderBackend::PipelineKey; the target and the depth bias slot are set here.
	void Draw( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & dc );
	void SkippedDraw() { stats.skipped++; } // R12: program NONE
	// R26: what the draws of LAYOUT_SKINNED_VERT read; without it, or a geometry it lacks, they are skipped.
	void SetSkinning( idD3D12Skinning * source ) { skinning = source; }
	// R25: as Draw of dc, with ExecuteIndirect over run's commands, each of which sets the records of b3 and its
	// draw. False: skipped.
	[[nodiscard]] bool DrawScene( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & dc, const d3d12SceneRun_t & run );
	// GL_FRAMEBUFFER_SRGB: draws and clears write through the scene's sRGB view, which blends in linear space and
	// encodes. Copies, the readback and the blit move the stored bytes as they are. Ends the pass.
	void SetSrgb( bool enable );
	[[nodiscard]] bool Srgb() const { return srgb; }
	// The id of the COLOR target.
	[[nodiscard]] d3d12TargetId_t ColorTarget() const { return hdr ? d3d12TargetId_t::Of( srgb, true ) : scene.OutputId( srgb ); }
	// R13: draws and clears go to the HDR scene, which holds radiance times preExposure. Ends the pass.
	void SetHdr( bool enable, float preExposure );
	[[nodiscard]] bool Hdr() const { return hdr; }
	// The gamma composite: the HDR scene holds its sRGB encoding, colours are not decoded. Ends the pass.
	void SetHdrGamma( bool enable );
	[[nodiscard]] bool HdrGamma() const { return hdr && hdrGamma; }
	// R29: the draws and clears until EndScenePass are passes of that name (a literal) into target; what ends a
	// pass inside it ends that one, and the next draw opens another of the name. Ends the pass; they do not nest.
	void BeginScenePass( const char * name, d3d12PassTarget_t target );
	void EndScenePass();
	[[nodiscard]] d3d12PassTarget_t Target() const { return scenePass ? scenePass->target : d3d12PassTarget_t::COLOR; }
	[[nodiscard]] bool GBuffer() const { return Target() == d3d12PassTarget_t::GBUFFER; } // R14, in the linear phase
	[[nodiscard]] bool Lights() const { return Target() == d3d12PassTarget_t::LIGHTS; }	  // R16, in the linear phase
	// R13: the mask bit is cleared, the draws with GLS_TAA_RESPONSIVE set it; without, they draw as without the bit.
	void SetTaaResponsive( bool enable ) { taaResponsive = enable; }
	[[nodiscard]] bool TaaResponsive() const { return taaResponsive; }
	// What b4 holds for a draw of a program that traces, asked per such draw, which adds what the rays read to reads.
	// Without a source, or while it returns nothing valid, such a draw traces nothing.
	using traceSource_t = std::function<d3d12TraceResources_t( std::vector<d3d12GraphRead_t> & reads )>;
	void SetTraceSource( traceSource_t source ) { traceSource = std::move( source ); }
	// What b5 holds for a volumeLit draw (renderLatch_t::volumeLit, its scale) of a program that reads the volume,
	// which adds the volume to reads; without a source, or while it holds none, b5 names no probes.
	using volumeSource_t = std::function<d3d12VolumeResources_t( float scale, std::vector<d3d12GraphRead_t> & reads )>;
	void SetVolumeSource( volumeSource_t source ) { volumeSource = std::move( source ); }
	// The views of the tables a program that draws from the GPU scene reads (R21), none while they may not be read:
	// such a draw is then skipped. The use adds the reads of a material's textures.
	struct sceneTables_t {
		uint32 spaces = 0;
		uint32 materials = 0;
		std::array<d3d12GraphRead_t, 2> reads = {}; // the tables
	};
	using sceneUse_t = std::function<void( uint32 material, std::vector<d3d12GraphRead_t> & reads )>;
	void SetSceneTables( std::optional<sceneTables_t> tables ) { sceneTables = tables; }
	void SetSceneUse( sceneUse_t use ) { sceneUse = std::move( use ); }
	[[nodiscard]] bool SceneTables() const { return sceneTables.has_value(); }
	// The frame's graph the passes go to, executed when a pass ends; groups name them. nullptr: recorded at once.
	void SetGraph( idD3D12RenderGraph * frameGraph, idD3D12DebugGroups * debugGroups ) {
		graph = frameGraph;
		groups = debugGroups;
	}
	// R10: before a copy, a readback, the blit, an upload, a timestamp or debug group, and in EndFrame; with a graph
	// the pass's commands are recorded here.
	void EndPass();
	void Invalidate();							   // after an internal pass
	void Abandon();								   // Shutdown after an error: the commands no pass took are dropped
	void NewList();								   // the submitter opened a list
	void BeginFrame( int submitDraws );			   // r_d3d12SubmitDraws
	void ForgetBuffer( bufferHandle_t buffer );	   // before it dies: a new one may get its address
	void ForgetProgram( programHandle_t program ); // before it dies: a new one may get its dense index
	[[nodiscard]] d3d12DrawStats_t TakeStats();	   // the frame's, and zero again
	// RG7: the lists a pass's chunks may go to at once, its own one of them (1: no chunks), and what records them
	void SetParallelLists( int lists ) { parallelLists = lists; }
	void SetJobs( d3d12RunJobs_t run ) { runJobs = std::move( run ); }

private:
	struct prepared_t {
		pipelineKey_t key = {};
		ID3D12PipelineState * pso = nullptr;
		d3d12DrawResources_t resources;
		std::array<textureHandle_t, MAX_TEXTURE_SLOTS> textures = {}; // the sampled ones; NONE reads a fallback
		uint32 vertexParmBytes = 0;
		uint32 fragmentParmBytes = 0;
		uint8 stencilRef = 0;
		bool defaultAttribs = false;
	};
	// A draw or a clear as Record needs it, made when shared code calls: the latch and dc.parms change after.
	struct command_t {
		prepared_t prepared;
		drawCall_t dc = {}; // its parms packed into "constants": null
		programHandle_t program = programHandle_t::NONE;
		D3D12_VERTEX_BUFFER_VIEW vertexView = {};
		D3D12_INDEX_BUFFER_VIEW indexView = {};
		std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> parms = {}; // b0, b1: new spans, or what R7 keeps
		std::optional<d3d12DrawResources_t> resources;		 // b3, none for a program that does not read it
		std::array<int, 4> viewport = {};
		std::array<int, 4> scissor = {};
		std::pair<float, float> depthBounds = { 0.0f, 1.0f };
		std::optional<d3d12SceneRun_t> run;
		std::optional<d3d12TraceResources_t> trace;	  // b4 of a program that traces
		float volumeLit = 0.0f;						  // the latch's: what b5 is asked for
		std::optional<d3d12VolumeResources_t> volume; // b5 of a program that reads the volume
		// a clear: of the colour view and of depth and stencil, through the rectangle
		std::optional<D3D12_RECT> clearRect;
		D3D12_CPU_DESCRIPTOR_HANDLE clearRtv = {};
		std::array<float, 4> rgba = {};
		D3D12_CLEAR_FLAGS depthStencil = {};
		uint8 stencilValue = 0;
		bool submitBefore = false; // a chunk: the pass submits the list before it records this one
	};
	// RG7: commands of a pass into a list on a job thread
	struct chunk_t {
		const idD3D12DrawRecorder * recorder = nullptr;
		ID3D12GraphicsCommandList4 * list = nullptr;
		std::span<const command_t> commands;
		d3d12DrawStats_t stats;
	};
	static constexpr size_t PARALLEL_COMMANDS = 128; // the fewest a chunk takes
	friend void D3D12_RecordChunk( void * chunk );

	[[nodiscard]] std::optional<prepared_t> Prepare( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & dc,
		d3d12Program_t & program );
	// The parms of a draw, packed; R7 keeps the ones the draw before took.
	[[nodiscard]] std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> Reserve( const prepared_t & prepared, const renderLatch_t & latch, const drawCall_t & dc,
		const d3d12Program_t & program );
	[[nodiscard]] command_t Command( const prepared_t & prepared, const renderLatch_t & latch, const drawCall_t & dc, const d3d12Program_t & program );
	// What Draw and DrawScene check first; false: the draw is skipped.
	[[nodiscard]] bool Drawable( const renderLatch_t & latch, const d3d12Program_t * program ) const;
	void NextDraw(); // a full chunk is submitted before the draw
	// What the draw reads that the frame writes or that is out of its read state, into the open pass's reads; b4 of
	// a program that traces.
	void Declare( command_t & command, const d3d12Program_t & program );
	void Read( const d3d12GraphRead_t & read ); // one use per resource and pass
	void ReadStaged( bufferHandle_t buffer, d3d12GraphAccess_t access );
	void Emit( const command_t & command ); // into the open pass, or recorded now without a graph
	void Record( ID3D12GraphicsCommandList4 & list, const command_t & command );
	// The draw, its barriers flushed, against cache; only the list, cache and counted change.
	void RecordBound( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache, d3d12DrawStats_t & counted ) const;
	void RecordClear( ID3D12GraphicsCommandList4 & list, const command_t & command );
	void ClearInPass( ID3D12GraphicsCommandList4 & list, const command_t & command ) const;
	// RG7, a graph pass's commands in chunks (see the overview); false: recorded as one.
	[[nodiscard]] bool RecordParallel( idD3D12GraphContext & context, std::span<const command_t> commands );
	void BeginPass( ID3D12GraphicsCommandList4 & list ); // without a graph: the first draw or clear after EndPass
	void AddGraphPass();								 // the open pass's targets and commands into the graph
	// The latched scissor cut to the scene: left, top, right, bottom.
	[[nodiscard]] std::array<int, 4> SceneScissor( const renderLatch_t & latch ) const;
	void BindDynamicState( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache ) const;
	void BindParms( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache ) const;
	void BindResources( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache, d3d12DrawStats_t & counted ) const;
	void BindTrace( ID3D12GraphicsCommandList4 & list, const std::optional<d3d12TraceResources_t> & trace, d3d12BoundState_t & cache ) const;
	void BindVolume( ID3D12GraphicsCommandList4 & list, const std::optional<d3d12VolumeResources_t> & volume, d3d12BoundState_t & cache ) const;
	void BindGeometry( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache ) const;
	[[nodiscard]] int ChunkLimit() const; // the draws the open list takes before it is submitted

	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12Barriers & barriers;
	idD3D12SceneTarget & scene;
	idD3D12InternalPasses & passes;
	idD3D12PipelineFactory & pipelines;
	idD3D12ShaderLibrary & shaders;
	idD3D12BufferStore & buffers;
	idD3D12TextureStore & textures;
	idD3D12UploadPages & constants;
	idD3D12SamplerHeap & samplers;
	traceSource_t traceSource;
	volumeSource_t volumeSource;
	idD3D12Skinning * skinning = nullptr;
	std::optional<sceneTables_t> sceneTables;
	sceneUse_t sceneUse;
	idD3D12RenderGraph * graph = nullptr;
	idD3D12DebugGroups * groups = nullptr;
	struct scenePass_t {
		const char * name = nullptr;
		d3d12PassTarget_t target = d3d12PassTarget_t::COLOR;
	};
	std::optional<scenePass_t> scenePass;
	const char * lastPassName = "the frame's start"; // of the last graph pass, for the report of an unnamed one
	bool unnamedReported = false;
	std::vector<command_t> pending;				// of the open pass, with a graph
	std::vector<d3d12GraphRead_t> pendingReads; // of the open pass; without a graph, of the command made
	std::vector<d3d12GraphRead_t> traceReads;	// what the trace source or the scene use added for a draw
	// what the last draw's parms went to, for R7: reset where the bound ones were before commands
	std::optional<std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2>> declaredParms;
	programHandle_t declaredParmsProgram = programHandle_t::NONE;
	d3d12BoundState_t bound;
	d3d12DrawStats_t stats;
	int drawsInList = 0;
	bool firstChunk = true; // the frame has not submitted a full list yet
	int chunkDraws = 0;		// r_d3d12SubmitDraws; 0: no chunks
	bool chunkDue = false;	// the next command of a graph pass submits the list first
	int parallelLists = 1;	// RG7
	d3d12RunJobs_t runJobs;
	bool srgb = false;
	bool hdr = false;
	bool hdrGamma = false;
	bool taaResponsive = false;
	float preExposure = 1.0f;
};
