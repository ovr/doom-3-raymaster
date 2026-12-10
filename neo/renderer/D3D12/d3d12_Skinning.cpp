// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_Skinning.h"

namespace {

[[nodiscard]] D3D12_SHADER_RESOURCE_VIEW_DESC RawSrv( uint64 bytes ) {
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.NumElements = static_cast<UINT>( bytes / 4 );
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	return view;
}

[[nodiscard]] D3D12_UNORDERED_ACCESS_VIEW_DESC RawUav( uint64 bytes ) {
	D3D12_UNORDERED_ACCESS_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	view.Buffer.NumElements = static_cast<UINT>( bytes / 4 );
	view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	return view;
}

} // namespace

size_t idD3D12Skinning::keyHash_t::operator()( const key_t & key ) const {
	const uint64 vertices = ( static_cast<uint64>( key.vertexBuffer ) << 32 ) ^ static_cast<uint32>( key.baseVertex );
	const uint64 joints = ( static_cast<uint64>( key.jointBuffer ) << 32 ) ^ static_cast<uint32>( key.jointOffset );
	return std::hash<uint64>()( vertices * 0x9E3779B97F4A7C15ull ^ joints );
}

idD3D12Skinning::idD3D12Skinning( const idD3D12Device & owner, const idD3D12ComputeRootSignature & compute, idD3D12InternalPasses & internalPasses,
	idD3D12Graveyard & graves, idD3D12Barriers & barrierBatch, idD3D12DescriptorPool & srvs, idD3D12BufferStore & bufferStore ) : device( owner ),
																																  computeRoot( compute ),
																																  passes( internalPasses ),
																																  graveyard( graves ),
																																  barriers( barrierBatch ),
																																  srvPool( srvs ),
																																  buffers( bufferStore ) {
}

bool idD3D12Skinning::Reserve( uint64 needed ) {
	if ( needed <= capacity ) {
		return true;
	}
	const uint64 grownBytes = Max( needed, capacity * 2 );
	idComPtr<ID3D12Resource> grown = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, grownBytes, D3D12_RESOURCE_STATE_COMMON,
		L"doom3 skinned vertices", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !grown ) {
		return false;
	}
	if ( buffer ) {
		barriers.Flush(); // the batch may still name the old state
		graveyard.Bury( std::move( buffer ) );
		graveyard.Bury( srvPool, srv );
		graveyard.Bury( srvPool, uav );
	}
	buffer = std::move( grown );
	state = d3d12ResourceState_t();
	state.decays = true;
	capacity = grownBytes;
	srv = srvPool.Allocate();
	srvPool.CreateSrv( srv, *buffer.Get(), RawSrv( grownBytes ) );
	uav = srvPool.Allocate();
	srvPool.CreateUav( uav, *buffer.Get(), RawUav( grownBytes ) );
	return true;
}

// A view per live buffer, kept while it lives: the vertex cache's buffers last for many frames.
d3d12Descriptor_t idD3D12Skinning::BufferSrv( bufferHandle_t handle ) {
	for ( size_t i = 0; i < bufferSrvs.size(); ) {
		if ( buffers.Find( bufferSrvs[i].first ) == nullptr ) {
			graveyard.Bury( srvPool, bufferSrvs[i].second );
			bufferSrvs.erase( bufferSrvs.begin() + static_cast<ptrdiff_t>( i ) );
		} else if ( bufferSrvs[i].first == handle ) {
			return bufferSrvs[i].second;
		} else {
			i++;
		}
	}
	const d3d12Buffer_t * found = buffers.Find( handle );
	if ( found == nullptr ) {
		return {};
	}
	const d3d12Descriptor_t slot = srvPool.Allocate();
	srvPool.CreateSrv( slot, *found->resource.Get(), RawSrv( found->bytes ) );
	bufferSrvs.emplace_back( handle, slot );
	return slot;
}

void idD3D12Skinning::End() {
	targets.clear();
	numVerts = 0;
}

