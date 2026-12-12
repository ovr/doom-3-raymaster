// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "d3d12_Device.h"
#include "d3d12_RingAllocator.h"

// A committed buffer of one heap type, named for the debug tools; nullptr only when the device is lost.
[[nodiscard]] idComPtr<ID3D12Resource> D3D12_CreateBuffer( const idD3D12Device & device, D3D12_HEAP_TYPE heap, uint64 bytes,
	D3D12_RESOURCE_STATES state, const wchar_t * name, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE );

// CPU-written memory the GPU reads once; write-combined: write it sequentially, never read it.
struct d3d12UploadSpan_t {
	byte * cpu;
	D3D12_GPU_VIRTUAL_ADDRESS gpu;
	ID3D12Resource * buffer;
	uint64 offset; // of cpu inside buffer
};

/*
	Persistently mapped UPLOAD memory in pages, each a fence-tagged ring. Allocate never waits: when no page has room
	it adds one, of the span's size if that is bigger. A page is free again when the explicit wait for its lists
	retires them (R3); one that stays empty for IDLE_FRAMES frames is released, the first stays.
*/
class idD3D12UploadPages {
public:
	static constexpr int IDLE_FRAMES = 120;

	idD3D12UploadPages( const idD3D12Device & device, uint64 pageSize, const wchar_t * name );
	// nullopt only on a lost device that never made the first page; a lost one reuses its pages.
	[[nodiscard]] std::optional<d3d12UploadSpan_t> Allocate( uint64 bytes, uint64 align );
	[[nodiscard]] std::optional<d3d12UploadSpan_t> TryAllocate( uint64 bytes, uint64 align ); // without a new page
	void CloseChunk( uint64 fence );
	void Retire( uint64 waitedFence );
	void EndFrame();						  // releases the idle pages, starts the next frame's peak
	[[nodiscard]] uint64 OldestFence() const; // 0 when no page has a closed chunk
	[[nodiscard]] uint64 PageSize() const { return pageSize; }
	[[nodiscard]] int Pages() const { return static_cast<int>( pages.size() ); }
	[[nodiscard]] uint64 Size() const; // of every page
	[[nodiscard]] uint64 Used() const;
	[[nodiscard]] uint64 PeakThisFrame() const { return peak; } // the most in use at once
	[[nodiscard]] int AddedThisFrame() const { return added; }

private:
	struct page_t {
		explicit page_t( uint64 size ) : ring( size ) {}
		idComPtr<ID3D12Resource> buffer;
		byte * mapped = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
		idD3D12RingAllocator ring;
		int idleFrames = 0;
	};
	[[nodiscard]] std::optional<d3d12UploadSpan_t> From( page_t & page, uint64 bytes, uint64 align );
	[[nodiscard]] page_t * AddPage( uint64 size ); // nullptr on a lost device

	const idD3D12Device & device;
	uint64 pageSize;
	const wchar_t * name;
	std::vector<std::unique_ptr<page_t>> pages;
	size_t current = 0; // the page that took the last span
	uint64 peak = 0;
	int added = 0;
};

// The state of one tracked resource, kept in its owner's record from creation on.
struct d3d12ResourceState_t {
	D3D12_RESOURCE_STATES current = D3D12_RESOURCE_STATE_COMMON; // what it is in once the batch is flushed
	uint64 listSerial = 0;										 // decaying resources: the list in which current holds
	int16 pending = -1;											 // this resource's entry in the batch
	int16 split = -1;											 // its transition begun and not ended (RG4), in the open splits
	bool decays = false;										 // buffers, simultaneous access: back in COMMON after every list
	bool undefined = false;										 // RG5, aliased in with enhanced barriers: the next transition is from UNDEFINED and discards
	bool sampledUnnamed = false;								 // the texture store's: graph passes sample it readable without naming it (RG6)
};

// A texture the GPU writes (a render target or UAV). Compressed, on AMD a quad now and then takes its contribution twice
// and two runs differ; with UncompressedTargets it allows simultaneous access, which keeps it uncompressed, and its
// state starts in COMMON and decays to it after every list. The state returned is the one to create it in.
[[nodiscard]] D3D12_RESOURCE_FLAGS D3D12_WrittenTextureFlags( const idD3D12Device & device, D3D12_RESOURCE_FLAGS flags );
D3D12_RESOURCE_STATES D3D12_WrittenTextureState( const idD3D12Device & device, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES initial );
// Enhanced barriers take a texture only out of COMMON (interop): one created in another legacy state is refused.
[[nodiscard]] D3D12_RESOURCE_STATES D3D12_CreatedTextureState( const idD3D12Device & device, D3D12_RESOURCE_STATES wanted );

