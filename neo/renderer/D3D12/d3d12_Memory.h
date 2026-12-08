// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include <memory>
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
	bool decays = false;										 // buffers, simultaneous access: back in COMMON after every list
};

// A texture the GPU writes (a render target or UAV). Compressed, on AMD a quad now and then takes its contribution twice
// and two runs differ; with UncompressedTargets it allows simultaneous access, which keeps it uncompressed, and its
// state starts in COMMON and decays to it after every list. The state returned is the one to create it in.
[[nodiscard]] D3D12_RESOURCE_FLAGS D3D12_WrittenTextureFlags( const idD3D12Device & device, D3D12_RESOURCE_FLAGS flags );
D3D12_RESOURCE_STATES D3D12_WrittenTextureState( const idD3D12Device & device, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES initial );

// Legacy transitions batched until the next draw, clear, copy, resolve or submit; a reversed pending pair cancels out.
// A state tracks the whole resource, or one subresource when it is given: never both for one resource.
class idD3D12Barriers {
public:
	explicit idD3D12Barriers( idD3D12Submitter & owner ) : submitter( owner ) {}
	void Transition( ID3D12Resource & resource, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES after,
		UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES );
	// Between two accesses as UAV: the second waits for the writes of the first.
	void Uav( ID3D12Resource & resource );
	// What the resource is in for the next command: a decaying one starts every list in COMMON.
	[[nodiscard]] D3D12_RESOURCE_STATES Current( const d3d12ResourceState_t & state ) const;
	void Flush();	// into submitter.List(); a no-op when empty
	void Discard(); // the list was abandoned
	[[nodiscard]] int IssuedThisFrame() const { return issued; }
	void ResetFrameCounters() { issued = 0; }

private:
	static constexpr int BATCH = 64; // a full batch flushes itself
	void Remove( int index );

	idD3D12Submitter & submitter;
	std::array<D3D12_RESOURCE_BARRIER, BATCH> batch = {};
	std::array<d3d12ResourceState_t *, BATCH> owners = {}; // owners[i] is the state of batch[i]; nullptr for a UAV barrier
	int count = 0;
	int issued = 0; // flushed into lists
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
	[[nodiscard]] uint64 BytesThisFrame() const { return bytesThisFrame; }
	void ResetFrameCounters() { bytesThisFrame = 0; }

private:
	[[nodiscard]] std::optional<d3d12UploadSpan_t> Room( uint64 bytes, uint64 align );
	[[nodiscard]] bool InGraph() const;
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
