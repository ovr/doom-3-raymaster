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

void CopySubresource( ID3D12GraphicsCommandList4 & list, ID3D12Resource & target, UINT targetSubresource, ID3D12Resource & source,
	UINT sourceSubresource ) {
	D3D12_TEXTURE_COPY_LOCATION destination = {};
	destination.pResource = &target;
	destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	destination.SubresourceIndex = targetSubresource;
	D3D12_TEXTURE_COPY_LOCATION from = {};
	from.pResource = &source;
	from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	from.SubresourceIndex = sourceSubresource;
	list.CopyTextureRegion( &destination, 0, 0, 0, &from, nullptr );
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

d3d12EnhancedState_t D3D12_EnhancedState( D3D12_RESOURCE_STATES state, bool before, bool fresh ) {
	if ( state == D3D12_RESOURCE_STATE_COMMON ) {
		if ( before && fresh ) {
			return { D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_LAYOUT_COMMON };
		}
		// any work COMMON allows: a legacy barrier (an External library's) takes it from there, or the texture is new
		return { D3D12_BARRIER_SYNC_ALL,
			D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST,
			D3D12_BARRIER_LAYOUT_COMMON };
	}
	constexpr D3D12_BARRIER_SYNC SHADING = D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_RAYTRACING;
	uint32 sync = 0;
	uint32 access = 0;
	const auto add = [&]( D3D12_RESOURCE_STATES bits, uint32 syncBits, uint32 accessBits ) {
		if ( ( state & bits ) != 0 ) {
			sync |= syncBits;
			access |= accessBits;
		}
	};
	add( D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_BARRIER_SYNC_DRAW | SHADING,
		D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER );
	add( D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_BARRIER_SYNC_INDEX_INPUT, D3D12_BARRIER_ACCESS_INDEX_BUFFER );
	add( D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET );
	add( D3D12_RESOURCE_STATE_UNORDERED_ACCESS, SHADING | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS );
	add( D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE );
	add( D3D12_RESOURCE_STATE_DEPTH_READ, D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ );
	add( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_SYNC_NON_PIXEL_SHADING | D3D12_BARRIER_SYNC_RAYTRACING,
		D3D12_BARRIER_ACCESS_SHADER_RESOURCE );
	add( D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE );
	add( D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT, D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT );
	add( D3D12_RESOURCE_STATE_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST );
	add( D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_SOURCE );
	add( D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_DEST );
	add( D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_SOURCE );
	add( D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
		D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_RAYTRACING,
		D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE );
	const bool shaderResource = ( access & D3D12_BARRIER_ACCESS_SHADER_RESOURCE ) != 0;
	D3D12_BARRIER_LAYOUT layout = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
	if ( ( state & D3D12_RESOURCE_STATE_RENDER_TARGET ) != 0 ) {
		layout = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
	} else if ( ( state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS ) != 0 ) {
		layout = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
	} else if ( ( state & D3D12_RESOURCE_STATE_DEPTH_WRITE ) != 0 ) {
		layout = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
	} else if ( ( state & D3D12_RESOURCE_STATE_DEPTH_READ ) != 0 ) {
		layout = shaderResource ? D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ : D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ;
	} else if ( ( state & D3D12_RESOURCE_STATE_COPY_DEST ) != 0 ) {
		layout = D3D12_BARRIER_LAYOUT_COPY_DEST;
	} else if ( ( state & D3D12_RESOURCE_STATE_RESOLVE_DEST ) != 0 ) {
		layout = D3D12_BARRIER_LAYOUT_RESOLVE_DEST;
	} else if ( ( state & D3D12_RESOURCE_STATE_RESOLVE_SOURCE ) != 0 ) {
		layout = D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE;
	} else if ( ( state & D3D12_RESOURCE_STATE_COPY_SOURCE ) != 0 ) {
		layout = shaderResource ? D3D12_BARRIER_LAYOUT_GENERIC_READ : D3D12_BARRIER_LAYOUT_COPY_SOURCE;
	}
	return { static_cast<D3D12_BARRIER_SYNC>( sync ), static_cast<D3D12_BARRIER_ACCESS>( access ), layout };
}

bool D3D12_BarrierFreeAfterList( D3D12_RESOURCE_STATES after ) {
	constexpr D3D12_RESOURCE_STATES FREE = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER
		| D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
		| D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE;
	return after != D3D12_RESOURCE_STATE_COMMON && ( after & ~FREE ) == 0;
}

// RG6: a compute queue syncs on no graphics stage; the shading of a state there is compute shading.
D3D12_BARRIER_SYNC D3D12_ComputeSync( D3D12_BARRIER_SYNC sync ) {
	constexpr uint32 COMPUTE = D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_COPY
		| D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW
		| D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE
		| D3D12_BARRIER_SYNC_SPLIT;
	const uint32 bits = static_cast<uint32>( sync );
	const uint32 graphics = bits & ~COMPUTE;
	return static_cast<D3D12_BARRIER_SYNC>( ( bits & COMPUTE ) | ( ( graphics != 0 ) ? D3D12_BARRIER_SYNC_COMPUTE_SHADING : 0u ) );
}

D3D12_GLOBAL_BARRIER D3D12_EnhancedUavBarrier() {
	return { D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL,
		D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE,
		D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ
			| D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE };
}

D3D12_RESOURCE_STATES D3D12_WrittenTextureState( const idD3D12Device & device, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES initial ) {
	state.decays = device.UncompressedTargets();
	state.current = state.decays ? D3D12_RESOURCE_STATE_COMMON : D3D12_CreatedTextureState( device, initial );
	return state.current;
}

D3D12_RESOURCE_STATES D3D12_CreatedTextureState( const idD3D12Device & device, D3D12_RESOURCE_STATES wanted ) {
	return device.EnhancedBarriers() ? D3D12_RESOURCE_STATE_COMMON : wanted;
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
	const bool fromUndefined = std::exchange( state.undefined, false );
	if ( state.split >= 0 ) {
		EndSplit( state ); // current is the split's after
	}
	bool decayed = false;
	if ( state.decays && state.listSerial != submitter.ListSerial() ) {
		assert( state.pending < 0 );
		state.current = D3D12_RESOURCE_STATE_COMMON;
		state.listSerial = submitter.ListSerial();
		decayed = true;
	}
	if ( decayed && enhanced && D3D12_BarrierFreeAfterList( after ) && !fromUndefined ) {
		state.current = after; // RG4: the work of earlier lists is done and flushed
		return;
	}
	if ( state.pending >= 0 ) {
		assert( !fromUndefined );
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
	if ( state.current == after && !fromUndefined ) {
		return;
	}
	D3D12_RESOURCE_BARRIER & barrier = Push( &state );
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = &resource;
	barrier.Transition.Subresource = subresource;
	barrier.Transition.StateBefore = state.current;
	barrier.Transition.StateAfter = after;
	bySource[static_cast<size_t>( source )]++;
	fresh[count - 1] = decayed;
	shared[count - 1] = state.decays;
	undefined[count - 1] = fromUndefined;
	state.pending = static_cast<int16>( count - 1 );
	state.current = after;
}

D3D12_RESOURCE_BARRIER & idD3D12Barriers::Push( d3d12ResourceState_t * owner ) {
	if ( count == BATCH ) {
		Flush();
	}
	owners[count] = owner;
	fresh[count] = false;
	shared[count] = false;
	undefined[count] = false;
	deactivated[count] = false;
	D3D12_RESOURCE_BARRIER & barrier = batch[count++];
	barrier = {};
	return barrier;
}

// A decaying resource the list has not used yet is in COMMON there, which its first use leaves with no barrier.
bool idD3D12Barriers::BeginSplit( ID3D12Resource & resource, d3d12ResourceState_t & state, D3D12_RESOURCE_STATES after, UINT subresource ) {
	if ( ( state.decays && state.listSerial != submitter.ListSerial() ) || state.pending >= 0 || state.split >= 0 || state.current == after || state.undefined
		|| numSplits == BATCH ) {
		return false;
	}
	D3D12_RESOURCE_BARRIER & barrier = Push( nullptr );
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
	barrier.Transition.pResource = &resource;
	barrier.Transition.Subresource = subresource;
	barrier.Transition.StateBefore = state.current;
	barrier.Transition.StateAfter = after;
	shared[count - 1] = state.decays;
	splits[numSplits] = { &resource, &state, subresource, state.current };
	state.split = static_cast<int16>( numSplits++ );
	state.current = after;
	splitsBegun++;
	bySource[static_cast<size_t>( source )]++;
	return true;
}

// Begun in the batch still queued: a plain transition, which the next one of the resource may fold into.
// The last open split moves into the hole, so its state learns its new index.
void idD3D12Barriers::EndSplit( d3d12ResourceState_t & state ) {
	const split_t open = splits[state.split];
	int begun = count;
	while ( begun-- > 0 ) {
		const D3D12_RESOURCE_BARRIER & queued = batch[begun];
		if ( queued.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY && queued.Transition.pResource == open.resource
			&& queued.Transition.Subresource == open.subresource ) {
			break;
		}
	}
	if ( begun >= 0 ) {
		batch[begun].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
		owners[begun] = &state;
		state.pending = static_cast<int16>( begun );
	} else {
		D3D12_RESOURCE_BARRIER & barrier = Push( nullptr );
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
		barrier.Transition.pResource = open.resource;
		barrier.Transition.Subresource = open.subresource;
		barrier.Transition.StateBefore = open.before;
		barrier.Transition.StateAfter = state.current;
		shared[count - 1] = state.decays;
	}
	const int index = state.split;
	state.split = -1;
	if ( index != --numSplits ) {
		splits[index] = splits[numSplits];
		splits[index].state->split = static_cast<int16>( index );
	}
}

void idD3D12Barriers::EndSplits() {
	while ( numSplits > 0 ) {
		EndSplit( *splits[numSplits - 1].state );
	}
}

void idD3D12Barriers::Aliasing( ID3D12Resource * before, ID3D12Resource & after ) {
	if ( enhanced ) {
		Flush();
		return;
	}
	D3D12_RESOURCE_BARRIER & barrier = Push( nullptr );
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
	barrier.Aliasing.pResourceBefore = before;
	barrier.Aliasing.pResourceAfter = &after;
}

// A decaying resource this list has not used has nothing to wait for: the lists before it are done.
void idD3D12Barriers::Deactivate( ID3D12Resource & resource, d3d12ResourceState_t & state, UINT subresource ) {
	if ( !enhanced || state.undefined ) { // a second resource over another part of its memory
		return;
	}
	if ( state.split >= 0 ) {
		EndSplit( state );
	}
	if ( state.pending >= 0 ) {
		Flush();
	}
	if ( !( state.decays && state.listSerial != submitter.ListSerial() ) ) {
		D3D12_RESOURCE_BARRIER & barrier = Push( nullptr );
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = &resource;
		barrier.Transition.Subresource = subresource;
		barrier.Transition.StateBefore = state.current;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
		shared[count - 1] = state.decays;
		deactivated[count - 1] = true;
	}
	state.current = D3D12_RESOURCE_STATE_COMMON;
	state.undefined = true;
}

// A UAV barrier only follows writes as UAV, and a transition out of UNORDERED_ACCESS waits for them too, so
// where it lands among the transitions of the batch does not matter.
void idD3D12Barriers::Uav( ID3D12Resource & resource ) {
	D3D12_RESOURCE_BARRIER & barrier = Push( nullptr );
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = &resource;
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
	if ( capture != nullptr ) {
		capture->steps.push_back( { static_cast<uint32>( capture->barriers.size() ), static_cast<uint32>( count ), nullptr } );
		for ( int i = 0; i < count; i++ ) {
			capture->barriers.push_back( batch[i] );
			capture->flags.push_back( static_cast<uint8>( ( fresh[i] ? d3d12BarrierRecord_t::FRESH : 0 ) | ( shared[i] ? d3d12BarrierRecord_t::SHARED : 0 )
				| ( undefined[i] ? d3d12BarrierRecord_t::UNDEFINED : 0 ) | ( deactivated[i] ? d3d12BarrierRecord_t::DEACTIVATED : 0 ) ) );
		}
	} else if ( enhanced ) {
		FlushEnhanced( submitter.List() );
	} else {
		submitter.List().ResourceBarrier( static_cast<UINT>( count ), batch.data() );
	}
	issued += count;
	ClearBatch();
}

void idD3D12Barriers::CaptureDiscard( ID3D12Resource & resource ) {
	assert( capture != nullptr && count == 0 );
	capture->steps.push_back( { static_cast<uint32>( capture->barriers.size() ), 0, &resource } );
}

void idD3D12Barriers::Record( ID3D12GraphicsCommandList4 & list, const d3d12BarrierRecord_t & record ) const {
	idComPtr<ID3D12GraphicsCommandList7> enhancedList;
	if ( enhanced && FAILED( list.QueryInterface( IID_PPV_ARGS( &enhancedList ) ) ) ) {
		return;
	}
	for ( const d3d12BarrierRecord_t::step_t & step : record.steps ) {
		if ( step.count > 0 ) {
			const std::span<const D3D12_RESOURCE_BARRIER> legacy( record.barriers.data() + step.first, step.count );
			if ( enhanced ) {
				RecordEnhanced( *enhancedList.Get(), legacy, record.flags.data() + step.first, compute );
			} else {
				list.ResourceBarrier( step.count, legacy.data() );
			}
		}
		if ( step.discard != nullptr ) {
			list.DiscardResource( step.discard, nullptr );
		}
	}
}

void idD3D12Barriers::RecordUav( ID3D12GraphicsCommandList4 & list, ID3D12Resource & resource ) const {
	if ( !enhanced ) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = &resource;
		list.ResourceBarrier( 1, &barrier );
		return;
	}
	idComPtr<ID3D12GraphicsCommandList7> enhancedList;
	if ( SUCCEEDED( list.QueryInterface( IID_PPV_ARGS( &enhancedList ) ) ) ) {
		const D3D12_GLOBAL_BARRIER global = D3D12_EnhancedUavBarrier();
		D3D12_BARRIER_GROUP group = { D3D12_BARRIER_TYPE_GLOBAL, 1 };
		group.pGlobalBarriers = &global;
		enhancedList->Barrier( 1, &group );
	}
}

void idD3D12Barriers::ClearBatch() {
	for ( d3d12ResourceState_t * owner : std::span( owners.data(), static_cast<size_t>( count ) ) ) {
		if ( owner != nullptr ) {
			owner->pending = -1;
		}
	}
	count = 0;
}

void idD3D12Barriers::FlushEnhanced( ID3D12GraphicsCommandList4 & list ) {
	if ( &list != list7Of ) {
		list7.Reset();
		list7Of = SUCCEEDED( list.QueryInterface( IID_PPV_ARGS( &list7 ) ) ) ? &list : nullptr;
	}
	if ( !list7 ) {
		return;
	}
	std::array<uint8, BATCH> flags;
	for ( int i = 0; i < count; i++ ) {
		flags[i] = static_cast<uint8>( ( fresh[i] ? d3d12BarrierRecord_t::FRESH : 0 ) | ( shared[i] ? d3d12BarrierRecord_t::SHARED : 0 )
			| ( undefined[i] ? d3d12BarrierRecord_t::UNDEFINED : 0 ) | ( deactivated[i] ? d3d12BarrierRecord_t::DEACTIVATED : 0 ) );
	}
	RecordEnhanced( *list7.Get(), std::span( batch.data(), static_cast<size_t>( count ) ), flags.data(), compute );
}

// One group per kind, each in the batch's order, so a split's end comes before the transition after it.
void idD3D12Barriers::RecordEnhanced( ID3D12GraphicsCommandList7 & list, std::span<const D3D12_RESOURCE_BARRIER> queued, const uint8 * flags, bool onCompute ) {
	assert( queued.size() <= BATCH );
	std::array<D3D12_TEXTURE_BARRIER, BATCH> textures;
	std::array<D3D12_BUFFER_BARRIER, BATCH> buffers;
	std::array<D3D12_GLOBAL_BARRIER, BATCH> globals;
	UINT numTextures = 0;
	UINT numBuffers = 0;
	UINT numGlobals = 0;
	for ( size_t i = 0; i < queued.size(); i++ ) {
		const D3D12_RESOURCE_BARRIER & legacy = queued[i];
		if ( legacy.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ) {
			globals[numGlobals++] = D3D12_EnhancedUavBarrier();
			continue;
		}
		const bool isFresh = ( flags[i] & d3d12BarrierRecord_t::FRESH ) != 0;
		const bool isShared = ( flags[i] & d3d12BarrierRecord_t::SHARED ) != 0;
		const bool isUndefined = ( flags[i] & d3d12BarrierRecord_t::UNDEFINED ) != 0;
		const bool isDeactivated = ( flags[i] & d3d12BarrierRecord_t::DEACTIVATED ) != 0;
		const D3D12_RESOURCE_TRANSITION_BARRIER & transition = legacy.Transition;
		const d3d12EnhancedState_t before = D3D12_EnhancedState( transition.StateBefore, true, isFresh );
		d3d12EnhancedState_t after = D3D12_EnhancedState( transition.StateAfter, false, false );
		const D3D12_BARRIER_SYNC syncBefore = ( legacy.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY ) ? D3D12_BARRIER_SYNC_SPLIT : before.sync;
		D3D12_BARRIER_SYNC syncAfter = ( legacy.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY ) ? D3D12_BARRIER_SYNC_SPLIT : after.sync;
		if ( isDeactivated ) { // whatever comes next waits for it
			after = { D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_LAYOUT_UNDEFINED };
			syncAfter = D3D12_BARRIER_SYNC_ALL;
		}
		if ( transition.pResource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ) {
			D3D12_BUFFER_BARRIER & buffer = buffers[numBuffers++];
			buffer = { syncBefore, syncAfter, before.access, after.access, transition.pResource, 0, UINT64_MAX };
			if ( isUndefined && !isFresh ) { // deactivated in this list, which left it with no access
				buffer.SyncBefore = D3D12_BARRIER_SYNC_ALL;
				buffer.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
			}
			continue;
		}
		D3D12_TEXTURE_BARRIER & texture = textures[numTextures++];
		texture = {};
		texture.SyncBefore = syncBefore;
		texture.SyncAfter = syncAfter;
		texture.AccessBefore = before.access;
		texture.AccessAfter = after.access;
		texture.LayoutBefore = isShared ? D3D12_BARRIER_LAYOUT_COMMON : before.layout;
		texture.LayoutAfter = ( isShared && !isDeactivated ) ? D3D12_BARRIER_LAYOUT_COMMON : after.layout;
		if ( isUndefined ) { // what the memory held is gone: the deactivation waited for it, nothing to keep
			texture.SyncBefore = D3D12_BARRIER_SYNC_ALL;
			texture.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
			texture.LayoutBefore = D3D12_BARRIER_LAYOUT_UNDEFINED;
			texture.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
		}
		texture.pResource = transition.pResource;
		// NumMipLevels 0: IndexOrFirstMipLevel is a subresource index, all of them when it is 0xffffffff
		texture.Subresources.IndexOrFirstMipLevel = transition.Subresource;
	}
	if ( onCompute ) {
		for ( D3D12_TEXTURE_BARRIER & texture : std::span( textures.data(), numTextures ) ) {
			texture.SyncBefore = D3D12_ComputeSync( texture.SyncBefore );
			texture.SyncAfter = D3D12_ComputeSync( texture.SyncAfter );
		}
		for ( D3D12_BUFFER_BARRIER & buffer : std::span( buffers.data(), numBuffers ) ) {
			buffer.SyncBefore = D3D12_ComputeSync( buffer.SyncBefore );
			buffer.SyncAfter = D3D12_ComputeSync( buffer.SyncAfter );
		}
	}
	std::array<D3D12_BARRIER_GROUP, 3> groups;
	UINT numGroups = 0;
	if ( numTextures > 0 ) {
		groups[numGroups] = { D3D12_BARRIER_TYPE_TEXTURE, numTextures };
		groups[numGroups++].pTextureBarriers = textures.data();
	}
	if ( numBuffers > 0 ) {
		groups[numGroups] = { D3D12_BARRIER_TYPE_BUFFER, numBuffers };
		groups[numGroups++].pBufferBarriers = buffers.data();
	}
	if ( numGlobals > 0 ) {
		groups[numGroups] = { D3D12_BARRIER_TYPE_GLOBAL, numGlobals };
		groups[numGroups++].pGlobalBarriers = globals.data();
	}
	list.Barrier( numGroups, groups.data() );
}

void idD3D12Barriers::Discard() {
	ClearBatch();
	for ( const split_t & open : std::span( splits.data(), static_cast<size_t>( numSplits ) ) ) {
		open.state->split = -1;
	}
	numSplits = 0;
}

idD3D12ComputeQueue::idD3D12ComputeQueue( const idD3D12Device & owner, idD3D12Queue & directQueue ) : direct( directQueue ),
																									  queue( owner, D3D12_COMMAND_LIST_TYPE_COMPUTE ),
																									  stream( owner, queue, &directQueue ),
																									  barriers( *this ) {
	barriers.SetCompute( true );
}

ID3D12GraphicsCommandList4 & idD3D12ComputeQueue::List() {
	if ( stream.IsOpen() ) {
		return stream.List();
	}
	ID3D12GraphicsCommandList4 & list = stream.Open();
	if ( bindings ) {
		bindings( list );
	}
	return list;
}

uint64 idD3D12ComputeQueue::SubmitChunk() {
	assert( false );
	return Submit();
}

void idD3D12ComputeQueue::WaitFor( uint64 fence ) {
	assert( false );
	direct.Wait( fence );
}

void idD3D12ComputeQueue::WaitIdle() {
	assert( false );
	queue.Wait( Submit() );
}

uint64 idD3D12ComputeQueue::Submit() {
	if ( !stream.IsOpen() ) {
		return 0;
	}
	barriers.EndSplits();
	barriers.Flush();
	queue.WaitOn( direct, forkFence );
	lists++;
	return stream.CloseAndExecute();
}

void idD3D12ComputeQueue::Join( uint64 value ) {
	if ( value > 0 ) {
		direct.WaitOn( queue, value );
	}
}

void idD3D12ComputeQueue::Abandon() {
	barriers.Discard();
	stream.Abandon();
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
	if ( bytesInList >= PIECE && !Recording() ) { // a pass that records submits its own list (SubmitList)
		submitter.SubmitChunk();
	}
}

bool idD3D12Uploader::InGraph() const {
	return graph != nullptr && !graph->Recording();
}

bool idD3D12Uploader::Recording() const {
	return graph != nullptr && graph->Recording();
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
		const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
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
	const idD3D12ParallelPasses serial( *graph, false ); // it transitions through the shared batch
	// the state as the graph holds it: a buffer that dies before the pass runs leaves the owner's to the new one
	graph->AddPass( "upload", d3d12GraphPass_t::COPY, { { target, d3d12GraphAccess_t::COPY_DEST } }, [this, &buffer, target, useState, offset, pieces = std::move( pieces )]( idD3D12GraphContext & context ) {
			uint64 at = offset;
			for ( const auto & [span, piece] : pieces ) {
				context.List().CopyBufferRegion( &buffer, at, span.buffer, span.offset, piece );
				at += piece;
			}
			const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
			barriers.Transition( buffer, context.State( target ), useState ); }, true );
	graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
	Pace( bytes.size() );
}

// Consecutive copies into a texture need no barrier between them: it stays in COPY_DEST until a bind.
void idD3D12Uploader::TextureRegion( ID3D12Resource & texture, d3d12ResourceState_t & state, UINT subresource, const d3d12UploadSpan_t & span,
	const D3D12_SUBRESOURCE_FOOTPRINT & footprint, UINT rows ) {
	if ( InGraph() ) {
		const d3d12GraphResource_t target = graph->Import( "upload", { &texture, &state } );
		const idD3D12ParallelPasses serial( *graph, false ); // with the buffers' uploads, out of a run's segments
		graph->AddPass( "upload", d3d12GraphPass_t::COPY, { { target, d3d12GraphAccess_t::COPY_DEST } }, [&texture, subresource, span, footprint]( idD3D12GraphContext & context ) { CopyTexture( context.List(), texture, subresource, span, footprint ); }, true );
		graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
	} else {
		const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
		barriers.Transition( texture, state, D3D12_RESOURCE_STATE_COPY_DEST );
		barriers.Flush();
		CopyTexture( submitter.List(), texture, subresource, span, footprint );
	}
	Pace( static_cast<uint64>( footprint.RowPitch ) * rows );
}

void idD3D12Uploader::TextureCopy( ID3D12Resource & target, d3d12ResourceState_t & targetState, UINT targetSubresource, ID3D12Resource & source,
	d3d12ResourceState_t & sourceState, UINT sourceSubresource ) {
	if ( InGraph() ) {
		const d3d12GraphResource_t to = graph->Import( "texture levels", { &target, &targetState } );
		const d3d12GraphResource_t from = graph->Import( "texture levels", { &source, &sourceState } );
		const idD3D12ParallelPasses serial( *graph, false );
		graph->AddPass( "texture levels", d3d12GraphPass_t::COPY, { { to, d3d12GraphAccess_t::COPY_DEST }, { from, d3d12GraphAccess_t::COPY_SOURCE } }, [&target, &source, targetSubresource, sourceSubresource]( idD3D12GraphContext & context ) { CopySubresource( context.List(), target, targetSubresource, source, sourceSubresource ); }, true );
		graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
	} else {
		const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
		barriers.Transition( target, targetState, D3D12_RESOURCE_STATE_COPY_DEST );
		barriers.Transition( source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE );
		barriers.Flush();
		CopySubresource( submitter.List(), target, targetSubresource, source, sourceSubresource );
	}
}
