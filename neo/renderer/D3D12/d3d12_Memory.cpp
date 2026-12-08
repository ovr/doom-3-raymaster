// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Memory.h"
#include "d3d12_RenderGraph.h"

namespace {

// CopyBufferRegion needs no alignment; the vertex cache's 16 keeps the copies of its ranges aligned.
constexpr uint64 BUFFER_COPY_ALIGN = 16;

void CopyTexture( ID3D12GraphicsCommandList4 & list, ID3D12Resource & texture, UINT subresource, const d3d12UploadSpan_t & span,
	const D3D12_SUBRESOURCE_FOOTPRINT & footprint ) {
	D3D12_TEXTURE_COPY_LOCATION destination = {};
	destination.pResource = &texture;
	destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	destination.SubresourceIndex = subresource;
	D3D12_TEXTURE_COPY_LOCATION source = {};
	source.pResource = span.buffer;
	source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	source.PlacedFootprint.Offset = span.offset;
	source.PlacedFootprint.Footprint = footprint;
	list.CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
}

} // namespace

idComPtr<ID3D12Resource> D3D12_CreateBuffer( const idD3D12Device & device, D3D12_HEAP_TYPE heap, uint64 bytes,
	D3D12_RESOURCE_STATES state, const wchar_t * name, D3D12_RESOURCE_FLAGS flags ) {
	D3D12_HEAP_PROPERTIES properties = {};
	properties.Type = heap;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = flags;
	idComPtr<ID3D12Resource> buffer;
	if ( device.Check( device.Get().CreateCommittedResource( &properties, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS( &buffer ) ),
			 "CreateCommittedResource (buffer)" ) ) {
		buffer->SetName( name );
	}
	return buffer;
}

D3D12_RESOURCE_FLAGS D3D12_WrittenTextureFlags( const idD3D12Device & device, D3D12_RESOURCE_FLAGS flags ) {
	return device.UncompressedTargets() ? ( flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS ) : flags;
}

D3D12_RESOURCE_STATES D3D12_WrittenTextureState( const idD3D12Device & device, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES initial ) {
	state.decays = device.UncompressedTargets();
	state.current = state.decays ? D3D12_RESOURCE_STATE_COMMON : initial;
	return state.current;
}

idD3D12UploadPages::idD3D12UploadPages( const idD3D12Device & owner, uint64 size, const wchar_t * pageName ) : device( owner ),
																											   pageSize( size ),
																											   name( pageName ) {
	static_cast<void>( AddPage( pageSize ) );
}

idD3D12UploadPages::page_t * idD3D12UploadPages::AddPage( uint64 size ) {
	auto page = std::make_unique<page_t>( size );
	page->buffer = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ, name );
	const D3D12_RANGE nothingRead = { 0, 0 };
	if ( !page->buffer || !device.Check( page->buffer->Map( 0, &nothingRead, reinterpret_cast<void **>( &page->mapped ) ), "Map (upload page)" ) ) {
		return nullptr;
	}
	page->gpu = page->buffer->GetGPUVirtualAddress();
	pages.push_back( std::move( page ) );
	return pages.back().get();
}

std::optional<d3d12UploadSpan_t> idD3D12UploadPages::From( page_t & page, uint64 bytes, uint64 align ) {
	const std::optional<uint64> offset = page.ring.TryAllocate( bytes, align );
	if ( !offset ) {
		return std::nullopt;
	}
	peak = Max( peak, Used() );
	return d3d12UploadSpan_t{ page.mapped + *offset, page.gpu + *offset, page.buffer.Get(), *offset };
}

// The page of the last span first: the spans of a list stay together.
std::optional<d3d12UploadSpan_t> idD3D12UploadPages::TryAllocate( uint64 bytes, uint64 align ) {
	for ( size_t tried = 0; tried < pages.size(); tried++ ) {
		const size_t index = ( current + tried ) % pages.size();
		if ( const std::optional<d3d12UploadSpan_t> span = From( *pages[index], bytes, align ) ) {
			current = index;
			return span;
		}
	}
	return std::nullopt;
}

std::optional<d3d12UploadSpan_t> idD3D12UploadPages::Allocate( uint64 bytes, uint64 align ) {
	if ( const std::optional<d3d12UploadSpan_t> span = TryAllocate( bytes, align ) ) {
		return span;
	}
	if ( page_t * page = AddPage( Max( pageSize, bytes ) ) ) { // an empty ring starts at 0, aligned for any span
		added++;
		current = pages.size() - 1;
		return From( *page, bytes, align );
	}
	if ( !device.IsLost() ) {
		return std::nullopt;
	}
	// a lost device runs nothing more: every page is free
	for ( const std::unique_ptr<page_t> & page : pages ) {
		page->ring.CloseChunk( UINT64_MAX );
		page->ring.Retire( UINT64_MAX );
	}
	return TryAllocate( bytes, align );
}

void idD3D12UploadPages::CloseChunk( uint64 fence ) {
	for ( const std::unique_ptr<page_t> & page : pages ) {
		page->ring.CloseChunk( fence );
	}
}

