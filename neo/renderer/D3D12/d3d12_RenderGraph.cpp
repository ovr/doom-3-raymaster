// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include <string>

#include "../tr_local.h"
#include "d3d12_RenderGraph.h"

namespace {

constexpr uint64 PARM_ALIGN = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr DXGI_FORMAT DEPTH_RESOURCE = DXGI_FORMAT_R24G8_TYPELESS;
constexpr DXGI_FORMAT DEPTH_VIEW = DXGI_FORMAT_D24_UNORM_S8_UINT;
constexpr DXGI_FORMAT DEPTH_SHADER_VIEW = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
constexpr DXGI_FORMAT STENCIL_SHADER_VIEW = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
constexpr float POISON_COLOR[4] = { 64.0f, 0.0f, 64.0f, 1.0f }; // magenta in UNORM, far brighter in float
constexpr float POISON_DEPTH = 0.5f;
constexpr UINT8 POISON_STENCIL = 0x5a;

[[nodiscard]] std::wstring DebugName( const char * name ) {
	std::wstring wide = L"doom3 ";
	for ( const char * c = name; *c != '\0'; c++ ) {
		wide.push_back( static_cast<wchar_t>( static_cast<unsigned char>( *c ) ) );
	}
	return wide;
}

[[nodiscard]] D3D12_RESOURCE_DESC ResourceDesc( const idD3D12Device & device, const d3d12PoolDesc_t & desc ) {
	D3D12_RESOURCE_DESC resource = {};
	resource.Width = desc.width;
	resource.Height = desc.height;
	resource.DepthOrArraySize = 1;
	resource.MipLevels = desc.mips;
	resource.Format = desc.format;
	resource.SampleDesc.Count = 1;
	resource.Flags = ( desc.renderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE )
		| ( desc.unorderedAccess ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE )
		| ( desc.depthStencil ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE );
	switch ( desc.kind ) {
		case d3d12PoolDesc_t::kind_t::TEXTURE_2D:
			resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			if ( !desc.depthStencil ) { // a depth never has simultaneous access
				resource.Flags = D3D12_WrittenTextureFlags( device, resource.Flags );
			}
			break;
		case d3d12PoolDesc_t::kind_t::TEXTURE_3D:
			resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
			resource.DepthOrArraySize = desc.depth;
			resource.Flags = D3D12_WrittenTextureFlags( device, resource.Flags );
			break;
		case d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE:
			resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			[[fallthrough]];
		case d3d12PoolDesc_t::kind_t::BUFFER:
			resource.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			resource.Height = 1;
			resource.MipLevels = 1;
			resource.Format = DXGI_FORMAT_UNKNOWN;
			resource.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			break;
	}
	return resource;
}

// mip UINT16_MAX: every mip.
[[nodiscard]] D3D12_SHADER_RESOURCE_VIEW_DESC ShaderView( const d3d12PoolDesc_t & desc, uint16 mip ) {
	const bool all = ( mip == d3d12GraphUse_t::ALL_MIPS );
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = desc.format;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	switch ( desc.kind ) {
		case d3d12PoolDesc_t::kind_t::TEXTURE_2D:
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Texture2D.MostDetailedMip = all ? 0 : mip;
			view.Texture2D.MipLevels = all ? desc.mips : 1;
			break;
		case d3d12PoolDesc_t::kind_t::TEXTURE_3D:
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
			view.Texture3D.MostDetailedMip = all ? 0 : mip;
			view.Texture3D.MipLevels = all ? desc.mips : 1;
			break;
		case d3d12PoolDesc_t::kind_t::BUFFER:
		case d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE: // its view is made by CreateViews
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = desc.width / 4;
			view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			break;
	}
	return view;
}

[[nodiscard]] D3D12_UNORDERED_ACCESS_VIEW_DESC AccessView( const d3d12PoolDesc_t & desc, uint16 mip ) {
	D3D12_UNORDERED_ACCESS_VIEW_DESC view = {};
	view.Format = desc.format;
	switch ( desc.kind ) {
		case d3d12PoolDesc_t::kind_t::TEXTURE_2D:
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			view.Texture2D.MipSlice = mip;
			break;
		case d3d12PoolDesc_t::kind_t::TEXTURE_3D:
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
			view.Texture3D.MipSlice = mip;
			view.Texture3D.WSize = UINT_MAX; // every slice of the mip
			break;
		case d3d12PoolDesc_t::kind_t::BUFFER:
		case d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE: // never made
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			view.Buffer.NumElements = desc.width / 4;
			view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			break;
	}
	return view;
}

[[nodiscard]] constexpr bool Writes( d3d12GraphAccess_t access ) {
	return access == d3d12GraphAccess_t::UAV || access == d3d12GraphAccess_t::RTV || access == d3d12GraphAccess_t::COPY_DEST
		|| access == d3d12GraphAccess_t::AS_WRITE || access == d3d12GraphAccess_t::DEPTH_WRITE;
}

[[nodiscard]] constexpr bool Reads( const d3d12GraphUse_t & use ) {
	const d3d12GraphAccess_t access = use.access;
	return use.loads || access == d3d12GraphAccess_t::SRV || access == d3d12GraphAccess_t::UAV || access == d3d12GraphAccess_t::COPY_SOURCE
		|| access == d3d12GraphAccess_t::AS_READ || access == d3d12GraphAccess_t::DEPTH_READ || access == d3d12GraphAccess_t::VERTEX
		|| access == d3d12GraphAccess_t::INDEX || access == d3d12GraphAccess_t::INDIRECT;
}

[[nodiscard]] constexpr bool IsStructureAccess( d3d12GraphAccess_t access ) {
	return access == d3d12GraphAccess_t::AS_READ || access == d3d12GraphAccess_t::AS_WRITE;
}

// RG6: what a compute list may take a resource to for an access: no pixel shader resource, no depth.
[[nodiscard]] constexpr D3D12_RESOURCE_STATES ComputeQueueState( D3D12_RESOURCE_STATES state ) {
	constexpr D3D12_RESOURCE_STATES GRAPHICS = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ
		| D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER;
	return ( ( state & GRAPHICS ) != 0 ) ? ( ( state & ~GRAPHICS ) | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE ) : state;
}

// RG6: a read state that holds every bit of another read: the resource is read there with no barrier.
[[nodiscard]] constexpr bool Covers( D3D12_RESOURCE_STATES current, D3D12_RESOURCE_STATES wanted ) {
	constexpr D3D12_RESOURCE_STATES READS = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ
		| D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER
		| D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
	return current != D3D12_RESOURCE_STATE_COMMON && ( current & ~READS ) == 0 && ( wanted & ~READS ) == 0 && ( current & wanted ) == wanted;
}

[[nodiscard]] constexpr uint32 Groups( uint32 threads, uint32 groupSize ) {
	return ( groupSize == 0 ) ? 0 : ( threads + groupSize - 1 ) / groupSize;
}

} // namespace

// ---- the pool ----------------------------------------------------------------------------------------------

idD3D12ResourcePool::idD3D12ResourcePool( const idD3D12Device & owner, idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs,
	idD3D12DescriptorPool & rtvs, idD3D12DescriptorPool * dsvs ) : device( owner ),
																   graveyard( graves ),
																   srvPool( srvs ),
																   rtvPool( rtvs ),
																   dsvPool( dsvs ),
																   placed( owner.GraphAliasing() ) {
}

d3d12PooledResource_t * idD3D12ResourcePool::Acquire( const d3d12PoolDesc_t & desc, const char * name ) {
	const bool structure = ( desc.kind == d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE );
	d3d12PooledResource_t * found = ( placed && !structure ) ? AcquirePlaced( desc ) : AcquireCommitted( desc );
	if ( found == nullptr ) {
		return nullptr;
	}
	if ( idStr::Cmp( found->name, name ) != 0 ) {
		found->name = name;
		found->resource->SetName( DebugName( name ).c_str() );
	}
	found->inUse = true;
	return found;
}

const d3d12PooledResource_t * idD3D12ResourcePool::Find( const ID3D12Resource * resource ) const {
	const auto found = std::ranges::find_if( entries, [resource]( const std::unique_ptr<d3d12PooledResource_t> & entry ) { return entry->resource.Get() == resource; } );
	return ( found != entries.end() ) ? found->get() : nullptr;
}

// The first free match in creation order, so two runs hand out the same resources.
d3d12PooledResource_t * idD3D12ResourcePool::AcquireCommitted( const d3d12PoolDesc_t & desc ) {
	for ( const std::unique_ptr<d3d12PooledResource_t> & entry : entries ) {
		if ( !entry->inUse && entry->heap == nullptr && entry->desc == desc ) {
			return entry.get();
		}
	}
	std::unique_ptr<d3d12PooledResource_t> made = Create( desc );
	if ( !made ) {
		return nullptr;
	}
	entries.push_back( std::move( made ) );
	created++;
	return entries.back().get();
}

// The lowest free offset of the first heap with room, so two runs place the same; the resource placed there before
// with the description is taken again.
d3d12PooledResource_t * idD3D12ResourcePool::AcquirePlaced( const d3d12PoolDesc_t & desc ) {
	const D3D12_RESOURCE_ALLOCATION_INFO info = AllocationInfo( desc );
	heap_t * heap = nullptr;
	uint64 offset = 0;
	for ( const std::unique_ptr<heap_t> & candidate : heaps ) {
		if ( const std::optional<uint64> at = Fit( *candidate, info ) ) {
			heap = candidate.get();
			offset = *at;
			break;
		}
	}
	if ( heap == nullptr && ( heap = AddHeap( Max( Max( HEAP_BYTES, std::exchange( nextHeap, 0 ) ), info.SizeInBytes ) ) ) == nullptr ) {
		return nullptr;
	}
	d3d12PooledResource_t * found = nullptr;
	for ( const std::unique_ptr<d3d12PooledResource_t> & entry : entries ) {
		if ( entry->heap == heap->heap.Get() && entry->offset == offset && entry->desc == desc ) {
			assert( !entry->inUse ); // its range was free
			found = entry.get();
			break;
		}
	}
	if ( found == nullptr ) {
		std::unique_ptr<d3d12PooledResource_t> made = Create( desc, heap, offset );
		if ( !made ) {
			return nullptr;
		}
		found = made.get();
		entries.push_back( std::move( made ) );
		created++;
	}
	const std::pair<uint64, uint64> range = { offset, offset + found->bytes };
	heap->taken.insert( std::ranges::upper_bound( heap->taken, range ), range );
	heap->lastUsed = frame;
	Occupy( *heap, *found );
	placedBytes += found->bytes;
	peakPlaced = Max( peakPlaced, placedBytes );
	return found;
}

