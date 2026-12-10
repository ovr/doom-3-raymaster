// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The frame's render graph. Passes declare what they read and write; the graph culls the passes nothing needs,
	takes transient resources from the pool for the passes that use them and transitions every subresource before
	the pass that needs it.

	  BeginFrame          the options: immediate (each pass recorded as it is added, for debugging), dump, flushPoints,
	                      poison
	  Create / Import     a transient resource (pooled by its description) / one the frame owns (SceneColor, the
	                      output); an import of a resource the frame has imported gives its node
	  AddPass             name, type, uses (resource, access, mip) or declared targets, the recording
	  Execute             a batch: cull → lifetimes → per kept pass: acquire (alias in), barriers, debug group, record,
	                      release; the frame's end executes the frame (RG3), a sync point before it what is pending
	  FlushPoint          an entry point's end: Execute outside a frame or with flushPoints, else nothing
	  Retire / Moved      the owner destroys or replaces a resource / moves its state while passes name it
	  Keep / Adopt        a transient a later frame reads (a history) stays acquired after the frame / its node there
	  EndFrame            what is acquired back to the pool; the frame's nodes and handles are gone

	A batch inside a frame before its end keeps the transients it acquired, and their writers, to the frame's end: a
	later batch may read them.

	A pass is kept when it writes an imported or a kept resource, or something a kept pass after it reads (a UAV
	counts as read and written). A transient lives from the first to the last kept pass that uses it, and its contents
	are undefined until a pass writes them: after that the pool may give the same resource to another one. An adopted
	one is acquired from the start with what the frame that kept it wrote.

	An acceleration structure never leaves RAYTRACING_ACCELERATION_STRUCTURE: an AS_READ or AS_WRITE after an
	AS_WRITE of it, and an AS_WRITE after an AS_READ, get a UAV barrier instead; an imported one the graph wrote
	last gets one at the end, so a later graph of the same list reads it built. DEPTH_READ: a depth as depth
	and SRV; DEPTH_WRITE: as the depth a raster pass tests and writes.

	A raster pass may declare its targets (d3d12GraphTargets_t): the graph binds them with the depth before the
	pass records, and clears those whose load is CLEAR. A target the pass loads counts as read, so its writers stay.
	The draw recorder's clears and draws up to its EndPass are one raster pass, named and targeted by the scene pass (R29).
	A raster pass after one with the same targets, all loaded, in the same list keeps them bound (merged).
	A resource whose next kept use wants another state, with kept passes between, begins that transition after
	the pass before them and ends it at the use (a split, RG4). With resource heap tier 2 the transients are placed
	in heaps and share memory when their lifetimes do not overlap (RG5): one taken where another was is aliased in
	before its first pass, and its contents are undefined.

	Async compute (RG6, frameOptions_t::asyncCompute with a compute queue): the kept ASYNC_COMPUTE passes of a batch go
	to the compute queue, and the direct passes that neither depends on run beside them (concurrent). Two passes
	depend on each other when they share a resource that one of them writes, or a depth. What an async pass depends
	on, with what that depends on, is before the fork; what depends on an async pass, and what depends on that, is
	after the join, with any async pass that depends on it. Each part keeps the batch's order. A pass with no uses,
	or one that takes a texture out of the state passes sample it in unnamed (the texture store's), is a fence: the
	passes added before it record before it, those after it after.

	  before the fork     the direct passes the async ones need (hoisted: those after the first async pass), the
	                      async transients acquired, every resource an async pass uses in a state the compute queue
	                      may use (read by both queues: in all their read states, which neither changes)
	  fork                the direct list goes out with a signal; the compute list waits for it on the GPU
	  async / concurrent  the compute list records the async passes; the direct lists after it go unsignaled
	  join                the direct queue waits for the compute list; the async transients go back to the pool

	The markers are recorded with the passes before the fork and after the join, each after the passes added before
	it: a group or a pair of timestamps around hoisted, async or concurrent passes holds none of them.

	A pass may record into lists beside its own on other threads (ParallelLists, RG7): they are bound as its list
	is, with its targets, and its next submit executes them right after it, in order, in the same call.

	RG7, whole passes (frameOptions_t::passLists, SetJobs): kept parallel passes (idD3D12ParallelPasses) in a row with
	no marker between them, at least RUN_PASSES a list, go to segments recorded at once on the job threads, the first
	into the open list, the others into lists beside it; a submit right after the run executes them in order. Their
	acquires, barriers and releases are made first, in order, and captured; each pass replays its own before it
	records. Splits end before a run and none begins in it. Not with poison, the pass timer, an open group or async.
*/

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_Pipelines.h"
#include "d3d12_Timers.h"

// RG7: a job runs run( data ).
struct d3d12Job_t {
	void ( *run )( void * ) = nullptr;
	void * data = nullptr;
};
// Runs jobs[0] on the calling thread and the others beside it; returns when all are done.
using d3d12RunJobs_t = std::function<void( std::span<const d3d12Job_t> jobs )>;

// A transient resource as the pool keys it: graph resources of equal descriptions may get the same one.
struct d3d12PoolDesc_t {
	// ACCELERATION_STRUCTURE: a buffer for a build's result, with an acceleration structure SRV and no other view
	enum class kind_t : uint8 {
		TEXTURE_2D,
		TEXTURE_3D,
		BUFFER,
		ACCELERATION_STRUCTURE
	};
	kind_t kind = kind_t::TEXTURE_2D;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // a buffer: UNKNOWN, raw views of 32-bit words
	uint32 width = 1;						  // a buffer: its bytes, a multiple of 4 (of 256 for a structure)
	uint32 height = 1;
	uint16 depth = 1; // TEXTURE_3D
	uint16 mips = 1;
	bool renderTarget = false; // TEXTURE_2D only
	bool unorderedAccess = false;
	bool depthStencil = false; // TEXTURE_2D of DXGI_FORMAT_R24G8_TYPELESS, one mip: a DSV, its read-only twin, depth and stencil SRVs
	constexpr bool operator==( const d3d12PoolDesc_t & ) const = default;
	[[nodiscard]] constexpr uint32 MipWidth( int mip ) const { return std::max( 1u, width >> mip ); }
	[[nodiscard]] constexpr uint32 MipHeight( int mip ) const { return std::max( 1u, height >> mip ); }
};

struct d3d12PooledResource_t {
	d3d12PoolDesc_t desc;
	idStr name;
	idComPtr<ID3D12Resource> resource;
	std::vector<d3d12ResourceState_t> states; // one per mip; one for a buffer
	d3d12Descriptor_t srv;					  // every mip; a buffer: raw
	std::vector<d3d12Descriptor_t> mipSrvs;	  // one mip each, with more than one mip
	std::vector<d3d12Descriptor_t> uavs;	  // per mip, unorderedAccess
	std::vector<d3d12Descriptor_t> rtvs;	  // per mip, renderTarget
	d3d12Descriptor_t dsv, dsvReadOnly;		  // depthStencil
	d3d12Descriptor_t stencilSrv;			  // depthStencil
	uint64 bytes = 0;						  // placed: its range in the heap
	uint64 lastUsed = 0;					  // the pool's frame of the last Release
	bool inUse = false;
	// RG5, placed: its heap, offset and the serial its memory knows it by. At Acquire: whether the range held another
	// resource since its last use (activate), and those of them still pooled (aliasedFrom)
	ID3D12Heap * heap = nullptr;
	uint64 offset = 0;
	uint64 serial = 0;
	bool activate = false;
	std::vector<d3d12PooledResource_t *> aliasedFrom;
	// The barrier subresource of a mip: the whole resource when it has one mip.
	[[nodiscard]] UINT Subresource( int mip ) const { return ( states.size() == 1 ) ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : static_cast<UINT>( mip ); }
};

// Transients kept between frames: placed by lifetime in shared heaps (RG5, device.GraphAliasing), else committed and
// reused by description; one no graph took for UNUSED_FRAMES frames goes through the graveyard. How the heaps are
// sized and consolidated: docs/d3d12.md.
class idD3D12ResourcePool {
public:
	static constexpr uint64 UNUSED_FRAMES = 30;
	static constexpr uint64 HEAP_BYTES = 32ull << 20;

	// dsvPool: nullptr when no description asks for depthStencil.
	idD3D12ResourcePool( const idD3D12Device & device, idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool,
		idD3D12DescriptorPool & rtvPool, idD3D12DescriptorPool * dsvPool = nullptr );
	~idD3D12ResourcePool() { FreeAll(); }
	idD3D12ResourcePool( const idD3D12ResourcePool & ) = delete;
	idD3D12ResourcePool & operator=( const idD3D12ResourcePool & ) = delete;

	// A free resource of the description, else a new one; nullptr only on a lost device.
	[[nodiscard]] d3d12PooledResource_t * Acquire( const d3d12PoolDesc_t & desc, const char * name );
	void Release( d3d12PooledResource_t & pooled );
	void EndFrame(); // Present: frees the resources unused for UNUSED_FRAMES frames
	void FreeAll();	 // none may be in use
	[[nodiscard]] int Num() const { return static_cast<int>( entries.size() ); }
	[[nodiscard]] uint64 Bytes() const { return bytes; } // the committed resources and the heaps
	[[nodiscard]] int CreatedThisFrame() const { return created; }
	[[nodiscard]] bool Placed() const { return placed; }
	[[nodiscard]] bool ByKind() const { return byKind; }
	[[nodiscard]] int Heaps() const { return static_cast<int>( heaps.size() ); }
	[[nodiscard]] uint64 HeapBytes() const;
	[[nodiscard]] uint64 PeakPlacedBytes() const; // the most placed at once in the last frame, per kind summed
	[[nodiscard]] int Consolidations() const { return consolidations; }
	[[nodiscard]] const d3d12PooledResource_t * Find( const ID3D12Resource * resource ) const;
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Dsv( d3d12Descriptor_t slot ) const { return dsvPool->Cpu( slot ); }

private:
	struct occupant_t {
		uint64 offset;
		uint64 end;
		uint64 serial;					  // 0: a resource freed since
		d3d12PooledResource_t * resource; // nullptr then
	};
	// What a heap may hold: all of them, or one kind (resource heap tier 1, device.HeapsByKind)
	enum class heapKind_t : uint8 {
		ANY,
		TARGETS, // render targets and depths
		TEXTURES,
		BUFFERS,
		COUNT
	};
	struct heap_t {
		idComPtr<ID3D12Heap> heap;
		uint64 size = 0;
		heapKind_t kind = heapKind_t::ANY;
		bool retiring = false;						  // consolidated while a history held a range: nothing more is placed in it
		std::vector<std::pair<uint64, uint64>> taken; // offset and end of the resources placed in it now, by offset
		std::vector<occupant_t> occupants;			  // the resource each range held last, by offset
		uint64 lastUsed = 0;
	};
	// The heaps of one kind: their memory, what is placed in them, and how they were consolidated.
	struct kindBytes_t {
		uint64 heaps = 0;
		uint64 placed = 0;		 // placed now
		uint64 peak = 0;		 // since EndFrame
		uint64 lastPeak = 0;	 // in the last frame
		uint64 nextHeap = 0;	 // after the heaps were given up: the size of the next one
		uint64 consolidated = 0; // the size it had, HEAP_BYTES at least
	};
	[[nodiscard]] heapKind_t KindOf( const d3d12PoolDesc_t & desc ) const;
	[[nodiscard]] d3d12PooledResource_t * AcquireCommitted( const d3d12PoolDesc_t & desc );
	[[nodiscard]] d3d12PooledResource_t * AcquirePlaced( const d3d12PoolDesc_t & desc );
	[[nodiscard]] D3D12_RESOURCE_ALLOCATION_INFO AllocationInfo( const d3d12PoolDesc_t & desc );
	[[nodiscard]] heap_t * AddHeap( uint64 size, heapKind_t kind );
	void Consolidate( heapKind_t kind );
	[[nodiscard]] heap_t & HeapOf( const d3d12PooledResource_t & pooled );
	[[nodiscard]] static std::optional<uint64> Fit( const heap_t & heap, const D3D12_RESOURCE_ALLOCATION_INFO & info );
	static void Occupy( heap_t & heap, d3d12PooledResource_t & pooled );
	[[nodiscard]] std::unique_ptr<d3d12PooledResource_t> Create( const d3d12PoolDesc_t & desc, heap_t * heap = nullptr, uint64 offset = 0 );
	void CreateViews( d3d12PooledResource_t & pooled );
	void Free( d3d12PooledResource_t & pooled );

	const idD3D12Device & device;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	idD3D12DescriptorPool & rtvPool;
	idD3D12DescriptorPool * dsvPool;
	std::vector<std::unique_ptr<d3d12PooledResource_t>> entries; // pointers stay valid while the graph holds them
	std::vector<std::unique_ptr<heap_t>> heaps;
	std::vector<std::pair<d3d12PoolDesc_t, D3D12_RESOURCE_ALLOCATION_INFO>> infos;
	uint64 frame = 1;
	uint64 bytes = 0;
	std::array<kindBytes_t, static_cast<size_t>( heapKind_t::COUNT )> kinds;
	uint64 nextSerial = 1;
	int created = 0;
	int consolidations = 0;
	bool placed = false;
	bool byKind = false;
};

// A resource of one graph build, valid until Execute returns.
struct d3d12GraphResource_t {
	uint32 index = UINT32_MAX; // a frame's graph keeps every batch's nodes
	[[nodiscard]] constexpr bool IsValid() const { return index != UINT32_MAX; }
	constexpr bool operator==( const d3d12GraphResource_t & ) const = default;
};

class idD3D12RenderGraph;

// RG5: a transient a later frame reads (a history). Between graphs it stays acquired here; while a graph holds it, a
// node of that graph's frame stands for it. Its owner keeps the address stable.
struct d3d12KeptResource_t {
	d3d12PooledResource_t * pooled = nullptr; // between graphs
	idD3D12RenderGraph * graph = nullptr;	  // the last one that held it
	d3d12GraphResource_t node;				  // there, in generation
	uint64 generation = 0;
	// Back to the pool: now, or at the last use of the node that holds it.
	void Drop();
};

// AS_READ: a ray query, or a TLAS build over this BLAS. AS_WRITE: the destination of a build. VERTEX, INDEX and
// INDIRECT: a draw's buffers, which shaders may read as SRVs too (not INDIRECT).
enum class d3d12GraphAccess_t : uint8 {
	SRV,
	UAV,
	RTV,
	COPY_SOURCE,
	COPY_DEST,
	AS_READ,
	AS_WRITE,
	DEPTH_READ,
	DEPTH_WRITE,
	VERTEX,
	INDEX,
	INDIRECT
};

[[nodiscard]] constexpr D3D12_RESOURCE_STATES D3D12_GraphState( d3d12GraphAccess_t access ) {
	switch ( access ) {
		case d3d12GraphAccess_t::SRV:		  return D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
		case d3d12GraphAccess_t::UAV:		  return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		case d3d12GraphAccess_t::RTV:		  return D3D12_RESOURCE_STATE_RENDER_TARGET;
		case d3d12GraphAccess_t::COPY_SOURCE: return D3D12_RESOURCE_STATE_COPY_SOURCE;
		case d3d12GraphAccess_t::COPY_DEST:	  return D3D12_RESOURCE_STATE_COPY_DEST;
		case d3d12GraphAccess_t::DEPTH_READ:  return D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
		case d3d12GraphAccess_t::DEPTH_WRITE: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
		case d3d12GraphAccess_t::VERTEX:	  return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
		case d3d12GraphAccess_t::INDEX:		  return D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
		case d3d12GraphAccess_t::INDIRECT:	  return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
		default:							  return D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
	}
}
// ASYNC_COMPUTE: a compute pass the compute queue may run beside the direct one (RG6); COMPUTE when it does not.
enum class d3d12GraphPass_t : uint8 {
	RASTER,
	COMPUTE,
	COPY,
	AS_BUILD,
	ASYNC_COMPUTE
};

struct d3d12GraphUse_t {
	static constexpr uint16 ALL_MIPS = UINT16_MAX;
	d3d12GraphResource_t resource;
	d3d12GraphAccess_t access = d3d12GraphAccess_t::SRV;
	uint16 mip = ALL_MIPS;
	bool loads = false; // an RTV or DEPTH_WRITE that keeps what is there (blends, tests): a read as well
};

// A resource the frame owns: the graph transitions it through its state, the views stay the owner's.
struct d3d12GraphImport_t {
	ID3D12Resource * resource = nullptr;
	d3d12ResourceState_t * state = nullptr; // of the whole resource; a structure's is RAYTRACING_ACCELERATION_STRUCTURE
	d3d12Descriptor_t srv;					// a depth's: of the depth plane
	d3d12Descriptor_t uav;
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
	uint32 width = 0;
	uint32 height = 0;
	D3D12_CPU_DESCRIPTOR_HANDLE rtvSrgb = {}; // the sRGB view, for a target declared srgb
	D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
	D3D12_CPU_DESCRIPTOR_HANDLE dsvReadOnly = {}; // READ_ONLY_DEPTH | READ_ONLY_STENCIL, for a depth declared read
	d3d12Descriptor_t stencilSrv;
};

// A resource the frame writes that a pass's draws read: the pass imports it and uses it so (the draw recorder).
struct d3d12GraphRead_t {
	const char * name = nullptr; // a literal
	d3d12GraphImport_t import;
	d3d12GraphAccess_t access = d3d12GraphAccess_t::SRV;
};

// What a raster pass does with a declared target before it records. DONT_CARE: the pass writes all of it.
enum class d3d12GraphLoad_t : uint8 {
	LOAD,
	CLEAR,
	DONT_CARE
};

struct d3d12GraphTarget_t {
	d3d12GraphResource_t resource;
	uint16 mip = 0;
	bool srgb = false; // the import's rtvSrgb
	d3d12GraphLoad_t load = d3d12GraphLoad_t::LOAD;
	std::array<float, 4> clear = {};
};

// write: DEPTH_WRITE; else DEPTH_READ with the read-only DSV, so the pass may also sample it.
struct d3d12GraphDepthTarget_t {
	d3d12GraphResource_t resource; // invalid: none
	bool write = true;
	d3d12GraphLoad_t load = d3d12GraphLoad_t::LOAD;
	float depth = 1.0f;
	uint8 stencil = 0;
};

struct d3d12GraphTargets_t {
	static constexpr int MAX_COLOR = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
	std::array<d3d12GraphTarget_t, MAX_COLOR> color = {};
	uint8 numColor = 0;
	d3d12GraphDepthTarget_t depth;
};

// What a pass records with. A resource must be one of the pass's uses; Parms comes before anything is recorded.
class idD3D12GraphContext {
public:
	[[nodiscard]] ID3D12GraphicsCommandList4 & List();
	[[nodiscard]] ID3D12Resource & Resource( d3d12GraphResource_t resource ) const;
	[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS Address( d3d12GraphResource_t resource ) const { return Resource( resource ).GetGPUVirtualAddress(); }
	// Heap indices for ResourceDescriptorHeap; Srv also of an AS_READ or a DEPTH_READ use, StencilSrv of a DEPTH_READ one.
	[[nodiscard]] uint32 Srv( d3d12GraphResource_t resource, uint16 mip = d3d12GraphUse_t::ALL_MIPS ) const;
	[[nodiscard]] uint32 StencilSrv( d3d12GraphResource_t resource ) const;
	[[nodiscard]] uint32 Uav( d3d12GraphResource_t resource, uint16 mip = 0 ) const;
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Rtv( d3d12GraphResource_t resource, uint16 mip = 0 ) const;
	[[nodiscard]] uint32 Width( d3d12GraphResource_t resource, uint16 mip = 0 ) const;
	[[nodiscard]] uint32 Height( d3d12GraphResource_t resource, uint16 mip = 0 ) const;
	// An import's state as the graph tracks it, for a pass that transitions it itself after its work.
	[[nodiscard]] d3d12ResourceState_t & State( d3d12GraphResource_t resource ) const;
	// 256-aligned parms in "constants", which add a page rather than wait.
	[[nodiscard]] d3d12UploadSpan_t Parms( std::span<const byte> bytes );
	template<typename T>
	[[nodiscard]] d3d12UploadSpan_t Parms( const T & value ) {
		static_assert( std::is_trivially_copyable_v<T> );
		return Parms( std::span( reinterpret_cast<const byte *>( &value ), sizeof( T ) ) );
	}
	// Groups enough for the threads; parms nullptr: no b0. constants: at most d3d12ComputeConstants_t::COUNT at b1.
	void Dispatch( const d3d12ComputePipeline_t & pipeline, const d3d12UploadSpan_t * parms, uint32 threadsX,
		uint32 threadsY = 1, uint32 threadsZ = 1, std::span<const uint32> constants = {} );
	// The internal triangle over viewport (texture rows as the memory holds them) of target's mip, parms at b1.
	// The pso has the graphics root signature, which every list of the backend has set.
	void Draw( ID3D12PipelineState & pso, d3d12GraphResource_t target, uint16 mip, const renderRect_t & viewport,
		const d3d12UploadSpan_t & parms );
	// The same into several targets at once, SV_Target0 the first.
	void Draw( ID3D12PipelineState & pso, std::span<const d3d12GraphResource_t> targets, uint16 mip, const renderRect_t & viewport,
		const d3d12UploadSpan_t & parms );
	// The same into the targets the pass declared, which the graph has bound.
	void Draw( ID3D12PipelineState & pso, const renderRect_t & viewport, const d3d12UploadSpan_t & parms );
	// Between two dispatches of one pass that write and then read the same UAV.
	void UavBarrier( d3d12GraphResource_t resource );
	// Groups of compiled shaders that bind registers (NRD's) under a root signature of their own: parms the root
	// CBV of parameter 0, table that of parameter 1. The next Dispatch sets the compute root signature again.
	void DispatchTable( ID3D12RootSignature & root, ID3D12PipelineState & pso, const d3d12UploadSpan_t * parms,
		D3D12_GPU_DESCRIPTOR_HANDLE table, uint32 groupsX, uint32 groupsY );
	// A library that records into the list itself, with heaps and root signatures of its own (FidelityFX): the
	// barriers are flushed before it; after it the list has the graph's bindings again (SetListBindings), and the
	// next Dispatch sets the compute root signature. With enhanced barriers the pass's uses go to COMMON first.
	void External( const std::function<void( ID3D12GraphicsCommandList4 & )> & record );
	// Submits the list in the middle of the pass (a chunk of draws, RG3); the next list starts as the pass did: its
	// uses transitioned, its targets bound and not cleared again.
	void SubmitList();
	// RG7: count lists to record the pass's commands into beside its own, on other threads, each with the list
	// bindings, the open groups and the pass's targets; SubmitList executes them right after its list. The barriers
	// are flushed first. None on the compute queue or where the submitter has none: the pass records as one.
	[[nodiscard]] std::span<ID3D12GraphicsCommandList4 * const> ParallelLists( int count );

private:
	friend class idD3D12RenderGraph;
	static constexpr uint64 SEGMENT_SERIAL = UINT64_MAX; // a segment's list, for computeRootList
	explicit idD3D12GraphContext( idD3D12RenderGraph & owner, ID3D12GraphicsCommandList4 * list = nullptr ) : graph( owner ), segment( list ) {}
	void CheckUse( d3d12GraphResource_t resource, std::initializer_list<d3d12GraphAccess_t> accesses ) const;
	void DrawTriangle( ID3D12PipelineState & pso, const renderRect_t & viewport, const d3d12UploadSpan_t & parms );
	void Flush(); // the graph's barriers; a segment's were replayed before its pass
	[[nodiscard]] uint64 Serial() const;

	idD3D12RenderGraph & graph;
	ID3D12GraphicsCommandList4 * segment = nullptr; // RG7: the list of a run's segment, recorded on a job thread
	int pass = -1;
	int uavBarriers = 0;		// a segment's, for the stats
	uint64 computeRootList = 0; // the list serial the compute root signature was set in
};

class idD3D12RenderGraph {
public:
	struct stats_t {
		int passes = 0; // kept
		int culled = 0;
		int transients = 0;
		int barriers = 0;	 // transitions and UAV barriers asked for
		int clears = 0;		 // of declared targets
		int executes = 0;	 // of a frame's stats
		int merged = 0;		 // raster passes that kept the targets the one before them bound
		int splits = 0;		 // transitions begun after a pass, ended at the next use of the resource (RG4)
		int activations = 0; // placed resources aliased in (RG5)
		int forks = 0;		 // async sections (RG6)
		int asyncPasses = 0; // passes recorded on the compute queue
		int concurrent = 0;	 // direct passes between a fork and its join
		// RG7: runs recorded on the job threads, their passes, and the CPU time in Execute, of a frame's stats
		int runs = 0;
		int runPasses = 0;
		uint64 recordMicroseconds = 0;
	};

	idD3D12RenderGraph( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Barriers & barriers,
		idD3D12ResourcePool & pool, idD3D12DescriptorPool & srvPool, idD3D12DescriptorPool & rtvPool,
		idD3D12UploadPages & constants, const idD3D12ComputeRootSignature & computeRoot );
	idD3D12RenderGraph( const idD3D12RenderGraph & ) = delete;
	idD3D12RenderGraph & operator=( const idD3D12RenderGraph & ) = delete;

	struct frameOptions_t {
		bool immediate = false;				   // each pass recorded as it is added, none culled; transients kept to the Execute
		bool dump = false;					   // the frame's batches into FrameDump at EndFrame
		idD3D12DebugGroups * groups = nullptr; // the passes' groups, while one is open (r_pix)
		bool flushPoints = true;			   // FlushPoint executes: each entry point's passes at its end
		bool poison = false;				   // a target or depth taken from the pool is filled with garbage (RG5)
		bool asyncCompute = false;			   // RG6: ASYNC_COMPUTE passes on the compute queue (SetComputeQueue)
		int passLists = 1;					   // RG7: lists a run of parallel passes records into at once; 1: none
	};

	// Without it a graph runs with the default options. With no pass waiting for an Execute.
	void BeginFrame( const frameOptions_t & options );
	// Every held resource back to the pool: the frame's handles are gone.
	void EndFrame();
	// Shutdown after an error: the passes that wait are dropped unrecorded, one that was recording too.
	void Abandon();
	// Names are literals: the graph keeps the pointers.
	[[nodiscard]] d3d12GraphResource_t Create( const char * name, const d3d12PoolDesc_t & desc );
	// The frame's node of the resource when the latest one has the same state, size and no other view; else a new one.
	[[nodiscard]] d3d12GraphResource_t Import( const char * name, const d3d12GraphImport_t & import );
	// RG5: the transient stays acquired after its last use, into kept; what kept held goes back to the pool (a node
	// that holds it, at its last use).
	void Keep( d3d12GraphResource_t resource, d3d12KeptResource_t & kept );
	// A transient of what kept holds, as the frame that kept it wrote it: the node that holds it in this frame, else a
	// new one; invalid when it holds nothing. It goes back to the pool at its last use unless kept again.
	[[nodiscard]] d3d12GraphResource_t Adopt( const char * name, d3d12KeptResource_t & kept );
	// Not yet back in the pool: a node of this frame a later pass may use.
	[[nodiscard]] bool Live( d3d12GraphResource_t resource ) const { return resource.index < resources.size() && !resources[resource.index].released; }
	void AddPass( const char * name, d3d12GraphPass_t type, std::span<const d3d12GraphUse_t> uses,
		std::function<void( idD3D12GraphContext & )> record, bool neverCull = false );
	void AddPass( const char * name, d3d12GraphPass_t type, std::initializer_list<d3d12GraphUse_t> passUses,
		std::function<void( idD3D12GraphContext & )> record, bool neverCull = false ) {
		AddPass( name, type, std::span( passUses.begin(), passUses.size() ), std::move( record ), neverCull );
	}
	// A RASTER pass into declared targets, which become its RTV and depth uses; uses: what else it reads or writes.
	void AddPass( const char * name, const d3d12GraphTargets_t & targets, std::span<const d3d12GraphUse_t> uses,
		std::function<void( idD3D12GraphContext & )> record, bool neverCull = false );
	void AddPass( const char * name, const d3d12GraphTargets_t & declared, std::initializer_list<d3d12GraphUse_t> passUses,
		std::function<void( idD3D12GraphContext & )> record, bool neverCull = false ) {
		AddPass( name, declared, std::span( passUses.begin(), passUses.size() ), std::move( record ), neverCull );
	}
	// Records the kept passes added since the last one into the open list. Imports stay in their last state. A
	// transient goes back to the pool after its last use here, and its handle is gone; with later, inside a frame (a
	// sync point: a batch of the frame follows) it and its writers stay to EndFrame. groups: a debug group per pass
	// recorded inside an open one (r_pix 2); nullptr takes the frame's.
	void Execute( idD3D12DebugGroups * groups = nullptr, bool later = false );
	// The end of an entry point: Execute outside a frame or with flushPoints, else nothing, and the frame's passes
	// wait for its end, or a sync point before it (a submit, a readback), which executes them (RG3).
	void FlushPoint( idD3D12DebugGroups * groups = nullptr );
	[[nodiscard]] bool Pending() const { return !passes.empty(); } // passes added that no Execute has taken
	// A resource dies while passes added before may name it: their nodes take a copy of its state, which the graph
	// keeps to EndFrame (RG3). The graveyard calls it; an owner that moves or resets the state first, before.
	void Retire( const ID3D12Pageable & object );
	// After the owner moved the resource's state to another place (a surface swap): the nodes that name it follow.
	void Moved( const ID3D12Resource & resource, d3d12ResourceState_t & state );
	// Whether a node of the frame imports resource: a pass added before writes or reads it.
	[[nodiscard]] bool Names( const ID3D12Resource & resource ) const { return latestImport.contains( &resource ); }
	// What goes into the list between passes, in their order: a debug group's begin or end, a timestamp. At once
	// when no pass waits for an Execute (or immediate), else after the passes added before it, culled or not.
	void AddMarker( std::function<void()> record );
	[[nodiscard]] int Batch() const { return batch; }			   // the batch passes added now go to
	[[nodiscard]] uint64 Generation() const { return generation; } // a frame's: a handle of another is gone
	// The last pass of this batch that writes the resource (or an import of the same one), -1 for none.
	[[nodiscard]] int LastWrite( d3d12GraphResource_t resource ) const;
	[[nodiscard]] bool Recording() const { return context.pass >= 0 || forking; } // a pass records: what it calls writes the list
	// RG6: the queue for ASYNC_COMPUTE passes; nullptr (the default) runs them on the direct queue.
	void SetComputeQueue( idD3D12ComputeQueue * queue ) { computeQueue = queue; }
	// Whether this frame's ASYNC_COMPUTE passes may go to the compute queue: not immediate, not timed (r_pix 4).
	[[nodiscard]] bool AsyncCompute() const;
	[[nodiscard]] const stats_t & LastStats() const { return lastStats; }
	[[nodiscard]] stats_t TakeFrameStats() { return std::exchange( frameStats, {} ); } // the Executes since the last take
	// JSON of the last frame begun with dump: its batches (passes, uses, lifetimes) and nodes.
	[[nodiscard]] const idStr & FrameDump() const { return frameDump; }
	// r_pix 4: every kept pass is timed, with the barriers before it; nullptr for none.
	void SetPassTimer( idD3D12PassTimer * timer ) { passTimer = timer; }
	// What every list of the submitter starts with (the heaps, the graphics root signature), set again after External.
	void SetListBindings( std::function<void( ID3D12GraphicsCommandList4 & )> bind ) { listBindings = std::move( bind ); }
	// RG7: what records a run's segments; nullptr: the runs record as other passes do.
	void SetJobs( d3d12RunJobs_t run ) { runJobs = std::move( run ); }

private:
	friend class idD3D12GraphContext;
	friend class idD3D12ParallelPasses;
	friend struct d3d12KeptResource_t;
	friend void D3D12_RecordGraphSegment( void * data );
	struct resource_t {
		const char * name = nullptr;
		d3d12PoolDesc_t desc;
		d3d12GraphImport_t import;
		bool imported = false;
		d3d12PooledResource_t * pooled = nullptr; // in Execute, from its first to its last kept pass
		int first = -1;							  // kept passes of the batch
		int last = -1;
		std::optional<d3d12GraphAccess_t> lastStructureAccess; // AS_READ or AS_WRITE, in Execute
		bool released = false;								   // a transient back in the pool: no pass may use it again
		d3d12KeptResource_t * keep = nullptr;				   // RG5: where it goes instead of the pool
	};
	struct pass_t {
		const char * name = nullptr;
		d3d12GraphPass_t type = d3d12GraphPass_t::RASTER;
		uint32 firstUse = 0;
		uint32 numUses = 0;
		std::function<void( idD3D12GraphContext & )> record;
		int targets = -1; // into passTargets
		bool neverCull = false;
		bool kept = false;
		bool parallel = false; // RG7: added in an idD3D12ParallelPasses scope
	};
	// RG7: the passes of a run one job records, into list.
	struct segment_t {
		idD3D12RenderGraph * graph = nullptr;
		ID3D12GraphicsCommandList4 * list = nullptr;
		size_t first = 0; // into runPasses
		size_t end = 0;
		int uavBarriers = 0;
	};
	static constexpr size_t RUN_PASSES = 4; // a segment's least

	struct marker_t {
		size_t before = 0; // the passes of the batch added before it
		std::function<void()> record;
	};

	void AppendPass( const char * name, d3d12GraphPass_t type, std::span<const d3d12GraphUse_t> uses,
		std::function<void( idD3D12GraphContext & )> record, bool neverCull );
	void RecordMarkers( size_t before );
	void Cull();
	void Release( resource_t & made );
	[[nodiscard]] resource_t * Holder( const d3d12KeptResource_t & kept ); // the live node of this frame that holds it
	void Prepare( d3d12PooledResource_t & pooled );
	void Transition( const d3d12GraphUse_t & use );
	void BindTargets( const d3d12GraphTargets_t & bound, bool clear = true, ID3D12GraphicsCommandList4 * into = nullptr ) const; // the open list
	[[nodiscard]] bool KeepsTargets( const d3d12GraphTargets_t & declared ) const;
	void Record( int pass, idD3D12DebugGroups * groups );
	[[nodiscard]] bool AcquireAt( size_t pass ); // the transients whose first kept pass it is; false: a lost device
	void ReleaseAt( size_t pass );
	[[nodiscard]] int RunLists( const idD3D12DebugGroups * groups ) const;
	[[nodiscard]] size_t RunEnd( size_t first, int lists ) const; // first when no run starts there
	[[nodiscard]] bool RecordRun( size_t first, size_t end, int lists );
	void RecordSegment( segment_t & segment );
	void PlanSplits();
	void ToCommon( const d3d12GraphUse_t & use );
	void BeginSplit( const d3d12GraphUse_t & from, const d3d12GraphUse_t & to );
	void RunImmediate( int pass );
	[[nodiscard]] bool PlanAsync();
	void ExecuteAsync( idD3D12DebugGroups * groups );
	void HandOff();
	void FinishBatch();
	void DumpBatch();
	void Clear();
	[[nodiscard]] std::span<const d3d12GraphUse_t> Uses( const pass_t & pass ) const { return std::span( uses ).subspan( pass.firstUse, pass.numUses ); }

	const idD3D12Device & device;
	idD3D12Submitter & directSubmitter;
	idD3D12Barriers & directBarriers;
	idD3D12Submitter * submitter; // RG6: the compute queue's while the async passes record
	idD3D12Barriers * barriers;
	idD3D12ResourcePool & pool;
	idD3D12DescriptorPool & srvPool;
	idD3D12DescriptorPool & rtvPool;
	idD3D12UploadPages & constants;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12GraphContext context;
	idD3D12PassTimer * passTimer = nullptr;
	std::function<void( ID3D12GraphicsCommandList4 & )> listBindings;
	std::vector<resource_t> resources;
	std::unordered_map<const ID3D12Pageable *, uint32> latestImport; // the frame's last node of each live import
	std::deque<d3d12ResourceState_t> retiredStates;					 // Retire's, with stable addresses
	std::vector<pass_t> passes;
	std::vector<d3d12GraphUse_t> uses;
	std::vector<d3d12GraphTargets_t> passTargets;
	std::vector<marker_t> markers;
	std::optional<d3d12GraphTargets_t> boundTargets; // of the last pass recorded, while nothing else came between
	uint64 boundList = 0;							 // the list they are bound in
	size_t nextMarker = 0;							 // in Execute
	struct split_t {
		int pass;		 // the transition begins after it
		uint32 from = 0; // into uses: the pass's use and the next kept one of the resource
		uint32 to = 0;
	};
	std::vector<split_t> plannedSplits; // in Execute, by pass
	std::vector<uint32> acquires;		// in Execute: transients by their first kept pass, then by index
	std::vector<uint32> releases;		// resources by their last kept pass
	size_t nextAcquire = 0;
	size_t nextRelease = 0;
	// RG7, in a run: its kept passes, the barriers of each, and the transients released in it, whose handles the
	// segments still read
	std::vector<int> runPasses;
	std::vector<d3d12BarrierRecord_t> runBarriers;
	std::vector<uint32> runReleased;
	d3d12RunJobs_t runJobs;
	std::mutex parmsLock;
	bool parallelPasses = false; // AddPass marks the passes parallel
	bool inRun = false;
	// RG6, in Execute: where each pass of the batch records, and per resource whether an async pass uses it and
	// whether a concurrent one does too (then both only read it)
	enum class place_t : uint8 {
		BEFORE,
		HOISTED,
		ASYNC,
		CONCURRENT,
		AFTER
	};
	std::vector<place_t> placed;
	std::vector<bool> usedAsync;
	std::vector<bool> sharedRead;
	idD3D12ComputeQueue * computeQueue = nullptr;
	bool forking = false; // submitting for a fork or a join: what the submit calls must not execute the graph
	bool recordingAsync = false;
	bool keepTransients = false; // in Execute: a batch inside a frame before its end
	int batch = 0;				 // Executes since the graph was empty
	bool inFrame = false;		 // between BeginFrame and EndFrame
	uint64 generation = 0;		 // Clears
	frameOptions_t options;
	stats_t stats;
	stats_t lastStats;
	stats_t frameStats;
	idStr batchDump; // the frame's batches, with dump
	idStr frameDump;
};

// RG7: the passes added in its scope (on: parallel) record only through their context, with no External, SubmitList,
// ParallelLists or State, so a run of them may record on the job threads.
class idD3D12ParallelPasses {
public:
	explicit idD3D12ParallelPasses( idD3D12RenderGraph & graph, bool on = true ) : graph( graph ), before( std::exchange( graph.parallelPasses, on ) ) {}
	~idD3D12ParallelPasses() { graph.parallelPasses = before; }
	idD3D12ParallelPasses( const idD3D12ParallelPasses & ) = delete;
	idD3D12ParallelPasses & operator=( const idD3D12ParallelPasses & ) = delete;

private:
	idD3D12RenderGraph & graph;
	const bool before;
};

// What a caller records, as a pass of graph in the order of the calls, executed at its FlushPoint (RG2b, RG3); a debug
// group per pass under an open one. Without a graph, or inside a pass that records, straight.
void D3D12_RecordPass( idD3D12RenderGraph * graph, idD3D12DebugGroups * groups, const char * name, d3d12GraphPass_t type,
	std::span<const d3d12GraphUse_t> uses, std::function<void()> record );
inline void D3D12_RecordPass( idD3D12RenderGraph * graph, idD3D12DebugGroups * groups, const char * name, d3d12GraphPass_t type,
	std::initializer_list<d3d12GraphUse_t> uses, std::function<void()> record ) {
	D3D12_RecordPass( graph, groups, name, type, std::span( uses.begin(), uses.size() ), std::move( record ) );
}