void idD3D12UploadPages::Retire( uint64 waitedFence ) {
	for ( const std::unique_ptr<page_t> & page : pages ) {
		page->ring.Retire( waitedFence );
	}
}

// An empty page has no list left that reads it.
void idD3D12UploadPages::EndFrame() {
	for ( size_t index = pages.size(); index-- > 1; ) {
		page_t & page = *pages[index];
		page.idleFrames = ( page.ring.Used() == 0 ) ? page.idleFrames + 1 : 0;
		if ( page.idleFrames >= IDLE_FRAMES ) {
			pages.erase( pages.begin() + static_cast<ptrdiff_t>( index ) );
			current = 0;
		}
	}
	peak = Used();
	added = 0;
}

uint64 idD3D12UploadPages::OldestFence() const {
	uint64 oldest = 0;
	for ( const std::unique_ptr<page_t> & page : pages ) {
		const uint64 fence = page->ring.OldestFence();
		oldest = ( fence != 0 && ( oldest == 0 || fence < oldest ) ) ? fence : oldest;
	}
	return oldest;
}

uint64 idD3D12UploadPages::Size() const {
	uint64 size = 0;
	for ( const std::unique_ptr<page_t> & page : pages ) {
		size += page->ring.Size();
	}
	return size;
}

uint64 idD3D12UploadPages::Used() const {
	uint64 used = 0;
	for ( const std::unique_ptr<page_t> & page : pages ) {
		used += page->ring.Used();
	}
	return used;
}

// A decaying resource starts every list in COMMON; a pending barrier never outlives its list (SubmitChunk flushes).
void idD3D12Barriers::Transition( ID3D12Resource & resource, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES after, UINT subresource ) {
	if ( state.decays && state.listSerial != submitter.ListSerial() ) {
		assert( state.pending < 0 );
		state.current = D3D12_RESOURCE_STATE_COMMON;
		state.listSerial = submitter.ListSerial();
	}
	if ( state.pending >= 0 ) {
		D3D12_RESOURCE_TRANSITION_BARRIER & queued = batch[state.pending].Transition;
		assert( queued.pResource == &resource && queued.Subresource == subresource );
		if ( queued.StateBefore == after ) {
			Remove( state.pending );
		} else {
			queued.StateAfter = after;
		}
		state.current = after;
		return;
	}
	if ( state.current == after ) {
		return;
	}
	if ( count == BATCH ) {
		Flush();
	}
	D3D12_RESOURCE_BARRIER & barrier = batch[count];
	barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = &resource;
	barrier.Transition.Subresource = subresource;
	barrier.Transition.StateBefore = state.current;
	barrier.Transition.StateAfter = after;
	owners[count] = &state;
	state.pending = static_cast<int16>( count++ );
	state.current = after;
}

// A UAV barrier only follows writes as UAV, and a transition out of UNORDERED_ACCESS waits for them too, so
// where it lands among the transitions of the batch does not matter.
void idD3D12Barriers::Uav( ID3D12Resource & resource ) {
	if ( count == BATCH ) {
		Flush();
	}
	D3D12_RESOURCE_BARRIER & barrier = batch[count];
	barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = &resource;
	owners[count++] = nullptr;
}

D3D12_RESOURCE_STATES idD3D12Barriers::Current( const d3d12ResourceState_t & state ) const {
	return ( state.decays && state.listSerial != submitter.ListSerial() ) ? D3D12_RESOURCE_STATE_COMMON : state.current;
}

// The last entry moves into the hole, so its owner learns its new index.
void idD3D12Barriers::Remove( int index ) {
	owners[index]->pending = -1;
	count--;
	if ( index != count ) {
		batch[index] = batch[count];
		owners[index] = owners[count];
		if ( owners[index] != nullptr ) {
			owners[index]->pending = static_cast<int16>( index );
		}
	}
}

void idD3D12Barriers::Flush() {
	if ( count == 0 ) {
		return;
	}
	submitter.List().ResourceBarrier( static_cast<UINT>( count ), batch.data() );
	issued += count;
	Discard();
}

void idD3D12Barriers::Discard() {
	for ( d3d12ResourceState_t * owner : std::span( owners.data(), static_cast<size_t>( count ) ) ) {
		if ( owner != nullptr ) {
			owner->pending = -1;
		}
	}
	count = 0;
}

idD3D12Uploader::idD3D12Uploader( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12UploadPages & pages, idD3D12Barriers & batch,
	idD3D12Graveyard & graves ) : device( owner ),
								  submitter( submit ),
								  staging( pages ),
								  barriers( batch ),
								  graveyard( graves ) {
}

std::optional<d3d12UploadSpan_t> idD3D12Uploader::Stage( uint64 bytes, uint64 align ) {
	bytesThisFrame += bytes;
	if ( bytes <= PIECE ) {
		return Room( bytes, align );
	}
	// only the biggest texture levels: simpler than cutting compressed rows into ring pieces
	idComPtr<ID3D12Resource> buffer = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ,
		L"doom3 staging (one large copy)" );
	const D3D12_RANGE nothingRead = { 0, 0 };
	void * mapped = nullptr;
	if ( !buffer || !device.Check( buffer->Map( 0, &nothingRead, &mapped ), "Map (large staging buffer)" ) ) {
		return std::nullopt;
	}
	const d3d12UploadSpan_t span = { static_cast<byte *>( mapped ), buffer->GetGPUVirtualAddress(), buffer.Get(), 0 };
	graveyard.Bury( std::move( buffer ) ); // tagged with the open list, which records the copy
	return span;
}