D3D12_RESOURCE_ALLOCATION_INFO idD3D12ResourcePool::AllocationInfo( const d3d12PoolDesc_t & desc ) {
	for ( const auto & [known, info] : infos ) {
		if ( known == desc ) {
			return info;
		}
	}
	const D3D12_RESOURCE_DESC resourceDesc = ResourceDesc( device, desc );
	infos.emplace_back( desc, device.Get().GetResourceAllocationInfo( 0, 1, &resourceDesc ) );
	return infos.back().second;
}

idD3D12ResourcePool::heap_t * idD3D12ResourcePool::AddHeap( uint64 size ) {
	D3D12_HEAP_DESC desc = {};
	desc.SizeInBytes = size;
	desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
	desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	desc.Flags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED; // tier 2: buffers and textures of every kind
	auto made = std::make_unique<heap_t>();
	if ( !device.Check( device.Get().CreateHeap( &desc, IID_PPV_ARGS( &made->heap ) ), "CreateHeap (render graph)" ) ) {
		return nullptr;
	}
	made->heap->SetName( L"doom3 render graph heap" );
	made->size = size;
	heapBytes += size;
	bytes += size;
	heaps.push_back( std::move( made ) );
	return heaps.back().get();
}

idD3D12ResourcePool::heap_t & idD3D12ResourcePool::HeapOf( const d3d12PooledResource_t & pooled ) {
	const auto found = std::ranges::find_if( heaps, [&pooled]( const std::unique_ptr<heap_t> & heap ) { return heap->heap.Get() == pooled.heap; } );
	assert( found != heaps.end() );
	return **found;
}

std::optional<uint64> idD3D12ResourcePool::Fit( const heap_t & heap, const D3D12_RESOURCE_ALLOCATION_INFO & info ) {
	const auto aligned = [&info]( uint64 at ) { return ( at + info.Alignment - 1 ) & ~( info.Alignment - 1 ); };
	uint64 at = 0;
	for ( const auto & [begin, end] : heap.taken ) {
		if ( aligned( at ) + info.SizeInBytes <= begin ) {
			break;
		}
		at = Max( at, end );
	}
	at = aligned( at );
	return ( at + info.SizeInBytes <= heap.size ) ? std::optional<uint64>( at ) : std::nullopt;
}

// The resource needs nothing when it alone held all of its range since its last use; else it is aliased in.
void idD3D12ResourcePool::Occupy( heap_t & heap, d3d12PooledResource_t & pooled ) {
	const uint64 begin = pooled.offset;
	const uint64 end = pooled.offset + pooled.bytes;
	std::vector<occupant_t> kept;
	kept.reserve( heap.occupants.size() + 2 );
	uint64 covered = begin;
	bool others = false;
	pooled.aliasedFrom.clear();
	for ( const occupant_t & held : heap.occupants ) {
		if ( held.end <= begin || held.offset >= end ) {
			kept.push_back( held );
			continue;
		}
		others |= ( held.serial != pooled.serial ) || held.offset > covered; // another, or memory never used
		covered = Max( covered, held.end );
		if ( held.serial != pooled.serial && held.resource != nullptr && std::ranges::find( pooled.aliasedFrom, held.resource ) == pooled.aliasedFrom.end() ) {
			pooled.aliasedFrom.push_back( held.resource );
		}
		if ( held.offset < begin ) {
			kept.push_back( { held.offset, begin, held.serial, held.resource } );
		}
		if ( held.end > end ) {
			kept.push_back( { end, held.end, held.serial, held.resource } );
		}
	}
	others |= covered < end;
	kept.push_back( { begin, end, pooled.serial, &pooled } );
	std::ranges::sort( kept, {}, &occupant_t::offset );
	heap.occupants = std::move( kept );
	pooled.activate = others;
}

std::unique_ptr<d3d12PooledResource_t> idD3D12ResourcePool::Create( const d3d12PoolDesc_t & desc, heap_t * heap, uint64 offset ) {
	const bool structure = ( desc.kind == d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE );
	assert( desc.mips >= 1 && ( desc.kind != d3d12PoolDesc_t::kind_t::BUFFER || ( desc.mips == 1 && desc.width % 4 == 0 ) ) );
	assert( !structure || ( desc.mips == 1 && desc.width % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT == 0 ) );
	assert( !desc.renderTarget || desc.kind == d3d12PoolDesc_t::kind_t::TEXTURE_2D );
	assert( !desc.depthStencil || ( desc.kind == d3d12PoolDesc_t::kind_t::TEXTURE_2D && desc.format == DEPTH_RESOURCE && desc.mips == 1 && !desc.renderTarget && !desc.unorderedAccess && dsvPool != nullptr ) );
	auto pooled = std::make_unique<d3d12PooledResource_t>();
	pooled->desc = desc;
	const D3D12_RESOURCE_DESC resourceDesc = ResourceDesc( device, desc );
	const D3D12_RESOURCE_STATES initial = structure ? D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE : D3D12_RESOURCE_STATE_COMMON;
	D3D12_CLEAR_VALUE depthClear = { DEPTH_VIEW };
	depthClear.DepthStencil = { 1.0f, 0 };
	const D3D12_CLEAR_VALUE * clear = desc.depthStencil ? &depthClear : nullptr;
	if ( heap != nullptr ) {
		if ( !device.Check( device.Get().CreatePlacedResource( heap->heap.Get(), offset, &resourceDesc, initial, clear, IID_PPV_ARGS( &pooled->resource ) ),
				 "CreatePlacedResource (render graph)" ) ) {
			return nullptr;
		}
		pooled->heap = heap->heap.Get();
		pooled->offset = offset;
		pooled->serial = nextSerial++;
		pooled->bytes = AllocationInfo( desc ).SizeInBytes; // inside the heap's bytes
	} else {
		const D3D12_HEAP_PROPERTIES properties = { D3D12_HEAP_TYPE_DEFAULT };
		if ( !device.Check( device.Get().CreateCommittedResource( &properties, D3D12_HEAP_FLAG_NONE, &resourceDesc, initial, clear,
								IID_PPV_ARGS( &pooled->resource ) ),
				 "CreateCommittedResource (render graph)" ) ) {
			return nullptr;
		}
		pooled->bytes = device.Get().GetResourceAllocationInfo( 0, 1, &resourceDesc ).SizeInBytes;
		bytes += pooled->bytes;
	}
	pooled->states.resize( desc.mips );
	pooled->states[0].current = initial;
	// buffers go back to COMMON after every list, as the runtime puts them, and so do simultaneous access textures
	const bool decays = ( desc.kind == d3d12PoolDesc_t::kind_t::BUFFER ) || ( resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS ) != 0;
	for ( d3d12ResourceState_t & state : pooled->states ) {
		state.decays = decays;
	}
	CreateViews( *pooled );
	return pooled;
}

void idD3D12ResourcePool::CreateViews( d3d12PooledResource_t & pooled ) {
	const d3d12PoolDesc_t & desc = pooled.desc;
	ID3D12Resource & resource = *pooled.resource.Get();
	pooled.srv = srvPool.Allocate();
	if ( desc.kind == d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE ) {
		srvPool.CreateAccelerationStructureSrv( pooled.srv, resource.GetGPUVirtualAddress() );
		return;
	}
	if ( desc.depthStencil ) {
		D3D12_SHADER_RESOURCE_VIEW_DESC view = ShaderView( desc, d3d12GraphUse_t::ALL_MIPS );
		view.Format = DEPTH_SHADER_VIEW;
		srvPool.CreateSrv( pooled.srv, resource, view );
		view.Format = STENCIL_SHADER_VIEW;
		view.Texture2D.PlaneSlice = 1;
		pooled.stencilSrv = srvPool.Allocate();
		srvPool.CreateSrv( pooled.stencilSrv, resource, view );
		D3D12_DEPTH_STENCIL_VIEW_DESC depthView = {};
		depthView.Format = DEPTH_VIEW;
		depthView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		pooled.dsv = dsvPool->Allocate();
		device.Get().CreateDepthStencilView( &resource, &depthView, dsvPool->Cpu( pooled.dsv ) );
		depthView.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
		pooled.dsvReadOnly = dsvPool->Allocate();
		device.Get().CreateDepthStencilView( &resource, &depthView, dsvPool->Cpu( pooled.dsvReadOnly ) );
		return;
	}
	srvPool.CreateSrv( pooled.srv, resource, ShaderView( desc, d3d12GraphUse_t::ALL_MIPS ) );
	for ( uint16 mip = 0; mip < desc.mips; mip++ ) {
		if ( desc.mips > 1 ) {
			pooled.mipSrvs.push_back( srvPool.Allocate() );
			srvPool.CreateSrv( pooled.mipSrvs.back(), resource, ShaderView( desc, mip ) );
		}
		if ( desc.unorderedAccess ) {
			pooled.uavs.push_back( srvPool.Allocate() );
			srvPool.CreateUav( pooled.uavs.back(), resource, AccessView( desc, mip ) );
		}
		if ( desc.renderTarget ) {
			D3D12_RENDER_TARGET_VIEW_DESC view = {};
			view.Format = desc.format;
			view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			view.Texture2D.MipSlice = mip;
			pooled.rtvs.push_back( rtvPool.Allocate() );
			device.Get().CreateRenderTargetView( &resource, &view, rtvPool.Cpu( pooled.rtvs.back() ) );
		}
	}
}

void idD3D12ResourcePool::Release( d3d12PooledResource_t & pooled ) {
	assert( pooled.inUse );
	pooled.inUse = false;
	pooled.lastUsed = frame;
	if ( pooled.heap != nullptr ) {
		heap_t & heap = HeapOf( pooled );
		std::erase( heap.taken, std::pair<uint64, uint64>( pooled.offset, pooled.offset + pooled.bytes ) );
		heap.lastUsed = frame;
		placedBytes -= pooled.bytes;
	}
}

