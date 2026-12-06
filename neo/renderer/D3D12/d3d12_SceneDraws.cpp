// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_GpuScene.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_SceneDraws.h"

namespace {

// b0 of internal/sceneCull.hlsl.
struct sceneCullParms_t {
	uint32 numCommands;
	uint32 commandsUav;
	uint32 spacesSrv;
	uint32 boundsOffset; // bytes
};
static_assert( sizeof( sceneCullParms_t ) == 16 );

constexpr uint64 BOUNDS_BYTES = 32;

} // namespace

idD3D12SceneDraws::idD3D12SceneDraws( const idD3D12Device & owner, const idD3D12RootSignature & graphicsRoot, const idD3D12ComputeRootSignature & compute,
	idD3D12InternalPasses & internalPasses, idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs, idD3D12BufferStore & bufferStore,
	idD3D12Uploader & copies ) : device( owner ),
								 root( graphicsRoot ),
								 computeRoot( compute ),
								 passes( internalPasses ),
								 graveyard( graves ),
								 srvPool( srvs ),
								 buffers( bufferStore ),
								 uploader( copies ) {
}

bool idD3D12SceneDraws::Reserve( uint64 needed ) {
	if ( needed <= capacity ) {
		return true;
	}
	const uint64 grownBytes = Max( needed, capacity * 2 );
	idComPtr<ID3D12Resource> grown = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, grownBytes, D3D12_RESOURCE_STATE_COMMON, L"doom3 scene commands",
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !grown ) {
		return false;
	}
	if ( buffer ) {
		graveyard.Bury( std::move( buffer ) );
		graveyard.Bury( srvPool, uav );
	}
	buffer = std::move( grown );
	state = d3d12ResourceState_t();
	state.decays = true;
	capacity = grownBytes;
	uav = srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	view.Buffer.NumElements = static_cast<UINT>( grownBytes / 4 );
	view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	srvPool.CreateUav( uav, *buffer.Get(), view );
	return true;
}