// RG4: a legacy state as enhanced sync, access and layout. COMMON: any work COMMON allows, which a legacy barrier
// (an External library's) may follow; before, no access when fresh (nothing in this list touched the resource).
struct d3d12EnhancedState_t {
	D3D12_BARRIER_SYNC sync;
	D3D12_BARRIER_ACCESS access;
	D3D12_BARRIER_LAYOUT layout; // of a texture
};
[[nodiscard]] d3d12EnhancedState_t D3D12_EnhancedState( D3D12_RESOURCE_STATES state, bool before, bool fresh );
[[nodiscard]] bool D3D12_BarrierFreeAfterList( D3D12_RESOURCE_STATES after ); // how a decayed resource may be used with no barrier
[[nodiscard]] D3D12_GLOBAL_BARRIER D3D12_EnhancedUavBarrier();
[[nodiscard]] D3D12_BARRIER_SYNC D3D12_ComputeSync( D3D12_BARRIER_SYNC sync ); // RG6: on a compute queue

// Who asks for a transition, counted for r_d3d12Stats (RG0): the graph's own barriers, the draw recorder, copies and
// uploads, and the context with the bodies of other passes.
enum class d3d12BarrierSource_t : uint8 {
	CONTEXT,
	GRAPH,
	RECORDER,
	COPIES,
	COUNT
};
using d3d12BarrierSources_t = std::array<int, static_cast<size_t>( d3d12BarrierSource_t::COUNT )>;

// RG7: flushes held for a list another thread records: per flush its barriers, and the discards asked for after it.
struct d3d12BarrierRecord_t {
	enum : uint8 {
		FRESH = 1,
		SHARED = 2,
		UNDEFINED = 4,
		DEACTIVATED = 8
	};
	struct step_t {
		uint32 first = 0; // into barriers
		uint32 count = 0;
		ID3D12Resource * discard = nullptr; // after them
	};
	std::vector<D3D12_RESOURCE_BARRIER> barriers;
	std::vector<uint8> flags; // per barrier
	std::vector<step_t> steps;
};

// Legacy transitions batched until the next draw, clear, copy, resolve or submit; a reversed pending pair cancels out.
// A state tracks the whole resource, or one subresource when it is given: never both for one resource. With
// enhanced barriers (RG4) a flush translates them into sync, access and layout; a decayed resource used first in a
// list needs none then, and a decaying texture (simultaneous access) stays in the COMMON layout.
class idD3D12Barriers {
public:
	explicit idD3D12Barriers( idD3D12Submitter & owner ) : submitter( owner ) {}
	void Transition( ID3D12Resource & resource, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES after,
		UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES );
	// Between two accesses as UAV: the second waits for the writes of the first.
	void Uav( ID3D12Resource & resource );
	// What the resource is in for the next command: a decaying one starts every list in COMMON.
	[[nodiscard]] D3D12_RESOURCE_STATES Current( const d3d12ResourceState_t & state ) const;
	void Flush();	// into submitter.List(), or the capture; a no-op when empty
	void Discard(); // the list was abandoned
	// RG7: Flush appends to into instead of the list (nullptr: the list again); a target's discard goes there too.
	void Capture( d3d12BarrierRecord_t * into ) { capture = into; }
	[[nodiscard]] bool Capturing() const { return capture != nullptr; }
	void CaptureDiscard( ID3D12Resource & resource );
	// What a capture holds, into list. It writes nothing of the batcher: another thread may call it.
	void Record( ID3D12GraphicsCommandList4 & list, const d3d12BarrierRecord_t & record ) const;
	// A UAV barrier straight into list, as Uav and Flush would record it; likewise for another thread.
	void RecordUav( ID3D12GraphicsCommandList4 & list, ID3D12Resource & resource ) const;
	void SetEnhanced( bool on ) { enhanced = on; }
	[[nodiscard]] bool Enhanced() const { return enhanced; }
	void SetCompute( bool on ) { compute = on; } // RG6: a compute queue's lists, which sync on no graphics stage
	// RG4: the first half of a transition to after, which the next Transition of the resource or EndSplits ends, so
	// the GPU may finish it while the passes between run. False, and nothing, for a decaying resource, one with a
	// queued transition or one already in after.
	bool BeginSplit( ID3D12Resource & resource, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES after,
		UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES );
	void EndSplits(); // queued: before a list is submitted, and after a graph's batch
	// RG5: the memory of a placed resource held another since its last use (before, nullptr when not one alone).
	// Legacy, an aliasing barrier; enhanced, the Deactivate barriers before it go out alone: a DISCARD may not share them.
	void Aliasing( ID3D12Resource * before, ID3D12Resource & after );
	// Enhanced: a resource whose memory another takes; its accesses are waited for and its writes flushed, and it has
	// no layout after (its next use is aliased in again). Nothing with legacy barriers, nor for one out of use already.
	void Deactivate( ID3D12Resource & resource, d3d12ResourceState_t & state, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES );
	// Enhanced, for a texture: its next Transition is from UNDEFINED and discards.
	void Undefined( d3d12ResourceState_t & state ) { state.undefined = enhanced; }
	[[nodiscard]] int OpenSplits() const { return numSplits; }
	[[nodiscard]] int IssuedThisFrame() const { return issued; }
	[[nodiscard]] int SplitsThisFrame() const { return splitsBegun; }
	// Transitions queued this frame, split ones included, by the source set when each was asked for; a later one that
	// merges into a queued transition or cancels it adds none.
	[[nodiscard]] const d3d12BarrierSources_t & QueuedThisFrame() const { return bySource; }
	void SetSource( d3d12BarrierSource_t from ) { source = from; } // see idD3D12BarrierSource
	[[nodiscard]] d3d12BarrierSource_t Source() const { return source; }
	void ResetFrameCounters() {
		issued = 0;
		splitsBegun = 0;
		bySource = {};
	}

private:
	static constexpr int BATCH = 64; // a full batch flushes itself
	struct split_t {
		ID3D12Resource * resource = nullptr;
		d3d12ResourceState_t * state = nullptr;
		UINT subresource = 0;
		D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COMMON;
	};
	void Remove( int index );
	D3D12_RESOURCE_BARRIER & Push( d3d12ResourceState_t * owner ); // owner nullptr: never merged or cancelled
	void ClearBatch();
	void FlushEnhanced( ID3D12GraphicsCommandList4 & list );
	// At most BATCH barriers, flags as d3d12BarrierRecord_t's.
	static void RecordEnhanced( ID3D12GraphicsCommandList7 & list, std::span<const D3D12_RESOURCE_BARRIER> legacy, const uint8 * flags, bool compute );
	void EndSplit( d3d12ResourceState_t & state );