void idD3D12ResourcePool::EndFrame() {
	std::erase_if( entries, [this]( std::unique_ptr<d3d12PooledResource_t> & entry ) {
		if ( entry->inUse || frame - entry->lastUsed < UNUSED_FRAMES ) {
			return false;
		}
		Free( *entry );
		return true;
	} );
	std::erase_if( heaps, [this]( std::unique_ptr<heap_t> & heap ) {
		const bool placedIn = std::ranges::any_of( entries, [&heap]( const std::unique_ptr<d3d12PooledResource_t> & entry ) { return entry->heap == heap->heap.Get(); } );
		if ( placedIn || frame - heap->lastUsed < UNUSED_FRAMES ) {
			return false;
		}
		heapBytes -= heap->size;
		bytes -= heap->size;
		graveyard.Bury( std::move( heap->heap ) );
		return true;
	} );
	const bool idle = std::ranges::none_of( entries, []( const std::unique_ptr<d3d12PooledResource_t> & entry ) { return entry->inUse && entry->heap != nullptr; } );
	if ( heaps.size() > 1 && peakPlaced < heapBytes && idle ) {
		// the order did not fit in one heap of its peak: one of all the heaps' memory, where it does
		const bool overflowed = consolidated != 0 && heaps.front()->size == consolidated;
		consolidated = overflowed ? heapBytes : peakPlaced;
		std::erase_if( entries, [this]( std::unique_ptr<d3d12PooledResource_t> & entry ) {
			if ( entry->heap == nullptr ) {
				return false;
			}
			Free( *entry );
			return true;
		} );
		for ( std::unique_ptr<heap_t> & heap : heaps ) {
			bytes -= heap->size;
			graveyard.Bury( std::move( heap->heap ) );
		}
		heaps.clear();
		heapBytes = 0;
		nextHeap = consolidated;
		consolidations++;
	}
	frame++;
	created = 0;
	lastPeak = peakPlaced;
	peakPlaced = placedBytes;
}

void idD3D12ResourcePool::FreeAll() {
	for ( std::unique_ptr<d3d12PooledResource_t> & entry : entries ) {
		assert( !entry->inUse );
		Free( *entry );
	}
	entries.clear();
	for ( std::unique_ptr<heap_t> & heap : heaps ) {
		graveyard.Bury( std::move( heap->heap ) );
	}
	heaps.clear();
	bytes = 0;
	heapBytes = 0;
	placedBytes = 0;
	peakPlaced = 0;
	lastPeak = 0;
	nextHeap = 0;
	consolidated = 0;
}

// A list that read the views may still run: they wait in the graveyard with the resource. Its memory no longer knows
// it: what is placed there next is aliased in.
void idD3D12ResourcePool::Free( d3d12PooledResource_t & pooled ) {
	if ( pooled.heap != nullptr ) {
		for ( occupant_t & held : HeapOf( pooled ).occupants ) {
			if ( held.serial == pooled.serial ) {
				held = { held.offset, held.end, 0, nullptr };
			}
		}
	} else {
		bytes -= pooled.bytes;
	}
	graveyard.Bury( std::move( pooled.resource ) );
	graveyard.Bury( srvPool, pooled.srv );
	for ( const std::vector<d3d12Descriptor_t> * views : { &pooled.mipSrvs, &pooled.uavs } ) {
		for ( const d3d12Descriptor_t slot : *views ) {
			graveyard.Bury( srvPool, slot );
		}
	}
	for ( const d3d12Descriptor_t slot : pooled.rtvs ) {
		graveyard.Bury( rtvPool, slot );
	}
	if ( pooled.desc.depthStencil ) {
		graveyard.Bury( srvPool, pooled.stencilSrv );
		graveyard.Bury( *dsvPool, pooled.dsv );
		graveyard.Bury( *dsvPool, pooled.dsvReadOnly );
	}
}

// ---- the context of a pass ---------------------------------------------------------------------------------

ID3D12GraphicsCommandList4 & idD3D12GraphContext::List() {
	return graph.submitter->List();
}

void idD3D12GraphContext::CheckUse( [[maybe_unused]] d3d12GraphResource_t resource,
	[[maybe_unused]] std::initializer_list<d3d12GraphAccess_t> accesses ) const {
#ifdef _DEBUG
	const bool used = std::ranges::any_of( graph.Uses( graph.passes[pass] ), [resource, accesses]( const d3d12GraphUse_t & use ) {
		return use.resource == resource && std::ranges::find( accesses, use.access ) != accesses.end();
	} );
	assert( used );
#endif
}

ID3D12Resource & idD3D12GraphContext::Resource( d3d12GraphResource_t resource ) const {
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	return made.imported ? *made.import.resource : *made.pooled->resource.Get();
}

uint32 idD3D12GraphContext::Srv( d3d12GraphResource_t resource, uint16 mip ) const {
	CheckUse( resource, { d3d12GraphAccess_t::SRV, d3d12GraphAccess_t::AS_READ, d3d12GraphAccess_t::DEPTH_READ } );
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	if ( made.imported ) {
		return made.import.srv.index;
	}
	const d3d12PooledResource_t & pooled = *made.pooled;
	return ( mip == d3d12GraphUse_t::ALL_MIPS || pooled.mipSrvs.empty() ) ? pooled.srv.index : pooled.mipSrvs[mip].index;
}

uint32 idD3D12GraphContext::StencilSrv( d3d12GraphResource_t resource ) const {
	CheckUse( resource, { d3d12GraphAccess_t::DEPTH_READ } );
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	return made.imported ? made.import.stencilSrv.index : made.pooled->stencilSrv.index;
}

uint32 idD3D12GraphContext::Uav( d3d12GraphResource_t resource, uint16 mip ) const {
	CheckUse( resource, { d3d12GraphAccess_t::UAV } );
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	return made.imported ? made.import.uav.index : made.pooled->uavs[mip].index;
}

D3D12_CPU_DESCRIPTOR_HANDLE idD3D12GraphContext::Rtv( d3d12GraphResource_t resource, uint16 mip ) const {
	CheckUse( resource, { d3d12GraphAccess_t::RTV } );
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	return made.imported ? made.import.rtv : graph.rtvPool.Cpu( made.pooled->rtvs[mip] );
}

uint32 idD3D12GraphContext::Width( d3d12GraphResource_t resource, uint16 mip ) const {
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	return made.imported ? made.import.width : made.desc.MipWidth( mip );
}

uint32 idD3D12GraphContext::Height( d3d12GraphResource_t resource, uint16 mip ) const {
	const idD3D12RenderGraph::resource_t & made = graph.resources[resource.index];
	return made.imported ? made.import.height : made.desc.MipHeight( mip );
}

d3d12UploadSpan_t idD3D12GraphContext::Parms( std::span<const byte> bytes ) {
	const uint64 size = Max<uint64>( ( bytes.size() + PARM_ALIGN - 1 ) & ~( PARM_ALIGN - 1 ), PARM_ALIGN );
	const std::optional<d3d12UploadSpan_t> span = graph.constants.Allocate( size, PARM_ALIGN );
	if ( !span ) {
		common->FatalError( "d3d12: no constants for render graph parms: the device was lost" );
	}
	memcpy( span->cpu, bytes.data(), bytes.size() );
	return *span;
}

void idD3D12GraphContext::Dispatch( const d3d12ComputePipeline_t & pipeline, const d3d12UploadSpan_t * parms, uint32 threadsX, uint32 threadsY,
	uint32 threadsZ, std::span<const uint32> values ) {
	assert( pipeline && values.size() <= d3d12ComputeConstants_t::COUNT );
	ID3D12GraphicsCommandList4 & list = List();
	graph.barriers->Flush();
	if ( computeRootList != graph.submitter->ListSerial() ) {
		list.SetComputeRootSignature( graph.computeRoot.Get() );
		computeRootList = graph.submitter->ListSerial();
	}
	list.SetPipelineState( pipeline.pso.Get() );
	if ( parms != nullptr ) {
		list.SetComputeRootConstantBufferView( D3D12_ComputeRoot( d3d12ComputeSlot_t::PARMS ), parms->gpu );
	}
	if ( !values.empty() ) {
		list.SetComputeRoot32BitConstants( D3D12_ComputeRoot( d3d12ComputeSlot_t::CONSTANTS ), static_cast<UINT>( values.size() ), values.data(), 0 );
	}
	list.Dispatch( Groups( threadsX, pipeline.threadGroup[0] ), Groups( threadsY, pipeline.threadGroup[1] ), Groups( threadsZ, pipeline.threadGroup[2] ) );
}

void idD3D12GraphContext::Draw( ID3D12PipelineState & pso, d3d12GraphResource_t target, uint16 mip, const renderRect_t & viewport,
	const d3d12UploadSpan_t & parms ) {
	Draw( pso, std::span( &target, 1 ), mip, viewport, parms );
}

void idD3D12GraphContext::Draw( ID3D12PipelineState & pso, std::span<const d3d12GraphResource_t> targets, uint16 mip, const renderRect_t & viewport,
	const d3d12UploadSpan_t & parms ) {
	ID3D12GraphicsCommandList4 & list = List();
	graph.barriers->Flush();
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs = {};
	assert( !targets.empty() && targets.size() <= rtvs.size() );
	for ( size_t i = 0; i < targets.size(); i++ ) {
		rtvs[i] = Rtv( targets[i], mip );
	}
	list.OMSetRenderTargets( static_cast<UINT>( targets.size() ), rtvs.data(), FALSE, nullptr );
	DrawTriangle( pso, viewport, parms );
}

void idD3D12GraphContext::Draw( ID3D12PipelineState & pso, const renderRect_t & viewport, const d3d12UploadSpan_t & parms ) {
	assert( graph.passes[pass].targets >= 0 );
	graph.barriers->Flush();
	DrawTriangle( pso, viewport, parms );
}