bool idD3D12Skinning::Begin( idD3D12RenderGraph & graph, std::span<const skinJob_t> jobs, idD3D12DebugGroups * groups ) {
	End();
	if ( device.IsLost() || jobs.empty() ) {
		return false;
	}
	if ( !pipeline ) {
		const d3d12HlslStage_t & stage = passes.Stage( "internal_skin" );
		pipeline = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, L"doom3 skin" );
		if ( !pipeline ) {
			return false;
		}
	}
	uint32 total = 0;
	std::vector<d3d12GraphRead_t> reads; // the STAGED sources and joints
	std::vector<dispatch_t> dispatches;	 // the pass owns them: it records at the frame's end, after a later Begin
	for ( const skinJob_t & job : jobs ) {
		const key_t key = { job.vertexBuffer, job.baseVertex, job.jointBuffer, job.jointOffset };
		if ( job.numVerts <= 0 || targets.contains( key ) ) {
			continue;
		}
		const d3d12Descriptor_t source = BufferSrv( job.vertexBuffer );
		const d3d12Descriptor_t joints = BufferSrv( job.jointBuffer );
		// a buffer gone leaves out its job alone: its draws are skipped, its instance waits
		if ( !source.IsValid() || !joints.IsValid() || buffers.Find( job.vertexBuffer ) == nullptr || buffers.Find( job.jointBuffer ) == nullptr ) {
			continue;
		}
		for ( const bufferHandle_t handle : { job.vertexBuffer, job.jointBuffer } ) {
			if ( d3d12Buffer_t * staged = buffers.Staged( handle ) ) {
				reads.push_back( { "skin inputs", { staged->resource.Get(), &staged->state }, d3d12GraphAccess_t::VERTEX } );
			}
		}
		targets.emplace( key, total );
		dispatch_t & dispatch = dispatches.emplace_back();
		dispatch.numVerts = static_cast<uint32>( job.numVerts );
		dispatch.constants = { source.index, static_cast<uint32>( job.baseVertex ) * static_cast<uint32>( sizeof( idDrawVert ) ), dispatch.numVerts,
			joints.index, static_cast<uint32>( job.jointOffset ), static_cast<uint32>( job.prevJointRow ), 0, total * SKINNED_VERT_BYTES };
		total += dispatch.numVerts;
	}
	if ( total == 0 || static_cast<uint64>( total ) * SKINNED_VERT_BYTES > UINT32_MAX || !Reserve( static_cast<uint64>( total ) * SKINNED_VERT_BYTES ) ) {
		End();
		return false;
	}
	for ( dispatch_t & dispatch : dispatches ) {
		dispatch.constants[6] = uav.index;
	}
	const d3d12GraphResource_t skinned = graph.Import( "skinned vertices", { buffer.Get(), &state, srv, uav, {}, 0, 0 } );
	std::vector<d3d12GraphUse_t> uses = { { skinned, d3d12GraphAccess_t::UAV } };
	for ( const d3d12GraphRead_t & read : reads ) {
		const d3d12GraphResource_t input = graph.Import( read.name, read.import );
		if ( std::ranges::none_of( uses, [input]( const d3d12GraphUse_t & use ) { return use.resource == input; } ) ) {
			uses.push_back( { input, read.access } );
		}
	}
	graph.AddPass( "skin", d3d12GraphPass_t::COMPUTE, uses, [this, dispatches = std::move( dispatches )]( idD3D12GraphContext & context ) {
		for ( const dispatch_t & dispatch : dispatches ) {
			context.Dispatch( pipeline, nullptr, dispatch.numVerts, 1, 1, dispatch.constants );
		}
	} );
	graph.FlushPoint( groups );
	numVerts = static_cast<int>( total );
	return true;
}

std::optional<uint32> idD3D12Skinning::Find( bufferHandle_t vertexBuffer, int baseVertex, bufferHandle_t jointBuffer, int jointOffset ) const {
	const auto found = targets.find( { vertexBuffer, baseVertex, jointBuffer, jointOffset } );
	if ( found == targets.end() ) {
		return std::nullopt;
	}
	return found->second;
}

D3D12_VERTEX_BUFFER_VIEW idD3D12Skinning::VertexView() const {
	return { buffer->GetGPUVirtualAddress(), static_cast<UINT>( static_cast<uint64>( numVerts ) * SKINNED_VERT_BYTES ), SKINNED_VERT_BYTES };
}