	idD3D12Submitter & submitter;
	std::array<D3D12_RESOURCE_BARRIER, BATCH> batch = {};
	std::array<d3d12ResourceState_t *, BATCH> owners = {}; // owners[i] is the state of batch[i]; nullptr for a UAV barrier
	int count = 0;
	int issued = 0; // flushed into lists
	std::array<split_t, BATCH> splits = {};
	int numSplits = 0;
	int splitsBegun = 0;
	d3d12BarrierSources_t bySource = {};
	d3d12BarrierSource_t source = d3d12BarrierSource_t::CONTEXT;
	std::array<bool, BATCH> fresh = {};		  // a decayed resource: nothing in this list touched it before
	std::array<bool, BATCH> shared = {};	  // a decaying resource: a texture of it stays in the COMMON layout
	std::array<bool, BATCH> undefined = {};	  // from UNDEFINED, discarding (RG5)
	std::array<bool, BATCH> deactivated = {}; // to no access (RG5)
	bool enhanced = false;
	bool compute = false;
	ID3D12GraphicsCommandList4 * list7Of = nullptr;
	idComPtr<ID3D12GraphicsCommandList7> list7;
	d3d12BarrierRecord_t * capture = nullptr;
};

// The source of the transitions asked for in a scope; the one before comes back at its end.
class idD3D12BarrierSource {
public:
	idD3D12BarrierSource( idD3D12Barriers & barriers, d3d12BarrierSource_t source ) : barriers( barriers ), before( barriers.Source() ) {
		barriers.SetSource( source );
	}
	~idD3D12BarrierSource() { barriers.SetSource( before ); }
	idD3D12BarrierSource( const idD3D12BarrierSource & ) = delete;
	idD3D12BarrierSource & operator=( const idD3D12BarrierSource & ) = delete;

private:
	idD3D12Barriers & barriers;
	const d3d12BarrierSource_t before;
};

