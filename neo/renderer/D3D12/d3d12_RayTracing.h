// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The acceleration structures of the GPU scene (R15), built on the render graph after each applied update:

	  rt blas          AS_BUILD   new static BLAS; every skinned one from R26's vertices (idD3D12Skinning), refitted
	  rt blas compact  AS_BUILD   the BLAS whose compacted sizes came back, copied at that size
	  rt tlas          AS_BUILD   every instance whose BLAS exists: InstanceID its first geometry record, the front
	                              face the side Doom 3 draws (TRIANGLE_FRONT_COUNTERCLOCKWISE)
	  rt blas sizes    AS_BUILD   the compacted sizes of static BLAS not asked yet, while none are in flight
	  rt blas readback COPY       those sizes into a READBACK buffer

	A static BLAS is one per blasKey (a crate drawn 50 times is one), checked against its geometries; it is kept
	while instances use it and unusedBuilds builds after, and dropped with its static generation. It lies in a range
	of idD3D12BlasArena's buffers, built in one arena and compacted into the other. After a full
	update a build makes every one the scene lacks, so that frame traces all its casters; after a delta new ones up
	to scratchBudget of scratch, and the instances of the rest wait. What a full update could not make (a buffer, a
	key another model holds) the stats count as lacking until it is built or gone. New ones are built in batches of that budget:
	a batch's builds share no scratch, the next batch takes the same bytes after a UAV barrier. The sizes are read
	once Waited() passes their list, never by polling, so two runs record the same commands. A skinned instance's
	BLAS is its own, kept by its first geometry record in ownArena: each build refits it in place to the frame's
	vertices (PERFORM_UPDATE) and builds it again every SKINNED_REBUILD builds, staggered by that record, since a
	refit keeps the tree of the first pose; one the build before left out is built again. A frame instance (R27)
	has one of its own there too, built anew in every build for a fast build: its records name the frame's buffers. The TLAS and the instance table hold until the next build, the skinned
	vertices until the next skinning.
*/

#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>

#include "d3d12_Buffers.h"
#include "d3d12_GpuScene.h"
#include "d3d12_HlslCompiler.h"
#include "d3d12_Pipelines.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_Timers.h"

class idD3D12Skinning;

// The instance table, by the TLAS's InstanceIndex: what a hit needs beside the geometry records.
struct d3d12RtInstance_t {
	static constexpr uint32 NOT_SKINNED = 0xFFFFFFFF;
	uint32 firstGeometry;
	uint32 numGeometries;
	uint32 skinnedOffset; // bytes of its first vertex in R26's skinned vertices, or NOT_SKINNED
	uint32 sceneInstance; // its index in the update's instances
};
static_assert( sizeof( d3d12RtInstance_t ) == 16 );

// Ranges of a few large buffers for the static BLAS: a committed buffer each cost the main thread 0.35-0.5 ms to
// make, 11-26 ms on a camera cut into a new area and as much again for its compactions the frame after. A freed
// range is taken again once the list of its last use has been waited for (WaitedFence), so two runs place alike:
// the list open at the Stamp after the Free, which a pass that records after that use makes (RG3).
class idD3D12BlasArena {
public:
	static constexpr uint64 CHUNK = 32ull << 20; // a structure larger than that has a buffer of its own
	struct range_t {
		uint32 chunk = 0;
		uint64 offset = 0;
		uint64 bytes = 0;
	};
	idD3D12BlasArena( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Graveyard & graveyard,
		const wchar_t * name );
	idD3D12BlasArena( const idD3D12BlasArena & ) = delete;
	idD3D12BlasArena & operator=( const idD3D12BlasArena & ) = delete;