void idD3D12GraphContext::DrawTriangle( ID3D12PipelineState & pso, const renderRect_t & viewport, const d3d12UploadSpan_t & parms ) {
	ID3D12GraphicsCommandList4 & list = List();
	const D3D12_VIEWPORT view = { static_cast<float>( viewport.x ), static_cast<float>( viewport.y ),
		static_cast<float>( viewport.width ), static_cast<float>( viewport.height ), 0.0f, 1.0f };
	const D3D12_RECT scissor = { viewport.x, viewport.y, viewport.x + viewport.width, viewport.y + viewport.height };
	list.RSSetViewports( 1, &view );
	list.RSSetScissorRects( 1, &scissor );
	list.SetPipelineState( &pso );
	list.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::FRAGMENT_PARMS ), parms.gpu );
	list.DrawInstanced( 3, 1, 0, 0 );
}

void idD3D12GraphContext::DispatchTable( ID3D12RootSignature & root, ID3D12PipelineState & pso, const d3d12UploadSpan_t * parms,
	D3D12_GPU_DESCRIPTOR_HANDLE table, uint32 groupsX, uint32 groupsY ) {
	ID3D12GraphicsCommandList4 & list = List();
	graph.barriers->Flush();
	list.SetComputeRootSignature( &root );
	computeRootList = 0;
	list.SetPipelineState( &pso );
	if ( parms != nullptr ) {
		list.SetComputeRootConstantBufferView( 0, parms->gpu );
	}
	list.SetComputeRootDescriptorTable( 1, table );
	list.Dispatch( groupsX, groupsY, 1 );
}

void idD3D12GraphContext::External( const std::function<void( ID3D12GraphicsCommandList4 & )> & record ) {
	assert( graph.listBindings );
	assert( !graph.recordingAsync ); // a library's lists are direct ones
	ID3D12GraphicsCommandList4 & list = List();
	if ( graph.barriers->Enhanced() ) {
		for ( const d3d12GraphUse_t & use : graph.Uses( graph.passes[pass] ) ) {
			graph.ToCommon( use );
		}
	}
	graph.barriers->Flush();
	record( list );
	if ( graph.listBindings ) {
		graph.listBindings( list );
	}
	computeRootList = 0;
}

void idD3D12GraphContext::SubmitList() {
	assert( pass >= 0 );
	idD3D12RenderGraph::pass_t & recorded = graph.passes[pass];
	graph.submitter->SubmitChunk(); // no Execute: the graph records
	for ( const d3d12GraphUse_t & use : graph.Uses( recorded ) ) {
		if ( !IsStructureAccess( use.access ) ) {
			graph.Transition( use ); // a decaying resource is back in COMMON
		}
	}
	graph.barriers->Flush();
	if ( recorded.targets >= 0 ) {
		graph.BindTargets( graph.passTargets[recorded.targets], false );
		graph.boundList = graph.submitter->ListSerial();
	}
	computeRootList = 0;
}

std::span<ID3D12GraphicsCommandList4 * const> idD3D12GraphContext::ParallelLists( int count ) {
	assert( pass >= 0 );
	if ( graph.recordingAsync ) {
		return {};
	}
	graph.barriers->Flush();
	const idD3D12RenderGraph::pass_t & recorded = graph.passes[pass];
	const std::span<ID3D12GraphicsCommandList4 * const> lists = graph.submitter->OpenParallel( count, recorded.name );
	if ( recorded.targets >= 0 ) {
		for ( ID3D12GraphicsCommandList4 * list : lists ) {
			graph.BindTargets( graph.passTargets[recorded.targets], false, list );
		}
	}
	return lists;
}

void idD3D12GraphContext::UavBarrier( d3d12GraphResource_t resource ) {
	CheckUse( resource, { d3d12GraphAccess_t::UAV } );
	graph.barriers->Uav( Resource( resource ) );
	graph.stats.barriers++;
}

// ---- the graph ---------------------------------------------------------------------------------------------

idD3D12RenderGraph::idD3D12RenderGraph( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12Barriers & batch, idD3D12ResourcePool & resourcePool,
	idD3D12DescriptorPool & srvs, idD3D12DescriptorPool & rtvs, idD3D12UploadPages & constantPages, const idD3D12ComputeRootSignature & root ) : device( owner ),
																																				 directSubmitter( submit ),
																																				 directBarriers( batch ),
																																				 submitter( &submit ),
																																				 barriers( &batch ),
																																				 pool( resourcePool ),
																																				 srvPool( srvs ),
																																				 rtvPool( rtvs ),
																																				 constants( constantPages ),
																																				 computeRoot( root ),
																																				 context( *this ) {
}

d3d12GraphResource_t idD3D12RenderGraph::Create( const char * name, const d3d12PoolDesc_t & desc ) {
	assert( resources.size() < UINT32_MAX );
	resource_t & made = resources.emplace_back();
	made.name = name;
	made.desc = desc;
	return { static_cast<uint32>( resources.size() - 1 ) };
}

// A frame that never got to EndFrame (no Present) leaves its nodes to the next one's.
void idD3D12RenderGraph::BeginFrame( const frameOptions_t & frame ) {
	assert( passes.empty() );
	options = frame;
	inFrame = true;
	batchDump.Clear();
}

void idD3D12RenderGraph::EndFrame() {
	if ( options.dump ) {
		frameDump = va( "{\n\"frame\": %llu,\n\"immediate\": %s,\n\"batches\": [\n", static_cast<unsigned long long>( generation ),
			options.immediate ? "true" : "false" );
		frameDump += batchDump;
		frameDump += "],\n\"resources\": [\n";
		for ( size_t i = 0; i < resources.size(); i++ ) {
			const resource_t & made = resources[i];
			const d3d12PoolDesc_t & desc = made.desc;
			frameDump += made.imported
				? va( "{ \"id\": %zu, \"name\": \"%s\", \"imported\": true, \"width\": %u, \"height\": %u }", i, made.name, made.import.width, made.import.height )
				: va( "{ \"id\": %zu, \"name\": \"%s\", \"kind\": %d, \"format\": %d, \"width\": %u, \"height\": %u, \"depth\": %u, \"mips\": %u, "
					  "\"renderTarget\": %d, \"unorderedAccess\": %d, \"depthStencil\": %d }",
					  i, made.name, static_cast<int>( desc.kind ), static_cast<int>( desc.format ), desc.width, desc.height, desc.depth, desc.mips,
					  desc.renderTarget ? 1 : 0, desc.unorderedAccess ? 1 : 0, desc.depthStencil ? 1 : 0 );
			frameDump += ( i + 1 < resources.size() ) ? ",\n" : "\n";
		}
		frameDump += "]\n}\n";
		batchDump.Clear();
	}
	Clear();
	inFrame = false;
}

// Views the import lacks or has the same of: true when it may take the other's.
[[nodiscard]] static bool MergeViews( d3d12GraphImport_t & into, const d3d12GraphImport_t & from ) {
	const auto fits = []( auto & a, const auto & b, auto empty ) { return empty( a ) || empty( b ) || memcmp( &a, &b, sizeof( a ) ) == 0; };
	const auto noSlot = []( const d3d12Descriptor_t & slot ) { return !slot.IsValid(); };
	const auto noHandle = []( const D3D12_CPU_DESCRIPTOR_HANDLE & handle ) { return handle.ptr == 0; };
	if ( into.state != from.state || into.width != from.width || into.height != from.height || !fits( into.srv, from.srv, noSlot )
		|| !fits( into.uav, from.uav, noSlot ) || !fits( into.stencilSrv, from.stencilSrv, noSlot ) || !fits( into.rtv, from.rtv, noHandle )
		|| !fits( into.rtvSrgb, from.rtvSrgb, noHandle ) || !fits( into.dsv, from.dsv, noHandle ) || !fits( into.dsvReadOnly, from.dsvReadOnly, noHandle ) ) {
		return false;
	}
	const auto take = []( auto & a, const auto & b, auto empty ) {
		if ( empty( a ) ) {
			a = b;
		}
	};
	take( into.srv, from.srv, noSlot );
	take( into.uav, from.uav, noSlot );
	take( into.stencilSrv, from.stencilSrv, noSlot );
	take( into.rtv, from.rtv, noHandle );
	take( into.rtvSrgb, from.rtvSrgb, noHandle );
	take( into.dsv, from.dsv, noHandle );
	take( into.dsvReadOnly, from.dsvReadOnly, noHandle );
	return true;
}

d3d12GraphResource_t idD3D12RenderGraph::Import( const char * name, const d3d12GraphImport_t & import ) {
	assert( resources.size() < UINT32_MAX && import.resource != nullptr && import.state != nullptr );
	// the latest node of the resource: one made earlier may have its state from before a swap
	for ( size_t i = resources.size(); i-- > 0; ) {
		if ( resources[i].imported && resources[i].import.resource == import.resource ) {
			if ( MergeViews( resources[i].import, import ) ) {
				return { static_cast<uint32>( i ) };
			}
			break;
		}
	}
	resource_t & made = resources.emplace_back();
	made.name = name;
	made.import = import;
	made.imported = true;
	return { static_cast<uint32>( resources.size() - 1 ) };
}

int idD3D12RenderGraph::LastWrite( d3d12GraphResource_t resource ) const {
	const resource_t & of = resources[resource.index];
	const auto same = [this, resource, &of]( d3d12GraphResource_t other ) {
		return other == resource || ( of.imported && resources[other.index].imported && resources[other.index].import.resource == of.import.resource );
	};
	for ( size_t p = passes.size(); p-- > 0; ) {
		if ( std::ranges::any_of( Uses( passes[p] ), [&same]( const d3d12GraphUse_t & use ) { return Writes( use.access ) && same( use.resource ); } ) ) {
			return static_cast<int>( p );
		}
	}
	return -1;
}

void D3D12_RecordPass( idD3D12RenderGraph * graph, idD3D12DebugGroups * groups, const char * name, d3d12GraphPass_t type,
	std::span<const d3d12GraphUse_t> uses, std::function<void()> record ) {
	if ( graph == nullptr || graph->Recording() ) {
		record();
		return;
	}
	graph->AddPass( name, type, uses, [record = std::move( record )]( idD3D12GraphContext & ) { record(); }, true );
	graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
}

void idD3D12RenderGraph::Sync() {
	if ( Pending() && !Recording() ) {
		Execute();
	}
}

void idD3D12RenderGraph::FlushPoint( idD3D12DebugGroups * groups ) {
	if ( !inFrame || options.flushPoints ) {
		Execute( groups );
	}
}