/*
	RG6: a compute queue beside the direct one, for a graph's passes that run while the direct queue draws. The
	graph forks: the direct list so far goes out with a signal, which the compute list waits for on the GPU; the
	direct lists after it go out with no signal (SetUnsignaled) until the join, where the direct queue waits on the
	GPU for the compute list. So the direct queue's next signal comes after both, and what the compute list used
	(its allocator, its constants, the graveyard's) is tagged with that fence and freed by its wait (R3).
*/
class idD3D12ComputeQueue final : public idD3D12Submitter {
public:
	idD3D12ComputeQueue( const idD3D12Device & device, idD3D12Queue & direct );
	// The open compute list, opened on demand with Bind's bindings (the heaps).
	[[nodiscard]] ID3D12GraphicsCommandList4 & List() override;
	uint64 SubmitChunk() override; // nothing in a compute pass submits: Submit
	void WaitFor( uint64 fence ) override;
	void WaitIdle() override;
	[[nodiscard]] uint64 PendingFence() const override { return direct.LastSignaled() + 1; }
	[[nodiscard]] uint64 ListSerial() const override { return SERIALS + ( stream.IsOpen() ? stream.Serial() : stream.Serial() + 1 ); }
	[[nodiscard]] uint64 WaitedFence() const override { return direct.Waited(); }
	void SetUnsignaled( bool ) override {}
	std::span<ID3D12GraphicsCommandList4 * const> OpenParallel( int, const char * ) override { return {}; }
	void SetBindings( std::function<void( ID3D12GraphicsCommandList4 & )> bind ) { bindings = std::move( bind ); }
	[[nodiscard]] idD3D12Barriers & Barriers() { return barriers; }
	// The next list waits on the GPU for the direct queue's fence to reach directFence.
	void Fork( uint64 directFence ) { forkFence = directFence; }
	// The open list, its barriers flushed, executed after the fork's wait; the value of its signal (0: none was open).
	uint64 Submit();
	// What the direct queue runs after this waits on the GPU for the compute queue's value.
	void Join( uint64 value );
	void Abandon(); // Shutdown after an error
	[[nodiscard]] int ListsThisFrame() const { return lists; }
	void ResetFrameCounters() { lists = 0; }

private:
	static constexpr uint64 SERIALS = 1ull << 48; // above the direct lists' serials: a decaying state tells them apart
	idD3D12Queue & direct;
	idD3D12Queue queue;
	idD3D12CommandStream stream;
	idD3D12Barriers barriers;
	std::function<void( ID3D12GraphicsCommandList4 & )> bindings;
	uint64 forkFence = 0;
	int lists = 0;
};

class idD3D12RenderGraph;
class idD3D12DebugGroups;

// CPU data → GPU resources through "staging", recorded in the open list, so GPU order gives R4: draws recorded
// before a copy read the old bytes. It runs between the calls of the contract, so it may submit. Between frames a
// full staging waits for its oldest list, so a level load stays in the pages there are; in a frame it adds a page.
// In a frame with a graph a copy is a COPY pass of it, executed at once; a pass that records copies straight.
class idD3D12Uploader {
public:
	static constexpr uint64 PIECE = 16 << 20; // the most one copy takes from a page, and the submit pace

	idD3D12Uploader( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12UploadPages & staging,
		idD3D12Barriers & barriers, idD3D12Graveyard & graveyard );
	void SetInFrame( bool frame, idD3D12RenderGraph * frameGraph = nullptr, idD3D12DebugGroups * passGroups = nullptr ) {
		inFrame = frame;
		graph = frameGraph;
		groups = passGroups;
	}
	// Memory for one copy source: page room up to PIECE, else a temporary UPLOAD buffer that dies with the open
	// list. Record the copy before anything submits. nullopt only on a lost device.
	[[nodiscard]] std::optional<d3d12UploadSpan_t> Stage( uint64 bytes, uint64 align );
	// bytes → buffer at offset, in copies of at most PIECE; leaves the buffer in useState.
	void BufferRange( ID3D12Resource & buffer, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES useState,
		uint64 offset, std::span<const byte> bytes );
	// The rows a Stage( RowPitch * Height, 512 ) span holds → the region of one subresource at (0, 0); the
	// texture stays in COPY_DEST. Call it right after filling the span, before anything submits.
	void TextureRegion( ID3D12Resource & texture, d3d12ResourceState_t & state, UINT subresource,
		const d3d12UploadSpan_t & span, const D3D12_SUBRESOURCE_FOOTPRINT & footprint, UINT rows );
	// One subresource of source → one of target of the same size and format, on the GPU (a texture's levels moving
	// to a surface of other levels); target stays in COPY_DEST.
	void TextureCopy( ID3D12Resource & target, d3d12ResourceState_t & targetState, UINT targetSubresource, ID3D12Resource & source,
		d3d12ResourceState_t & sourceState, UINT sourceSubresource );
	[[nodiscard]] uint64 BytesThisFrame() const { return bytesThisFrame; }
	void ResetFrameCounters() { bytesThisFrame = 0; }

private:
	[[nodiscard]] std::optional<d3d12UploadSpan_t> Room( uint64 bytes, uint64 align );
	[[nodiscard]] bool InGraph() const;
	[[nodiscard]] bool Recording() const; // a pass of the frame's graph records: it alone submits its list
	void GraphBufferRange( ID3D12Resource & buffer, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES useState,
		uint64 offset, std::span<const byte> bytes );
	void Pace( uint64 bytes ); // submits after every PIECE copied into one list: the GPU copies while a level loads

	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12UploadPages & staging;
	idD3D12Barriers & barriers;
	idD3D12Graveyard & graveyard;
	bool inFrame = false;
	idD3D12RenderGraph * graph = nullptr;
	idD3D12DebugGroups * groups = nullptr;
	uint64 paceList = 0; // the list bytesInList counts for
	uint64 bytesInList = 0;
	uint64 bytesThisFrame = 0;
};