	// The first free range that holds bytes, else a new buffer; nullopt when none could be made.
	[[nodiscard]] std::optional<range_t> Allocate( uint64 bytes );
	void Free( const range_t & range ); // free once the list open at its Stamp has been waited for
	[[nodiscard]] uint64 Frees() const { return frees; }
	void Stamp( uint64 upTo ); // the first upTo frees wait for the list open now
	void Retire();			   // the stamped frees whose list has been waited for
	void Drop();			   // every buffer through the graveyard
	[[nodiscard]] const idComPtr<ID3D12Resource> & Buffer( uint32 chunk ) const { return chunks[chunk].resource; }
	[[nodiscard]] d3d12ResourceState_t & State( uint32 chunk ) { return chunks[chunk].state; }
	[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS Address( const range_t & range ) const {
		return chunks[range.chunk].resource->GetGPUVirtualAddress() + range.offset;
	}
	[[nodiscard]] int NumBuffers() const {
		return static_cast<int>( std::ranges::count_if( chunks, []( const chunk_t & chunk ) { return chunk.resource != nullptr; } ) );
	}

private:
	struct chunk_t {
		idComPtr<ID3D12Resource> resource;
		d3d12ResourceState_t state;		// RAYTRACING_ACCELERATION_STRUCTURE for good
		uint64 bytes = 0;				// 0: released, the slot taken by the next new buffer
		std::map<uint64, uint64> holes; // offset to bytes, neighbours merged
	};
	struct freed_t {
		uint64 fence; // 0: not stamped yet
		uint64 serial;
		range_t range;
	};
	void Merge( const range_t & range );

	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12Graveyard & graveyard;
	const wchar_t * name;
	std::deque<chunk_t> chunks; // a deque: a placed instance holds the address of a buffer's pointer
	std::vector<freed_t> freed; // in the order of the calls
	uint64 frees = 0;			// calls so far: a Drop does not start them again
};

class idD3D12RayTracing {
public:
	static constexpr uint64 UNUSED_BUILDS = 600;
	static constexpr uint64 SCRATCH_BUDGET = 32ull << 20; // of a batch of new static BLAS, and of a delta's build
	static constexpr int MAX_SIZES = 4096;				  // compacted sizes in flight
	static constexpr int MAX_COMPACTIONS = 256;			  // copies per build
	static constexpr int SKINNED_REBUILD = 32;			  // a skinned BLAS is built once in so many builds, else refitted

	idD3D12RayTracing( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Graveyard & graveyard,
		idD3D12DescriptorPool & srvPool, idD3D12Barriers & barriers, idD3D12Uploader & uploader,
		idD3D12BufferStore & buffers, uint64 unusedBuilds = UNUSED_BUILDS, uint64 scratchBudget = SCRATCH_BUDGET );
	idD3D12RayTracing( const idD3D12RayTracing & ) = delete;
	idD3D12RayTracing & operator=( const idD3D12RayTracing & ) = delete;
	void CreateDefaults();
	// R26: the vertices of the skinned instances; without them, or a geometry they lack, an instance waits.
	void SetSkinning( idD3D12Skinning * source ) { skinning = source; }

	// After an applied update, in a frame: the passes above, executed. False: nothing may be traced this frame. The
	// same update again builds nothing and keeps what the last build made.
	[[nodiscard]] bool Build( idD3D12RenderGraph & graph, const idD3D12GpuScene & scene, idD3D12DebugGroups * groups,
		gpuSceneStats_t & stats );
	void Invalidate() { // a refused update, or one that does not trace
		valid = false;
		gap = true;
	}
	[[nodiscard]] bool Valid() const { return valid; }