void idD3D12RenderGraph::AddPass( const char * name, d3d12GraphPass_t type, std::span<const d3d12GraphUse_t> passUses,
	std::function<void( idD3D12GraphContext & )> record, bool neverCull ) {
	AppendPass( name, type, passUses, std::move( record ), neverCull );
	if ( options.immediate ) {
		RunImmediate( static_cast<int>( passes.size() ) - 1 );
	}
}

void idD3D12RenderGraph::AppendPass( const char * name, d3d12GraphPass_t type, std::span<const d3d12GraphUse_t> passUses,
	std::function<void( idD3D12GraphContext & )> record, bool neverCull ) {
	pass_t & pass = passes.emplace_back();
	pass.name = name;
	pass.type = type;
	pass.firstUse = static_cast<uint32>( uses.size() );
	pass.numUses = static_cast<uint32>( passUses.size() );
	pass.record = std::move( record );
	pass.neverCull = neverCull;
	for ( const d3d12GraphUse_t & use : passUses ) {
		assert( use.resource.index < resources.size() && !resources[use.resource.index].released );
		assert( use.mip == d3d12GraphUse_t::ALL_MIPS || resources[use.resource.index].imported || use.mip < resources[use.resource.index].desc.mips );
		uses.push_back( use );
	}
}

void idD3D12RenderGraph::AddPass( const char * name, const d3d12GraphTargets_t & declared, std::span<const d3d12GraphUse_t> passUses,
	std::function<void( idD3D12GraphContext & )> record, bool neverCull ) {
	assert( declared.numColor <= d3d12GraphTargets_t::MAX_COLOR && ( declared.numColor > 0 || declared.depth.resource.IsValid() ) );
	AppendPass( name, d3d12GraphPass_t::RASTER, passUses, std::move( record ), neverCull );
	pass_t & pass = passes.back();
	for ( int i = 0; i < declared.numColor; i++ ) {
		const d3d12GraphTarget_t & target = declared.color[i];
		assert( target.resource.index < resources.size() && !resources[target.resource.index].released );
		assert( !target.srgb || resources[target.resource.index].imported );
		uses.push_back( { target.resource, d3d12GraphAccess_t::RTV, target.mip, target.load == d3d12GraphLoad_t::LOAD } );
	}
	const d3d12GraphDepthTarget_t & depth = declared.depth;
	if ( depth.resource.IsValid() ) {
		assert( depth.resource.index < resources.size() && !resources[depth.resource.index].released );
		assert( depth.write || depth.load == d3d12GraphLoad_t::LOAD ); // a read-only DSV clears nothing
		const d3d12GraphAccess_t access = depth.write ? d3d12GraphAccess_t::DEPTH_WRITE : d3d12GraphAccess_t::DEPTH_READ;
		uses.push_back( { depth.resource, access, d3d12GraphUse_t::ALL_MIPS, depth.load == d3d12GraphLoad_t::LOAD } );
	}
	pass.numUses = static_cast<uint32>( uses.size() ) - pass.firstUse;
	pass.targets = static_cast<int>( passTargets.size() );
	passTargets.push_back( declared );
	if ( options.immediate ) {
		RunImmediate( static_cast<int>( passes.size() ) - 1 );
	}
}

// Backwards: a pass is kept when it writes an import or what a kept pass after it reads.
void idD3D12RenderGraph::Cull() {
	std::vector<bool> needed( resources.size(), false );
	for ( size_t i = 0; i < resources.size(); i++ ) {
		needed[i] = ( resources[i].heldIn == batch );
	}
	for ( size_t p = passes.size(); p-- > 0; ) {
		pass_t & pass = passes[p];
		pass.kept = pass.neverCull || std::ranges::any_of( Uses( pass ), [this, &needed]( const d3d12GraphUse_t & use ) {
			return Writes( use.access ) && ( resources[use.resource.index].imported || needed[use.resource.index] );
		} );
		if ( !pass.kept ) {
			stats.culled++;
			continue;
		}
		stats.passes++;
		for ( const d3d12GraphUse_t & use : Uses( pass ) ) {
			if ( Reads( use ) ) {
				needed[use.resource.index] = true;
			}
		}
	}
}

// A UAV access after one as UAV waits for its writes; any transition out of UNORDERED_ACCESS does so anyway.
void idD3D12RenderGraph::Transition( const d3d12GraphUse_t & use ) {
	const idD3D12BarrierSource scope( *barriers, d3d12BarrierSource_t::GRAPH );
	resource_t & made = resources[use.resource.index];
	if ( IsStructureAccess( use.access ) ) {
		assert( made.imported ? made.import.state->current == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
							  : made.desc.kind == d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE );
		const bool hazard = ( made.lastStructureAccess == d3d12GraphAccess_t::AS_WRITE )
			|| ( use.access == d3d12GraphAccess_t::AS_WRITE && made.lastStructureAccess.has_value() );
		if ( hazard ) {
			barriers->Uav( made.imported ? *made.import.resource : *made.pooled->resource.Get() );
			stats.barriers++;
		}
		made.lastStructureAccess = use.access;
		return;
	}
	assert( ( use.access != d3d12GraphAccess_t::DEPTH_READ && use.access != d3d12GraphAccess_t::DEPTH_WRITE ) || made.imported
		|| made.desc.depthStencil );
	const D3D12_RESOURCE_STATES after = recordingAsync ? ComputeQueueState( D3D12_GraphState( use.access ) ) : D3D12_GraphState( use.access );
	const bool uav = ( use.access == d3d12GraphAccess_t::UAV );
	// RG6: read on the compute queue in a state that holds the read, or read by both queues: no barrier
	const bool coverable = recordingAsync || ( !placed.empty() && sharedRead[use.resource.index] );
	if ( made.imported ) {
		if ( coverable && Covers( barriers->Current( *made.import.state ), after ) ) {
			return;
		}
		if ( uav && barriers->Current( *made.import.state ) == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ) {
			barriers->Uav( *made.import.resource );
			stats.barriers++;
		}
		stats.barriers += ( barriers->Current( *made.import.state ) != after ) ? 1 : 0;
		barriers->Transition( *made.import.resource, *made.import.state, after );
		return;
	}
	d3d12PooledResource_t & pooled = *made.pooled;
	const int first = ( use.mip == d3d12GraphUse_t::ALL_MIPS ) ? 0 : use.mip;
	const int last = ( use.mip == d3d12GraphUse_t::ALL_MIPS ) ? static_cast<int>( pooled.states.size() ) - 1 : use.mip;
	bool waitForWrites = false;
	for ( int mip = first; mip <= last; mip++ ) {
		waitForWrites |= uav && barriers->Current( pooled.states[mip] ) == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	}
	if ( waitForWrites ) {
		barriers->Uav( *pooled.resource.Get() );
		stats.barriers++;
	}
	for ( int mip = first; mip <= last; mip++ ) {
		if ( coverable && Covers( barriers->Current( pooled.states[mip] ), after ) ) {
			continue;
		}
		stats.barriers += ( barriers->Current( pooled.states[mip] ) != after ) ? 1 : 0;
		barriers->Transition( *pooled.resource.Get(), pooled.states[mip], after, pooled.Subresource( mip ) );
	}
}

// After the pass's transitions: a clear needs RENDER_TARGET or DEPTH_WRITE.
void idD3D12RenderGraph::BindTargets( const d3d12GraphTargets_t & bound, bool clear, ID3D12GraphicsCommandList4 * into ) {
	ID3D12GraphicsCommandList4 & list = ( into != nullptr ) ? *into : submitter->List();
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, d3d12GraphTargets_t::MAX_COLOR> rtvs = {};
	for ( int i = 0; i < bound.numColor; i++ ) {
		const d3d12GraphTarget_t & target = bound.color[i];
		const resource_t & made = resources[target.resource.index];
		rtvs[i] = made.imported ? ( target.srgb ? made.import.rtvSrgb : made.import.rtv ) : rtvPool.Cpu( made.pooled->rtvs[target.mip] );
		assert( rtvs[i].ptr != 0 );
		if ( clear && target.load == d3d12GraphLoad_t::CLEAR ) {
			list.ClearRenderTargetView( rtvs[i], target.clear.data(), 0, nullptr );
			stats.clears++;
		}
	}
	const d3d12GraphDepthTarget_t & depth = bound.depth;
	D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
	if ( depth.resource.IsValid() ) {
		const resource_t & made = resources[depth.resource.index];
		if ( made.imported ) {
			dsv = depth.write ? made.import.dsv : made.import.dsvReadOnly;
		} else {
			dsv = pool.Dsv( depth.write ? made.pooled->dsv : made.pooled->dsvReadOnly );
		}
		assert( dsv.ptr != 0 );
		if ( clear && depth.load == d3d12GraphLoad_t::CLEAR ) {
			list.ClearDepthStencilView( dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, depth.depth, depth.stencil, 0, nullptr );
			stats.clears++;
		}
	}
	list.OMSetRenderTargets( bound.numColor, rtvs.data(), FALSE, depth.resource.IsValid() ? &dsv : nullptr );
}

void idD3D12RenderGraph::AddMarker( std::function<void()> record ) {
	if ( passes.empty() || options.immediate ) {
		record();
		return;
	}
	markers.push_back( { passes.size(), std::move( record ) } );
}

void idD3D12RenderGraph::RecordMarkers( size_t before ) {
	for ( ; nextMarker < markers.size() && markers[nextMarker].before <= before; nextMarker++ ) {
		markers[nextMarker].record();
		boundTargets.reset(); // a group or a timestamp ends a merge: the passes on its sides stay apart
	}
}

// RG3: the pass after one with the same targets, all loaded, in the same list, records into them as they are bound.
bool idD3D12RenderGraph::KeepsTargets( const d3d12GraphTargets_t & declared ) const {
	if ( !boundTargets || boundList != submitter->ListSerial() || options.immediate || declared.numColor != boundTargets->numColor ) {
		return false;
	}
	for ( uint8 i = 0; i < declared.numColor; i++ ) {
		const d3d12GraphTarget_t & a = declared.color[i];
		const d3d12GraphTarget_t & b = boundTargets->color[i];
		if ( a.resource.index != b.resource.index || a.mip != b.mip || a.srgb != b.srgb || a.load != d3d12GraphLoad_t::LOAD ) {
			return false;
		}
	}
	const d3d12GraphDepthTarget_t & depth = declared.depth;
	const d3d12GraphDepthTarget_t & bound = boundTargets->depth;
	return depth.resource.IsValid() == bound.resource.IsValid()
		&& ( !depth.resource.IsValid() || ( depth.resource.index == bound.resource.index && depth.write == bound.write && depth.load == d3d12GraphLoad_t::LOAD ) );
}