std::optional<d3d12UploadSpan_t> idD3D12Uploader::Room( uint64 bytes, uint64 align ) {
	while ( !inFrame ) {
		if ( const std::optional<d3d12UploadSpan_t> span = staging.TryAllocate( bytes, align ) ) {
			return span;
		}
		submitter.SubmitChunk();
		const uint64 oldest = staging.OldestFence();
		if ( oldest == 0 ) {
			break; // nothing to wait for: a span bigger than a page
		}
		submitter.WaitFor( oldest );
	}
	return staging.Allocate( bytes, align );
}

void idD3D12Uploader::Pace( uint64 bytes ) {
	if ( paceList != submitter.ListSerial() ) {
		paceList = submitter.ListSerial();
		bytesInList = 0;
	}
	bytesInList += bytes;
	if ( bytesInList >= PIECE ) {
		submitter.SubmitChunk();
	}
}

bool idD3D12Uploader::InGraph() const {
	return graph != nullptr && !graph->Recording();
}

// A new list after a submit finds the buffer back in COMMON, so each piece transitions again.
void idD3D12Uploader::BufferRange( ID3D12Resource & buffer, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES useState,
	uint64 offset, std::span<const byte> bytes ) {
	if ( InGraph() ) {
		GraphBufferRange( buffer, state, useState, offset, bytes );
		return;
	}
	for ( size_t done = 0; done < bytes.size(); ) {
		const size_t piece = Min( bytes.size() - done, static_cast<size_t>( PIECE ) );
		const std::optional<d3d12UploadSpan_t> span = Stage( piece, BUFFER_COPY_ALIGN );
		if ( !span ) {
			return;
		}
		memcpy( span->cpu, bytes.data() + done, piece );
		barriers.Transition( buffer, state, D3D12_RESOURCE_STATE_COPY_DEST );
		barriers.Flush();
		submitter.List().CopyBufferRegion( &buffer, offset + done, span->buffer, span->offset, piece );
		done += piece;
		if ( done == bytes.size() ) {
			barriers.Transition( buffer, state, useState );
		}
		Pace( piece );
	}
}

// The pieces are staged now; the pass copies them and leaves the buffer in useState.
void idD3D12Uploader::GraphBufferRange( ID3D12Resource & buffer, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES useState,
	uint64 offset, std::span<const byte> bytes ) {
	std::vector<std::pair<d3d12UploadSpan_t, uint64>> pieces;
	for ( size_t done = 0; done < bytes.size(); ) {
		const size_t piece = Min( bytes.size() - done, static_cast<size_t>( PIECE ) );
		const std::optional<d3d12UploadSpan_t> span = Stage( piece, BUFFER_COPY_ALIGN );
		if ( !span ) {
			return;
		}
		memcpy( span->cpu, bytes.data() + done, piece );
		pieces.emplace_back( *span, piece );
		done += piece;
	}
	const d3d12GraphResource_t target = graph->Import( "upload", { &buffer, &state } );
	graph->AddPass( "upload", d3d12GraphPass_t::COPY, { { target, d3d12GraphAccess_t::COPY_DEST } }, [this, &buffer, &state, useState, offset, pieces = std::move( pieces )]( idD3D12GraphContext & context ) {
			uint64 at = offset;
			for ( const auto & [span, piece] : pieces ) {
				context.List().CopyBufferRegion( &buffer, at, span.buffer, span.offset, piece );
				at += piece;
			}
			barriers.Transition( buffer, state, useState ); }, true );
	graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
	Pace( bytes.size() );
}

// Consecutive copies into a texture need no barrier between them: it stays in COPY_DEST until a bind.
void idD3D12Uploader::TextureRegion( ID3D12Resource & texture, d3d12ResourceState_t & state, UINT subresource, const d3d12UploadSpan_t & span,
	const D3D12_SUBRESOURCE_FOOTPRINT & footprint, UINT rows ) {
	if ( InGraph() ) {
		const d3d12GraphResource_t target = graph->Import( "upload", { &texture, &state } );
		graph->AddPass( "upload", d3d12GraphPass_t::COPY, { { target, d3d12GraphAccess_t::COPY_DEST } }, [&texture, subresource, span, footprint]( idD3D12GraphContext & context ) { CopyTexture( context.List(), texture, subresource, span, footprint ); }, true );
		graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
	} else {
		barriers.Transition( texture, state, D3D12_RESOURCE_STATE_COPY_DEST );
		barriers.Flush();
		CopyTexture( submitter.List(), texture, subresource, span, footprint );
	}
	Pace( static_cast<uint64>( footprint.RowPitch ) * rows );
}