	// The last build's, while Valid: views for ResourceDescriptorHeap, the buffers for the graph's imports.
	[[nodiscard]] d3d12Descriptor_t TlasSrv() const { return tlasSrv; }
	[[nodiscard]] d3d12Descriptor_t InstanceTableSrv() const { return tableSrv; }		  // raw, d3d12RtInstance_t
	[[nodiscard]] d3d12Descriptor_t SkinnedVerticesSrv() const;							  // raw, SKINNED_VERT_BYTES
	[[nodiscard]] d3d12Descriptor_t StaticVerticesSrv() const { return staticVertexSrv; } // raw, of the scene's static buffers
	[[nodiscard]] d3d12Descriptor_t StaticIndexesSrv() const { return staticIndexSrv; }
	[[nodiscard]] d3d12Descriptor_t FrameVerticesSrv() const { return frameVertexSrv; } // R27: raw, of the frame's buffers
	[[nodiscard]] d3d12Descriptor_t FrameIndexesSrv() const { return frameIndexSrv; }
	[[nodiscard]] ID3D12Resource * Tlas() const { return tlas.Get(); }
	[[nodiscard]] d3d12ResourceState_t & TlasState() { return tlasState; }
	[[nodiscard]] ID3D12Resource * InstanceTable() const { return table.Get(); }
	[[nodiscard]] d3d12ResourceState_t & InstanceTableState() { return tableState; }
	[[nodiscard]] ID3D12Resource * SkinnedVertices() const; // R26's buffer, also when no skinned instance is built; nullptr: none yet
	[[nodiscard]] d3d12ResourceState_t & SkinnedVerticesState();
	[[nodiscard]] std::span<const d3d12RtInstance_t> Instances() const { return instances; }
	[[nodiscard]] int NumBlas() const { return static_cast<int>( cache.size() ); }
	[[nodiscard]] int NumBlasBuffers() const { return builtArena.NumBuffers() + compactedArena.NumBuffers(); }
	[[nodiscard]] int NumOwnBlas() const { return static_cast<int>( ownCache.size() ); }
	[[nodiscard]] int NumUncompacted() const { // static BLAS not yet at their compacted size
		return static_cast<int>( std::ranges::count_if( cache, []( const auto & entry ) { return !entry.second.compacted; } ) );
	}

private:
	// What a static BLAS was built from: two keys that collide never share one.
	struct blasGeometry_t {
		uint32 vertexOffset;
		uint32 indexOffset;
		uint32 numIndexes;
		uint32 numVerts;
		bool opaque;
		constexpr bool operator==( const blasGeometry_t & ) const = default;
	};
	struct blas_t {
		std::vector<blasGeometry_t> geometries;
		idD3D12BlasArena * arena = nullptr;
		idD3D12BlasArena::range_t range;
		uint64 bytes = 0;
		uint64 lastUsed = 0;	   // the build counter
		uint64 builtAt = 0;		   // the build that made it: a size read back must be of this one
		uint64 compactedBytes = 0; // read back, not yet copied
		bool asked = false;		   // its size is in flight
		bool compacted = false;	   // or not worth it
	};
	struct ownBlas_t {
		std::vector<blasGeometry_t> geometries; // a refit needs the same ones
		idD3D12BlasArena::range_t range;
		uint64 buildScratch = 0;
		uint64 updateScratch = 0;
		uint64 lastUsed = 0;
		int refitsLeft = 0; // before it is built again
		bool frame = false; // R27: built anew every build, never refitted
	};
	struct pendingSize_t {
		uint64 key;
		uint64 builtAt;
		int slot;
	};
	// One BuildRaytracingAccelerationStructure of the frame; the inputs point into geometryDescs.
	struct build_t {
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
		size_t firstDesc = 0;
		ID3D12Resource * target = nullptr;
		uint64 targetOffset = 0;
		uint64 scratchOffset = 0;
		uint32 batch = 0; // builds of two batches may take the same scratch
		bool own = false; // its scratch after the batches' region
	};
	struct compaction_t {
		blas_t * entry;
		idD3D12BlasArena::range_t source; // in builtArena, freed after the copy
	};
	// Where an instance's BLAS lies once the frame's buffers are placed.
	struct placed_t {
		const idComPtr<ID3D12Resource> * buffer = nullptr;
		uint64 offset = 0;
	};

