// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_GpuScene.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_LightClusters.h"
#include "d3d12_Output.h"

namespace {

// b0 of internal/lightClusters.hlsl.
struct clusterParms_t {
	float viewToWorld[3][4];
	float unproject[4];
	float viewSize[2];
	float nearDepth;
	uint32 lightsSrv;
	uint32 numLights;
	uint32 clustersUav;
	uint32 tiles[2];
	uint32 words;
	uint32 unused[3];
};
static_assert( sizeof( clusterParms_t ) == 112 );

// b1 of internal/lightClusterDebug.hlsl.
struct clusterDebugParms_t {
	float first[2];
	float projection[2];
	float nearDepth;
	uint32 depthSrv;
	uint32 clustersSrv;
	uint32 words;
	uint32 tiles[2];
	uint32 numLights;
	uint32 unused;
};
static_assert( sizeof( clusterDebugParms_t ) == 48 );

template<typename VIEW>
[[nodiscard]] VIEW RawView( uint64 bytes ) {
	VIEW view = {};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.Buffer.NumElements = static_cast<UINT>( bytes / 4 );
	if constexpr ( std::is_same_v<VIEW, D3D12_SHADER_RESOURCE_VIEW_DESC> ) {
		view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	} else {
		view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	}
	return view;
}

} // namespace

idD3D12LightClusters::idD3D12LightClusters( const idD3D12Device & owner, const idD3D12ComputeRootSignature & root, idD3D12InternalPasses & internalPasses,
	idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs ) : device( owner ),
																computeRoot( root ),
																passes( internalPasses ),
																graveyard( graves ),
																srvPool( srvs ) {
}

bool idD3D12LightClusters::Reserve( idD3D12RenderGraph & graph, uint64 bytes ) {
	if ( bytes <= capacity ) {
		return true;
	}
	const uint64 grownBytes = Max( bytes, capacity * 2 );
	idComPtr<ID3D12Resource> grown = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, grownBytes, D3D12_RESOURCE_STATE_COMMON, L"doom3 light clusters",
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !grown ) {
		return false;
	}
	if ( buffer ) {
		graph.Sync(); // a view before may have named the old buffer by its state, which the new one takes
		graveyard.Bury( std::move( buffer ) );
		graveyard.Bury( srvPool, srv );
		graveyard.Bury( srvPool, uav );
	}
	buffer = std::move( grown );
	state = d3d12ResourceState_t();
	state.decays = true;
	capacity = grownBytes;
	srv = srvPool.Allocate();
	uav = srvPool.Allocate();
	srvPool.CreateSrv( srv, *buffer.Get(), RawView<D3D12_SHADER_RESOURCE_VIEW_DESC>( grownBytes ) );
	srvPool.CreateUav( uav, *buffer.Get(), RawView<D3D12_UNORDERED_ACCESS_VIEW_DESC>( grownBytes ) );
	return true;
}

bool idD3D12LightClusters::Build( idD3D12RenderGraph & graph, idD3D12GpuScene & gpuScene, const rtView_t & view, const renderRect_t & viewport,
	idD3D12DebugGroups * groups ) {
	grid = lightClusterGrid_t();
	if ( device.IsLost() || !gpuScene.Valid() || viewport.width <= 0 || viewport.height <= 0 ) {
		return false;
	}
	const float * projection = view.viewToClip;
	const lightClusterGrid_t next = R_LightClusterGrid( viewport.width, viewport.height, gpuScene.NumLights(), -0.5f * projection[14] );
	if ( next.nearDepth <= 0.0f || projection[0] == 0.0f || projection[5] == 0.0f ) {
		return false;
	}
	if ( next.numLights == 0 ) {
		grid = next;
		return true;
	}
	if ( !pipeline ) {
		const d3d12HlslStage_t & stage = passes.Stage( "internal_lightClusters" );
		pipeline = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, L"doom3 light clusters" );
	}
	if ( !pipeline || gpuScene.LightBuffer() == nullptr || !Reserve( graph, next.Bytes() ) ) {
		return false;
	}

	clusterParms_t base = {};
	// the inverse of a rotation and a translation, GL's columns
	const float * m = view.worldToView;
	for ( int row = 0; row < 3; row++ ) {
		for ( int column = 0; column < 3; column++ ) {
			base.viewToWorld[row][column] = m[row * 4 + column];
		}
		base.viewToWorld[row][3] = -( m[row * 4 + 0] * m[12] + m[row * 4 + 1] * m[13] + m[row * 4 + 2] * m[14] );
	}
	base.unproject[0] = 1.0f / projection[0];
	base.unproject[1] = 1.0f / projection[5];
	base.unproject[2] = projection[8];
	base.unproject[3] = projection[9];
	base.viewSize[0] = static_cast<float>( viewport.width );
	base.viewSize[1] = static_cast<float>( viewport.height );
	base.nearDepth = next.nearDepth;
	base.numLights = static_cast<uint32>( next.numLights );
	base.tiles[0] = static_cast<uint32>( next.tilesX );
	base.tiles[1] = static_cast<uint32>( next.tilesY );
	base.words = static_cast<uint32>( next.words );

	const d3d12GraphResource_t lights = graph.Import( "gpu scene lights", { gpuScene.LightBuffer(), &gpuScene.LightBufferState(), gpuScene.LightBufferSrv(), {}, {}, 0, 0 } );
	const d3d12GraphResource_t clusters = graph.Import( "light clusters", { buffer.Get(), &state, srv, uav, {}, 0, 0 } );
	const uint32 threads = static_cast<uint32>( next.Clusters() );
	graph.AddPass( "light clusters", d3d12GraphPass_t::COMPUTE, { { lights, d3d12GraphAccess_t::SRV }, { clusters, d3d12GraphAccess_t::UAV } },
		[this, base, lights, clusters, threads]( idD3D12GraphContext & context ) {
			clusterParms_t parms = base;
			parms.lightsSrv = context.Srv( lights );
			parms.clustersUav = context.Uav( clusters );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, threads );
		} );
	graph.FlushPoint( groups );
	grid = next;
	return true;
}