void idD3D12RenderGraph::Hold( d3d12GraphResource_t resource ) {
	if ( !resource.IsValid() ) {
		return;
	}
	assert( resource.index < resources.size() );
	resources[resource.index].heldIn = batch;
}

void idD3D12RenderGraph::Unhold( d3d12GraphResource_t resource ) {
	if ( resource.IsValid() && resources[resource.index].heldIn == batch ) {
		resources[resource.index].heldIn = -1;
	}
}

void idD3D12RenderGraph::Execute( idD3D12DebugGroups * groups ) {
	struct timer_t {
		uint64 & sum;
		const uint64 began = Sys_Microseconds();
		~timer_t() { sum += Sys_Microseconds() - began; }
	} timer{ frameStats.recordMicroseconds };
	groups = ( groups != nullptr ) ? groups : options.groups;
	if ( device.IsLost() ) {
		Clear();
		return;
	}
	if ( options.immediate ) {
		// the passes ran as they were added: what the batch used goes back now unless held
		for ( resource_t & made : resources ) {
			if ( made.first >= 0 && made.heldIn != batch ) {
				Release( made );
			}
		}
		FinishBatch();
		return;
	}
	Cull();
	for ( size_t p = 0; p < passes.size(); p++ ) {
		if ( !passes[p].kept ) {
			continue;
		}
		for ( const d3d12GraphUse_t & use : Uses( passes[p] ) ) {
			resource_t & made = resources[use.resource.index];
			made.first = ( made.first < 0 ) ? static_cast<int>( p ) : made.first;
			made.last = static_cast<int>( p );
		}
	}
	acquires.clear();
	releases.clear();
	for ( size_t i = 0; i < resources.size(); i++ ) {
		const resource_t & made = resources[i];
		if ( made.first < 0 ) {
			continue;
		}
		if ( !made.imported && made.pooled == nullptr ) {
			acquires.push_back( static_cast<uint32>( i ) );
		}
		releases.push_back( static_cast<uint32>( i ) );
	}
	if ( PlanAsync() ) {
		ExecuteAsync( groups );
		return;
	}
	std::ranges::stable_sort( acquires, {}, [this]( uint32 i ) { return resources[i].first; } );
	std::ranges::stable_sort( releases, {}, [this]( uint32 i ) { return resources[i].last; } );
	PlanSplits();

	size_t nextAcquire = 0;
	size_t nextRelease = 0;
	size_t nextSplit = 0;
	nextMarker = 0;
	for ( size_t p = 0; p < passes.size(); p++ ) {
		RecordMarkers( p );
		if ( !passes[p].kept ) {
			continue;
		}
		for ( ; nextAcquire < acquires.size() && resources[acquires[nextAcquire]].first == static_cast<int>( p ); nextAcquire++ ) {
			resource_t & made = resources[acquires[nextAcquire]];
			if ( ( made.pooled = pool.Acquire( made.desc, made.name ) ) == nullptr ) {
				Clear(); // a lost device: nothing more is recorded
				return;
			}
			Prepare( *made.pooled );
		}
		Record( static_cast<int>( p ), groups );
		for ( ; nextSplit < plannedSplits.size() && plannedSplits[nextSplit].pass == static_cast<int>( p ); nextSplit++ ) {
			BeginSplit( uses[plannedSplits[nextSplit].from], uses[plannedSplits[nextSplit].to] );
		}
		for ( ; nextRelease < releases.size() && resources[releases[nextRelease]].last == static_cast<int>( p ); nextRelease++ ) {
			resource_t & made = resources[releases[nextRelease]];
			if ( made.heldIn != batch ) {
				Release( made );
			}
		}
	}
	RecordMarkers( passes.size() );
	FinishBatch();
}

// RG5: memory another resource held since: the resource is aliased in, and a target's or a depth's contents are
// discarded before anything else uses it (with enhanced barriers its first transition does that). Poison fills them.
void idD3D12RenderGraph::Prepare( d3d12PooledResource_t & pooled ) {
	const idD3D12BarrierSource scope( *barriers, d3d12BarrierSource_t::GRAPH );
	ID3D12Resource & resource = *pooled.resource.Get();
	const bool activated = std::exchange( pooled.activate, false );
	if ( activated ) {
		stats.activations++;
		for ( d3d12PooledResource_t * before : pooled.aliasedFrom ) {
			for ( size_t mip = 0; mip < before->states.size(); mip++ ) {
				barriers->Deactivate( *before->resource.Get(), before->states[mip], before->Subresource( static_cast<int>( mip ) ) );
			}
		}
		barriers->Aliasing( ( pooled.aliasedFrom.size() == 1 ) ? pooled.aliasedFrom[0]->resource.Get() : nullptr, resource );
		for ( d3d12ResourceState_t & state : pooled.states ) {
			if ( pooled.desc.kind != d3d12PoolDesc_t::kind_t::BUFFER ) {
				barriers->Undefined( state );
			}
		}
	}
	const bool target = pooled.desc.renderTarget || pooled.desc.depthStencil;
	const bool discard = activated && target && !barriers->Enhanced();
	if ( !target || ( !discard && !options.poison ) ) {
		return;
	}
	const D3D12_RESOURCE_STATES writable = pooled.desc.depthStencil ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
	for ( size_t mip = 0; mip < pooled.states.size(); mip++ ) {
		barriers->Transition( resource, pooled.states[mip], writable, pooled.Subresource( static_cast<int>( mip ) ) );
	}
	barriers->Flush();
	ID3D12GraphicsCommandList4 & list = submitter->List();
	if ( discard ) {
		list.DiscardResource( &resource, nullptr );
	}
	if ( !options.poison ) {
		return;
	}
	if ( pooled.desc.depthStencil ) {
		list.ClearDepthStencilView( pool.Dsv( pooled.dsv ), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, POISON_DEPTH, POISON_STENCIL, 0, nullptr );
		return;
	}
	for ( const d3d12Descriptor_t rtv : pooled.rtvs ) {
		list.ClearRenderTargetView( rtvPool.Cpu( rtv ), POISON_COLOR, 0, nullptr );
	}
}

// After its last use: the transient's handle is gone; an import only stops being held.
void idD3D12RenderGraph::Release( resource_t & made ) {
	if ( made.pooled != nullptr ) {
		pool.Release( *made.pooled );
		made.pooled = nullptr;
		made.released = true;
	}
	made.heldIn = -1;
}

void idD3D12RenderGraph::Record( int p, idD3D12DebugGroups * groups ) {
	pass_t & pass = passes[p];
	for ( const d3d12GraphUse_t & use : Uses( pass ) ) {
		Transition( use );
	}
	const bool timed = passTimer != nullptr && passTimer->Enabled();
	if ( timed ) {
		passTimer->Begin( submitter->List(), pass.name );
	}
	// the open groups are those of the markers recorded before it
	const bool grouped = groups != nullptr && groups->Depth() > 0;
	if ( grouped ) {
		groups->Push( submitter->List(), pass.name );
	}
	barriers->Flush();
	if ( pass.targets >= 0 ) {
		const d3d12GraphTargets_t & declared = passTargets[pass.targets];
		if ( KeepsTargets( declared ) ) {
			stats.merged++;
		} else {
			BindTargets( declared );
		}
		boundTargets = declared;
		boundList = submitter->ListSerial();
	} else {
		boundTargets.reset(); // its own targets, a copy or a dispatch
	}
	context.pass = p;
	pass.record( context );
	context.pass = -1;
	if ( grouped ) {
		groups->Pop( &submitter->List() );
	}
	if ( timed ) {
		passTimer->End( submitter->List() );
	}
}