	[[nodiscard]] bool Reserve( idComPtr<ID3D12Resource> & buffer, d3d12ResourceState_t & state, uint64 & capacity, uint64 bytes,
		D3D12_RESOURCE_STATES initial, const wchar_t * name );
	[[nodiscard]] d3d12Descriptor_t BufferSrv( bufferHandle_t handle );
	void DropCache();
	void ReadCompactedSizes();
	void Compact();
	void Evict();
	void AskSizes();
	[[nodiscard]] uint64 TakeScratch( uint64 bytes );
	[[nodiscard]] bool PlaceBuffers( uint64 tlasBytes );
	// R26: the instance's first skinned vertex, its geometries' following in their order; nullopt: one is lacking.
	[[nodiscard]] std::optional<uint32> SkinnedBase( bufferHandle_t vertexBuffer, const gpuSceneInstance_t & instance,
		std::span<const gpuSceneGeometry_t> records ) const;
	void Abandon();
	void AddPasses( idD3D12RenderGraph & graph );

	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	idD3D12Barriers & barriers;
	idD3D12Uploader & uploader;
	idD3D12BufferStore & buffers;
	const uint64 unusedBuilds;
	const uint64 scratchBudget;
	idD3D12Skinning * skinning = nullptr;
	idD3D12BlasArena builtArena;	 // the static BLAS as built
	idD3D12BlasArena compactedArena; // at their compacted sizes
	idD3D12BlasArena ownArena;		 // the skinned ones, updatable, and the frame ones (R27)

	std::map<uint64, blas_t> cache;		  // by blasKey: ordered, so two runs walk it alike
	std::map<uint32, ownBlas_t> ownCache; // by the instance's firstGeometry
	int generation = -1;
	uint64 builds = 0;
	bool gap = false; // an update without a build came after the last build
	uint32 builtScene = 0;
	uint32 builtSequence = 0;
	bool valid = false;
	bool fullPending = false;											  // a full update whose build did not finish: the next one builds all
	std::set<uint64> lacking;											  // the static BLAS keys the last full build left waiting
	std::vector<std::pair<bufferHandle_t, d3d12Descriptor_t>> bufferSrvs; // raw views of the buffers the hits read
	d3d12Descriptor_t staticVertexSrv;
	d3d12Descriptor_t staticIndexSrv;
	d3d12Descriptor_t frameVertexSrv;
	d3d12Descriptor_t frameIndexSrv;

	// the build's work; AddPasses hands the inputs to the passes, which the graph records at the frame's end
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometryDescs;
	std::vector<build_t> blasBuilds;
	std::vector<blas_t *> built;			  // the static BLAS of blasBuilds
	bool skinnedBuilds = false;				  // of the frame's blasBuilds
	std::vector<d3d12GraphRead_t> inputReads; // the STAGED geometry the builds read
	std::vector<compaction_t> compactions;
	std::vector<blas_t *> asking; // by size slot
	std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instanceDescs;
	std::vector<d3d12RtInstance_t> instances;
	build_t tlasBuild;
	uint64 scratchBytes = 0;			// taken this frame
	std::vector<pendingSize_t> pending; // sizes in the readback, written by the list of pendingFence
	uint64 pendingFence = 0;			// UINT64_MAX until the readback's pass records
	gpuSceneStats_t lastStats;

	// persistent buffers: they only grow, the old one through the graveyard
	idComPtr<ID3D12Resource> scratch;
	d3d12ResourceState_t scratchState;
	uint64 scratchCapacity = 0;
	idComPtr<ID3D12Resource> tlas;
	d3d12ResourceState_t tlasState;
	uint64 tlasCapacity = 0;
	d3d12Descriptor_t tlasSrv;
	idComPtr<ID3D12Resource> table;
	d3d12ResourceState_t tableState;
	uint64 tableCapacity = 0;
	d3d12Descriptor_t tableSrv;
	idComPtr<ID3D12Resource> sizes; // the compacted sizes, UAV
	d3d12ResourceState_t sizesState;
	idComPtr<ID3D12Resource> sizesReadback;
};