bool idD3D12SceneDraws::Begin( idD3D12RenderGraph & graph, idD3D12GpuScene & gpuScene, std::span<const sceneDraw_t> draws, bufferHandle_t vertexBuffer,
	bufferHandle_t indexBuffer, idD3D12DebugGroups * groups ) {
	count = 0;
	idD3D12GpuScene::table_t & spaces = gpuScene.SpaceTable();
	if ( device.IsLost() || draws.empty() || !gpuScene.Valid() || spaces.buffer == nullptr ) {
		return false;
	}
	if ( !signature ) {
		std::array<D3D12_INDIRECT_ARGUMENT_DESC, 3> arguments = {};
		arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
		arguments[0].ConstantBufferView.RootParameterIndex = D3D12_Root( d3d12RootSlot_t::JOINTS );
		arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
		arguments[1].Constant.RootParameterIndex = D3D12_Root( d3d12RootSlot_t::DRAW_RESOURCES );
		arguments[1].Constant.DestOffsetIn32BitValues = d3d12DrawResources_t::SCENE_RECORDS;
		arguments[1].Constant.Num32BitValuesToSet = 3;
		arguments[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
		const D3D12_COMMAND_SIGNATURE_DESC desc = { sizeof( d3d12SceneCommand_t ), static_cast<UINT>( arguments.size() ), arguments.data(), 0 };
		if ( FAILED( device.Get().CreateCommandSignature( &desc, root.Get(), IID_PPV_ARGS( &signature ) ) ) ) {
			signature = nullptr;
		}
	}
	if ( !pipeline ) {
		const d3d12HlslStage_t & stage = passes.Stage( "internal_sceneCull" );
		pipeline = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, L"doom3 scene cull" );
	}
	const uint64 commandBytes = draws.size() * sizeof( d3d12SceneCommand_t );
	const uint64 boundsOffset = ( commandBytes + 15 ) & ~15ull;
	const uint64 total = boundsOffset + draws.size() * BOUNDS_BYTES;
	if ( !signature || !pipeline || total > UINT32_MAX || !Reserve( total ) ) {
		return false;
	}

	bytes.resize( static_cast<size_t>( total ) );
	std::fill( bytes.begin() + static_cast<ptrdiff_t>( commandBytes ), bytes.begin() + static_cast<ptrdiff_t>( boundsOffset ), byte( 0 ) );
	materials.resize( draws.size() );
	joints.resize( draws.size() );
	for ( size_t i = 0; i < draws.size(); i++ ) {
		const sceneDraw_t & draw = draws[i];
		d3d12SceneCommand_t command = {};
		command.joints = buffers.ZeroJoints();
		if ( draw.jointBuffer != bufferHandle_t::NONE ) {
			const d3d12Buffer_t * jointBuffer = buffers.Find( draw.jointBuffer );
			if ( jointBuffer == nullptr ) {
				return false;
			}
			command.joints = jointBuffer->gpu + static_cast<uint64>( draw.jointOffset );
		}
		memcpy( command.sceneRecord, draw.sceneRecord, sizeof( command.sceneRecord ) );
		command.draw.IndexCountPerInstance = static_cast<UINT>( draw.numIndexes );
		command.draw.InstanceCount = 1;
		command.draw.StartIndexLocation = static_cast<UINT>( draw.indexOffset / static_cast<int>( sizeof( triIndex_t ) ) );
		command.draw.BaseVertexLocation = draw.baseVertex;
		memcpy( bytes.data() + i * sizeof( command ), &command, sizeof( command ) );
		const float bounds[8] = { draw.bounds[0][0], draw.bounds[0][1], draw.bounds[0][2], 0.0f, draw.bounds[1][0], draw.bounds[1][1], draw.bounds[1][2], 0.0f };
		memcpy( bytes.data() + boundsOffset + i * BOUNDS_BYTES, bounds, sizeof( bounds ) );
		materials[i] = draw.sceneRecord[1] & ( ( 1u << gpuSceneDraw_t::MATERIAL_BITS ) - 1 );
		joints[i] = draw.jointBuffer;
	}
	uploader.BufferRange( *buffer.Get(), state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0, bytes );

	const d3d12GraphResource_t spaceTable = graph.Import( "gpu scene spaces", { spaces.buffer.Get(), &spaces.state, spaces.srv, {}, {}, 0, 0 } );
	const d3d12GraphResource_t commands = graph.Import( "scene commands", { buffer.Get(), &state, {}, uav, {}, 0, 0 } );
	const uint32 numCommands = static_cast<uint32>( draws.size() );
	graph.AddPass( "scene cull", d3d12GraphPass_t::COMPUTE, { { spaceTable, d3d12GraphAccess_t::SRV }, { commands, d3d12GraphAccess_t::UAV } },
		[this, spaceTable, commands, numCommands, boundsOffset]( idD3D12GraphContext & context ) {
			const sceneCullParms_t parms = { numCommands, context.Uav( commands ), context.Srv( spaceTable ), static_cast<uint32>( boundsOffset ) };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, numCommands );
		} );
	graph.Execute( groups );
	vertices = vertexBuffer;
	indexes = indexBuffer;
	count = static_cast<int>( draws.size() );
	return true;
}

std::optional<d3d12SceneRun_t> idD3D12SceneDraws::Run( int first, int num, bufferHandle_t vertexBuffer, bufferHandle_t indexBuffer ) {
	if ( first < 0 || num <= 0 || first + num > count || vertexBuffer != vertices || indexBuffer != indexes ) {
		return std::nullopt;
	}
	d3d12SceneRun_t run;
	run.signature = signature.Get();
	run.commands = buffer.Get();
	run.state = &state;
	run.offset = static_cast<uint64>( first ) * sizeof( d3d12SceneCommand_t );
	run.count = static_cast<uint32>( num );
	run.materials = std::span( materials ).subspan( static_cast<size_t>( first ), static_cast<size_t>( num ) );
	run.joints = std::span( joints ).subspan( static_cast<size_t>( first ), static_cast<size_t>( num ) );
	return run;
}