void idD3D12LightClusters::Debug( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const rtView_t & view, const renderRect_t & viewport,
	idD3D12DebugGroups * groups ) {
	idD3D12SceneTarget::surface_t & output = scene.Color( false );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	const int x1 = Min( viewport.x + viewport.width, scene.Width() );
	const int y1 = Min( viewport.y + viewport.height, scene.Height() );
	const renderRect_t rect = { Max( viewport.x, 0 ), Max( viewport.y, 0 ), x1 - Max( viewport.x, 0 ), y1 - Max( viewport.y, 0 ) };
	if ( device.IsLost() || grid.tilesX == 0 || !output.resource || !depth.resource || rect.width <= 0 || rect.height <= 0
		|| ( grid.numLights > 0 && !buffer ) ) {
		return;
	}
	if ( !debug ) {
		debug = passes.CreatePipeline( passes.Stage( "internal_lightClusterDebug" ).code, d3d12TargetId_t::Of( false ).ColorView(),
			static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"doom3 light cluster debug" );
	}
	if ( !debug ) {
		return;
	}
	const uint32 width = static_cast<uint32>( scene.Width() );
	const uint32 height = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t target = graph.Import( "Output", { output.resource.Get(), &output.state, output.srv, {}, scene.Rtv( false ), width, height } );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, width, height } );
	std::vector<d3d12GraphUse_t> uses = { { target, d3d12GraphAccess_t::RTV, 0 }, { depthUse, d3d12GraphAccess_t::DEPTH_READ } };
	d3d12GraphResource_t clusters;
	if ( grid.numLights > 0 ) {
		clusters = graph.Import( "light clusters", { buffer.Get(), &state, srv, uav, {}, 0, 0 } );
		uses.push_back( { clusters, d3d12GraphAccess_t::SRV } );
	}

	clusterDebugParms_t base = {};
	base.first[0] = static_cast<float>( viewport.x );
	base.first[1] = static_cast<float>( viewport.y );
	base.projection[0] = view.viewToClip[10];
	base.projection[1] = view.viewToClip[14];
	base.nearDepth = grid.nearDepth;
	base.words = static_cast<uint32>( grid.words );
	base.tiles[0] = static_cast<uint32>( grid.tilesX );
	base.tiles[1] = static_cast<uint32>( grid.tilesY );
	base.numLights = static_cast<uint32>( grid.numLights );
	ID3D12PipelineState * pso = debug.Get();
	graph.AddPass( "light cluster debug", d3d12GraphPass_t::RASTER, uses, [pso, base, target, depthUse, clusters, rect]( idD3D12GraphContext & context ) {
		clusterDebugParms_t parms = base;
		parms.depthSrv = context.Srv( depthUse );
		parms.clustersSrv = clusters.IsValid() ? context.Srv( clusters ) : 0;
		const d3d12UploadSpan_t span = context.Parms( parms );
		context.Draw( *pso, target, 0, rect, span );
	} );
	graph.FlushPoint( groups );
}