// Nothing is culled: what a later pass reads is not known yet. A lost device leaves the pass to Execute.
void idD3D12RenderGraph::RunImmediate( int p ) {
	pass_t & pass = passes[p];
	if ( device.IsLost() ) {
		return;
	}
	pass.kept = true;
	stats.passes++;
	for ( const d3d12GraphUse_t & use : Uses( pass ) ) {
		resource_t & made = resources[use.resource.index];
		made.first = ( made.first < 0 ) ? p : made.first;
		made.last = p;
		if ( !made.imported && made.pooled == nullptr ) {
			if ( ( made.pooled = pool.Acquire( made.desc, made.name ) ) == nullptr ) {
				return;
			}
			Prepare( *made.pooled );
		}
	}
	idD3D12DebugGroups * groups = options.groups;
	Record( p, ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
}

// RG4: a resource whose next kept use wants another state, with kept passes between, starts that transition after
// the pass before them. Not an acceleration structure, nor a pooled resource used by other mips.
void idD3D12RenderGraph::PlanSplits() {
	plannedSplits.clear();
	std::vector<int> keptBefore( passes.size() + 1, 0 );
	for ( size_t p = 0; p < passes.size(); p++ ) {
		keptBefore[p + 1] = keptBefore[p] + ( passes[p].kept ? 1 : 0 );
	}
	std::vector<std::pair<int, uint32>> latest( resources.size(), { -1, 0 } ); // the pass and use of the last kept use
	const auto mipOf = [this]( const d3d12GraphUse_t & use ) {				   // an import and a single mip have one state
		const resource_t & made = resources[use.resource.index];
		return ( made.imported || made.desc.mips == 1 ) ? 0 : use.mip;
	};
	for ( size_t p = 0; p < passes.size(); p++ ) {
		if ( !passes[p].kept ) {
			continue;
		}
		const pass_t & pass = passes[p];
		for ( uint32 u = pass.firstUse; u < pass.firstUse + pass.numUses; u++ ) {
			const d3d12GraphUse_t & to = uses[u];
			auto & [last, from] = latest[to.resource.index];
			const bool between = last >= 0 && keptBefore[p] - keptBefore[last + 1] > 0;
			if ( between && !IsStructureAccess( to.access ) && !IsStructureAccess( uses[from].access ) && mipOf( uses[from] ) == mipOf( to )
				&& D3D12_GraphState( uses[from].access ) != D3D12_GraphState( to.access ) ) {
				plannedSplits.push_back( { last, from, u } );
			}
			last = static_cast<int>( p );
			from = u;
		}
	}
	std::ranges::stable_sort( plannedSplits, {}, &split_t::pass );
}

// RG4: legacy barriers (an External library's) may only take a resource from or into COMMON.
void idD3D12RenderGraph::ToCommon( const d3d12GraphUse_t & use ) {
	const idD3D12BarrierSource scope( *barriers, d3d12BarrierSource_t::GRAPH );
	resource_t & made = resources[use.resource.index];
	if ( IsStructureAccess( use.access ) ) {
		return;
	}
	if ( made.imported ) {
		barriers->Transition( *made.import.resource, *made.import.state, D3D12_RESOURCE_STATE_COMMON );
		return;
	}
	d3d12PooledResource_t & pooled = *made.pooled;
	const int first = ( use.mip == d3d12GraphUse_t::ALL_MIPS ) ? 0 : use.mip;
	const int last = ( use.mip == d3d12GraphUse_t::ALL_MIPS ) ? static_cast<int>( pooled.states.size() ) - 1 : use.mip;
	for ( int mip = first; mip <= last; mip++ ) {
		barriers->Transition( *pooled.resource.Get(), pooled.states[mip], D3D12_RESOURCE_STATE_COMMON, pooled.Subresource( mip ) );
	}
}

void idD3D12RenderGraph::BeginSplit( const d3d12GraphUse_t & from, const d3d12GraphUse_t & to ) {
	const idD3D12BarrierSource scope( *barriers, d3d12BarrierSource_t::GRAPH );
	resource_t & made = resources[to.resource.index];
	const D3D12_RESOURCE_STATES after = D3D12_GraphState( to.access );
	if ( made.imported ) {
		stats.splits += barriers->BeginSplit( *made.import.resource, *made.import.state, after ) ? 1 : 0;
		return;
	}
	if ( made.pooled == nullptr ) {
		return;
	}
	d3d12PooledResource_t & pooled = *made.pooled;
	const int first = ( from.mip == d3d12GraphUse_t::ALL_MIPS ) ? 0 : from.mip;
	const int last = ( from.mip == d3d12GraphUse_t::ALL_MIPS ) ? static_cast<int>( pooled.states.size() ) - 1 : from.mip;
	for ( int mip = first; mip <= last; mip++ ) {
		stats.splits += barriers->BeginSplit( *pooled.resource.Get(), pooled.states[mip], after, pooled.Subresource( mip ) ) ? 1 : 0;
	}
}

bool idD3D12RenderGraph::AsyncCompute() const {
	return computeQueue != nullptr && options.asyncCompute && !options.immediate && ( passTimer == nullptr || !passTimer->Enabled() );
}

// A resource both use, one writing it; a depth both use counts too (its read layout is the direct queue's).
bool idD3D12RenderGraph::Conflict( const pass_t & a, const pass_t & b ) const {
	const auto depth = []( d3d12GraphAccess_t access ) { return access == d3d12GraphAccess_t::DEPTH_READ || access == d3d12GraphAccess_t::DEPTH_WRITE; };
	for ( const d3d12GraphUse_t & x : Uses( a ) ) {
		for ( const d3d12GraphUse_t & y : Uses( b ) ) {
			if ( x.resource == y.resource && ( Writes( x.access ) || Writes( y.access ) || depth( x.access ) || depth( y.access ) ) ) {
				return true;
			}
		}
	}
	return false;
}

// RG6: where the kept passes record (see the overview). False, and all of them direct, without a concurrent pass:
// the compute queue would only wait for the direct one and the direct one for it.
bool idD3D12RenderGraph::PlanAsync() {
	placed.clear();
	if ( !AsyncCompute() ) {
		return false;
	}
	const auto firstAsync = std::ranges::find_if( passes, []( const pass_t & pass ) { return pass.kept && pass.type == d3d12GraphPass_t::ASYNC_COMPUTE; } );
	if ( firstAsync == passes.end() ) {
		return false;
	}
	placed.assign( passes.size(), place_t::BEFORE );
	std::vector<int> async;
	std::vector<int> concurrent;
	bool joined = false;
	for ( size_t p = static_cast<size_t>( firstAsync - passes.begin() ); p < passes.size(); p++ ) {
		const pass_t & pass = passes[p];
		if ( !pass.kept || joined ) {
			placed[p] = place_t::AFTER;
			continue;
		}
		if ( pass.type == d3d12GraphPass_t::ASYNC_COMPUTE ) {
			// the concurrent passes it needs go before the fork, and those of them before these that these need
			std::vector<int> hoisted;
			for ( const int c : concurrent ) {
				if ( placed[c] == place_t::CONCURRENT && Conflict( passes[c], pass ) ) {
					hoisted.push_back( c );
				}
			}
			for ( size_t h = 0; h < hoisted.size(); h++ ) {
				for ( const int c : concurrent ) {
					if ( c < hoisted[h] && placed[c] == place_t::CONCURRENT && Conflict( passes[c], passes[hoisted[h]] )
						&& std::ranges::find( hoisted, c ) == hoisted.end() ) {
						hoisted.push_back( c );
					}
				}
			}
			for ( const int h : hoisted ) {
				placed[h] = place_t::HOISTED;
			}
			placed[p] = place_t::ASYNC;
			async.push_back( static_cast<int>( p ) );
			continue;
		}
		if ( std::ranges::any_of( async, [this, &pass]( int a ) { return Conflict( passes[a], pass ); } ) ) {
			joined = true; // the join: it and every pass after it on the direct queue
			placed[p] = place_t::AFTER;
			continue;
		}
		placed[p] = place_t::CONCURRENT;
		concurrent.push_back( static_cast<int>( p ) );
	}
	if ( std::ranges::none_of( concurrent, [this]( int c ) { return placed[c] == place_t::CONCURRENT; } ) ) {
		placed.clear();
		return false;
	}
	usedAsync.assign( resources.size(), false );
	sharedRead.assign( resources.size(), false );
	std::vector<bool> usedConcurrent( resources.size(), false );
	for ( size_t p = 0; p < passes.size(); p++ ) {
		if ( placed[p] == place_t::ASYNC || placed[p] == place_t::CONCURRENT ) {
			std::vector<bool> & used = ( placed[p] == place_t::ASYNC ) ? usedAsync : usedConcurrent;
			for ( const d3d12GraphUse_t & use : Uses( passes[p] ) ) {
				used[use.resource.index] = true;
			}
		}
	}
	for ( size_t r = 0; r < resources.size(); r++ ) {
		sharedRead[r] = usedAsync[r] && usedConcurrent[r];
	}
	return true;
}

// RG6, before the fork: every subresource an async pass uses goes to the state of its first async use as the
// compute queue has it; one a concurrent pass reads too goes to all the read states of both, which neither changes.
void idD3D12RenderGraph::HandOff() {
	const idD3D12BarrierSource scope( *barriers, d3d12BarrierSource_t::GRAPH );
	std::vector<D3D12_RESOURCE_STATES> reads( resources.size(), D3D12_RESOURCE_STATE_COMMON );
	for ( size_t p = 0; p < passes.size(); p++ ) {
		if ( placed[p] == place_t::ASYNC || placed[p] == place_t::CONCURRENT ) {
			for ( const d3d12GraphUse_t & use : Uses( passes[p] ) ) {
				if ( sharedRead[use.resource.index] && !IsStructureAccess( use.access ) ) {
					reads[use.resource.index] |= D3D12_GraphState( use.access );
				}
			}
		}
	}
	std::vector<uint64> handed( resources.size(), 0 ); // mips, bit 0 for an import's one state
	for ( size_t p = 0; p < passes.size(); p++ ) {
		if ( placed[p] != place_t::ASYNC ) {
			continue;
		}
		for ( const d3d12GraphUse_t & use : Uses( passes[p] ) ) {
			resource_t & made = resources[use.resource.index];
			if ( IsStructureAccess( use.access ) ) {
				continue;
			}
			const D3D12_RESOURCE_STATES state = sharedRead[use.resource.index] ? reads[use.resource.index] : ComputeQueueState( D3D12_GraphState( use.access ) );
			uint64 & done = handed[use.resource.index];
			if ( made.imported ) {
				if ( ( done & 1 ) == 0 ) {
					done |= 1;
					barriers->Transition( *made.import.resource, *made.import.state, state );
				}
				continue;
			}
			d3d12PooledResource_t & pooled = *made.pooled;
			const bool all = sharedRead[use.resource.index] || use.mip == d3d12GraphUse_t::ALL_MIPS;
			const int first = all ? 0 : use.mip;
			const int last = all ? static_cast<int>( pooled.states.size() ) - 1 : use.mip;
			for ( int mip = first; mip <= last; mip++ ) {
				if ( ( done & ( 1ull << mip ) ) == 0 ) {
					done |= 1ull << mip;
					barriers->Transition( *pooled.resource.Get(), pooled.states[mip], state, pooled.Subresource( mip ) );
				}
			}
		}
	}
}

// RG6: Execute with an async section: before the fork (the hoisted passes after the ones before the first async
// pass), the async passes into the compute list, the concurrent ones into unsignaled direct lists, the join, the rest.
void idD3D12RenderGraph::ExecuteAsync( idD3D12DebugGroups * groups ) {
	std::vector<int> order;
	for ( const place_t where : { place_t::BEFORE, place_t::HOISTED, place_t::ASYNC, place_t::CONCURRENT, place_t::AFTER } ) {
		for ( size_t p = 0; p < passes.size(); p++ ) {
			if ( passes[p].kept && placed[p] == where ) {
				order.push_back( static_cast<int>( p ) );
			}
		}
	}
	const auto count = [this]( std::initializer_list<place_t> where ) {
		return static_cast<size_t>( std::ranges::count_if( placed, [where]( place_t at ) { return std::ranges::find( where, at ) != where.end(); } ) );
	};
	const size_t forkAt = static_cast<size_t>( std::ranges::count_if( order, [this]( int p ) { return placed[p] == place_t::BEFORE || placed[p] == place_t::HOISTED; } ) );
	const size_t asyncEnd = forkAt + count( { place_t::ASYNC } );
	const size_t joinAt = asyncEnd + count( { place_t::CONCURRENT } );

	// a transient an async pass uses is acquired before the fork and goes back at the join, so no concurrent
	// pass takes its memory while the compute queue may use it
	std::vector<int> acquireAt( resources.size(), -1 );
	std::vector<int> releaseAt( resources.size(), -1 );
	std::vector<int> positionOf( passes.size(), -1 );
	for ( size_t i = 0; i < order.size(); i++ ) {
		positionOf[order[i]] = static_cast<int>( i );
		for ( const d3d12GraphUse_t & use : Uses( passes[order[i]] ) ) {
			const uint32 r = use.resource.index;
			acquireAt[r] = ( acquireAt[r] < 0 ) ? static_cast<int>( i ) : acquireAt[r];
			releaseAt[r] = static_cast<int>( i );
		}
	}
	std::vector<uint32> handedOff; // acquired before the fork
	std::vector<uint32> joined;	   // released at the join
	for ( size_t r = 0; r < resources.size(); r++ ) {
		if ( !usedAsync[r] ) {
			continue;
		}
		if ( !resources[r].imported && resources[r].pooled == nullptr && acquireAt[r] >= static_cast<int>( forkAt ) ) {
			handedOff.push_back( static_cast<uint32>( r ) );
			acquireAt[r] = -1;
		}
		if ( releaseAt[r] < static_cast<int>( joinAt ) ) {
			joined.push_back( static_cast<uint32>( r ) );
			releaseAt[r] = -1;
		}
	}
	std::ranges::stable_sort( handedOff, {}, [this]( uint32 r ) { return resources[r].first; } );

	// no split crosses the queues or the new order
	PlanSplits();
	std::vector<int> useOwner( uses.size(), -1 );
	for ( size_t p = 0; p < passes.size(); p++ ) {
		for ( uint32 u = passes[p].firstUse; u < passes[p].firstUse + passes[p].numUses; u++ ) {
			useOwner[u] = static_cast<int>( p );
		}
	}
	std::erase_if( plannedSplits, [&]( const split_t & split ) {
		return usedAsync[uses[split.to].resource.index] || positionOf[split.pass] >= positionOf[useOwner[split.to]];
	} );
	std::ranges::stable_sort( plannedSplits, {}, [&positionOf]( const split_t & split ) { return positionOf[split.pass]; } );

	size_t nextSplit = 0;
	nextMarker = 0;
	const auto acquire = [this]( resource_t & made ) {
		if ( ( made.pooled = pool.Acquire( made.desc, made.name ) ) == nullptr ) {
			return false;
		}
		Prepare( *made.pooled );
		return true;
	};
	const auto record = [&]( size_t i ) {
		const int p = order[i];
		if ( placed[p] == place_t::BEFORE || placed[p] == place_t::AFTER ) {
			RecordMarkers( static_cast<size_t>( p ) );
		}
		for ( size_t r = 0; r < resources.size(); r++ ) {
			if ( acquireAt[r] == static_cast<int>( i ) && !resources[r].imported && resources[r].pooled == nullptr && !acquire( resources[r] ) ) {
				return false;
			}
		}
		Record( p, groups );
		for ( ; nextSplit < plannedSplits.size() && positionOf[plannedSplits[nextSplit].pass] == static_cast<int>( i ); nextSplit++ ) {
			BeginSplit( uses[plannedSplits[nextSplit].from], uses[plannedSplits[nextSplit].to] );
		}
		for ( size_t r = 0; r < resources.size(); r++ ) {
			if ( releaseAt[r] == static_cast<int>( i ) && resources[r].heldIn != batch ) {
				Release( resources[r] );
			}
		}
		return true;
	};

	for ( size_t i = 0; i < forkAt; i++ ) {
		if ( !record( i ) ) {
			Clear();
			return;
		}
	}
	for ( const uint32 r : handedOff ) {
		if ( !acquire( resources[r] ) ) {
			Clear();
			return;
		}
	}
	HandOff();
	forking = true;
	const uint64 forkFence = directSubmitter.SubmitChunk();
	forking = false;
	computeQueue->Fork( forkFence );
	submitter = computeQueue;
	barriers = &computeQueue->Barriers();
	recordingAsync = true;
	bool failed = false; // the fences stay paired: submit and join, then clear
	for ( size_t i = forkAt; i < asyncEnd && !failed; i++ ) {
		failed = !record( i );
	}
	recordingAsync = false;
	const uint64 joinValue = computeQueue->Submit();
	submitter = &directSubmitter;
	barriers = &directBarriers;
	directSubmitter.SetUnsignaled( true );
	for ( size_t i = asyncEnd; i < joinAt && !failed; i++ ) {
		failed = !record( i );
	}
	forking = true;
	directSubmitter.SubmitChunk();
	forking = false;
	directSubmitter.SetUnsignaled( false );
	computeQueue->Join( joinValue );
	if ( failed ) {
		Clear();
		return;
	}
	for ( const uint32 r : joined ) {
		if ( resources[r].heldIn != batch ) {
			Release( resources[r] );
		}
	}
	for ( size_t i = joinAt; i < order.size(); i++ ) {
		if ( !record( i ) ) {
			Clear();
			return;
		}
	}
	RecordMarkers( passes.size() );
	stats.forks++;
	stats.asyncPasses += static_cast<int>( asyncEnd - forkAt );
	stats.concurrent += static_cast<int>( joinAt - asyncEnd );
	FinishBatch();
}

void idD3D12RenderGraph::FinishBatch() {
	// a later graph of the same list may read what this one built
	for ( const resource_t & made : resources ) {
		if ( made.imported && made.lastStructureAccess == d3d12GraphAccess_t::AS_WRITE ) {
			barriers->Uav( *made.import.resource );
			stats.barriers++;
		}
	}
	barriers->EndSplits(); // what writes the list between two Executes may use the resources
	barriers->Flush();
	for ( const resource_t & made : resources ) {
		stats.transients += ( !made.imported && made.first >= 0 ) ? 1 : 0;
	}
	if ( options.dump ) {
		DumpBatch();
	}
	for ( resource_t & made : resources ) {
		made.first = -1;
		made.last = -1;
		made.lastStructureAccess.reset();
	}
	lastStats = stats;
	frameStats.passes += stats.passes;
	frameStats.culled += stats.culled;
	frameStats.transients += stats.transients;
	frameStats.barriers += stats.barriers;
	frameStats.clears += stats.clears;
	frameStats.splits += stats.splits;
	frameStats.activations += stats.activations;
	frameStats.forks += stats.forks;
	frameStats.asyncPasses += stats.asyncPasses;
	frameStats.concurrent += stats.concurrent;
	frameStats.merged += stats.merged;
	frameStats.executes++;
	stats = {};
	passes.clear();
	uses.clear();
	passTargets.clear();
	markers.clear();
	boundTargets.reset(); // what writes the list between two Executes may bind others
	placed.clear();
	batch++;
}

void idD3D12RenderGraph::DumpBatch() {
	static constexpr const char * PASS_TYPES[] = { "RASTER", "COMPUTE", "COPY", "AS_BUILD", "ASYNC_COMPUTE" };
	static constexpr const char * ACCESSES[] = { "SRV", "UAV", "RTV", "COPY_SOURCE", "COPY_DEST", "AS_READ", "AS_WRITE", "DEPTH_READ", "DEPTH_WRITE", "VERTEX",
		"INDEX", "INDIRECT" };
	static constexpr const char * PLACES[] = { "before", "hoisted", "async", "concurrent", "after" };
	if ( !batchDump.IsEmpty() ) {
		batchDump += ",\n";
	}
	batchDump += va( "{ \"batch\": %d, \"passes\": [\n", batch );
	for ( size_t p = 0; p < passes.size(); p++ ) {
		const pass_t & pass = passes[p];
		batchDump += va( "  { \"name\": \"%s\", \"type\": \"%s\", \"kept\": %s, \"targets\": %s, ", pass.name, PASS_TYPES[static_cast<int>( pass.type )],
			pass.kept ? "true" : "false", ( pass.targets >= 0 ) ? "true" : "false" );
		if ( !placed.empty() ) {
			batchDump += va( "\"placed\": \"%s\", ", PLACES[static_cast<int>( placed[p] )] );
		}
		batchDump += "\"uses\": [";
		const std::span<const d3d12GraphUse_t> passUses = Uses( pass );
		for ( size_t u = 0; u < passUses.size(); u++ ) {
			const d3d12GraphUse_t & use = passUses[u];
			batchDump += va( "%s[ %u, \"%s\", %d, %s ]", ( u > 0 ) ? ", " : " ", use.resource.index, ACCESSES[static_cast<int>( use.access )],
				( use.mip == d3d12GraphUse_t::ALL_MIPS ) ? -1 : static_cast<int>( use.mip ), use.loads ? "true" : "false" );
		}
		batchDump += ( p + 1 < passes.size() ) ? " ] },\n" : " ] }\n";
	}
	batchDump += "], \"lifetimes\": [";
	bool any = false;
	for ( size_t i = 0; i < resources.size(); i++ ) {
		const resource_t & made = resources[i];
		if ( made.first >= 0 ) {
			batchDump += va( "%s[ %zu, %d, %d, %s ]", any ? ", " : " ", i, made.first, made.last, ( made.heldIn == batch ) ? "true" : "false" );
			any = true;
		}
	}
	batchDump += va( " ], \"passesKept\": %d, \"culled\": %d, \"barriers\": %d }", stats.passes, stats.culled, stats.barriers );
}

// Resources still held (one no later batch used, a lost device) go back to the pool.
void idD3D12RenderGraph::Clear() {
	for ( resource_t & made : resources ) {
		if ( made.pooled != nullptr ) {
			pool.Release( *made.pooled );
		}
	}
	resources.clear();
	passes.clear();
	uses.clear();
	passTargets.clear();
	markers.clear();
	placed.clear();
	submitter = &directSubmitter;
	barriers = &directBarriers;
	recordingAsync = false;
	stats = {};
	batch = 0;
	generation++;
}
