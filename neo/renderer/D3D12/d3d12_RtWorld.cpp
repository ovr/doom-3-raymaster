// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_GpuScene.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_RtWorld.h"

#include <bit>

namespace {

// b0 of internal/lightGrid.hlsl.
struct lightGridParms_t {
	float origin[4];
	uint32 lightsSrv;
	uint32 numLights;
	uint32 gridUav;
	uint32 words;
};
static_assert( sizeof( lightGridParms_t ) == 32 );

// b0 of internal/rtCacheResolve.hlsl.
struct cacheResolveParms_t {
	float eye[4]; // w 1 / preExposure
	uint32 entriesUav;
	uint32 accumUav;
	uint32 touchedUav;
	uint32 capacity;
	uint32 parity;
	uint32 most;
	uint32 unused[2];
};
static_assert( sizeof( cacheResolveParms_t ) == 48 );

// The shaders' rows of threads: a dispatch has at most 65535 groups a side.
constexpr uint32 THREAD_ROW = 65536;

constexpr uint64 TOUCHED_FIRST = 8; // the two counters, then the list
// two samples per texel that samples, one face per cascade each
constexpr uint32 TOUCHED_CAPACITY = idD3D12IrradianceCache::MAX_SAMPLES * 2 * idD3D12IrradianceCache::CASCADES;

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

void DispatchRows( idD3D12GraphContext & context, const d3d12ComputePipeline_t & pipeline, const d3d12UploadSpan_t & span, uint64 threads ) {
	const uint32 x = static_cast<uint32>( Min<uint64>( threads, THREAD_ROW ) );
	const uint32 y = static_cast<uint32>( ( threads + THREAD_ROW - 1 ) / THREAD_ROW );
	context.Dispatch( pipeline, &span, x, y );
}

} // namespace

idD3D12LightGrid::idD3D12LightGrid( const idD3D12Device & owner, const idD3D12ComputeRootSignature & root, idD3D12InternalPasses & internalPasses,
	idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs ) : device( owner ),
																computeRoot( root ),
																passes( internalPasses ),
																graveyard( graves ),
																srvPool( srvs ) {
}

bool idD3D12LightGrid::Reserve( uint64 bytes ) {
	if ( bytes <= capacity ) {
		return true;
	}
	const uint64 grownBytes = Max( bytes, capacity * 2 );
	idComPtr<ID3D12Resource> grown = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, grownBytes, D3D12_RESOURCE_STATE_COMMON, L"doom3 light grid",
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !grown ) {
		return false;
	}
	if ( buffer ) {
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
	built.reset();
	return true;
}

d3d12LightGridUse_t idD3D12LightGrid::Use( idD3D12RenderGraph & graph, idD3D12GpuScene & gpuScene, const rtView_t & view ) {
	d3d12LightGridUse_t use;
	const int numLights = gpuScene.NumLights();
	if ( device.IsLost() || !gpuScene.Valid() || numLights <= 0 || gpuScene.LightBuffer() == nullptr ) {
		return use;
	}
	if ( !pipeline ) {
		const d3d12HlslStage_t & stage = passes.Stage( "internal_lightGrid" );
		pipeline = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, L"doom3 light grid" );
	}
	const uint32 words = static_cast<uint32>( ( numLights + 31 ) / 32 );
	const uint64 cells = static_cast<uint64>( d3d12LightGridUse_t::DIMS[0] ) * d3d12LightGridUse_t::DIMS[1] * d3d12LightGridUse_t::DIMS[2];
	if ( !pipeline || !Reserve( cells * words * 4 ) ) {
		return use;
	}
	// the eye's cell in the middle, the corner on whole cells so that a cell's lights do not move with the eye
	built_t next;
	next.words = words;
	next.numLights = static_cast<uint32>( numLights );
	for ( int axis = 0; axis < 3; axis++ ) {
		next.cell[axis] = static_cast<int>( idMath::Floor( view.origin[axis] / d3d12LightGridUse_t::CELL ) ) - d3d12LightGridUse_t::DIMS[axis] / 2;
		use.origin[axis] = static_cast<float>( next.cell[axis] ) * d3d12LightGridUse_t::CELL;
	}
	use.words = words;
	use.grid = graph.Import( "light grid", { buffer.Get(), &state, srv, uav, {}, 0, 0 } );
	const bool same = built && built->words == next.words && built->numLights == next.numLights && built->cell[0] == next.cell[0]
		&& built->cell[1] == next.cell[1] && built->cell[2] == next.cell[2];
	if ( same ) {
		return use;
	}

	lightGridParms_t base = {};
	base.origin[0] = use.origin[0];
	base.origin[1] = use.origin[1];
	base.origin[2] = use.origin[2];
	base.numLights = next.numLights;
	base.words = words;
	const d3d12GraphResource_t lights = graph.Import( "gpu scene lights", { gpuScene.LightBuffer(), &gpuScene.LightBufferState(), gpuScene.LightBufferSrv(), {}, {}, 0, 0 } );
	const d3d12GraphResource_t grid = use.grid;
	const uint64 threads = cells * words;
	graph.AddPass( "light grid", d3d12GraphPass_t::COMPUTE, { { lights, d3d12GraphAccess_t::SRV }, { grid, d3d12GraphAccess_t::UAV } },
		[this, base, lights, grid, threads]( idD3D12GraphContext & context ) {
			lightGridParms_t parms = base;
			parms.lightsSrv = context.Srv( lights );
			parms.gridUav = context.Uav( grid );
			const d3d12UploadSpan_t span = context.Parms( parms );
			DispatchRows( context, pipeline, span, threads );
		} );
	built = next;
	return use;
}

idD3D12IrradianceCache::idD3D12IrradianceCache( const idD3D12Device & owner, const idD3D12ComputeRootSignature & root,
	idD3D12InternalPasses & internalPasses, idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs ) : device( owner ),
																										computeRoot( root ),
																										passes( internalPasses ),
																										graveyard( graves ),
																										srvPool( srvs ) {
}

bool idD3D12IrradianceCache::Make( buffer_t & made, uint64 bytes, const wchar_t * name ) {
	made.buffer = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, name, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !made.buffer ) {
		return false;
	}
	made.state = d3d12ResourceState_t();
	made.state.decays = true;
	made.srv = srvPool.Allocate();
	made.uav = srvPool.Allocate();
	srvPool.CreateSrv( made.srv, *made.buffer.Get(), RawView<D3D12_SHADER_RESOURCE_VIEW_DESC>( bytes ) );
	srvPool.CreateUav( made.uav, *made.buffer.Get(), RawView<D3D12_UNORDERED_ACCESS_VIEW_DESC>( bytes ) );
	return true;
}

void idD3D12IrradianceCache::Bury( buffer_t & buried ) {
	if ( buried.buffer ) {
		graveyard.Bury( std::move( buried.buffer ) );
		graveyard.Bury( srvPool, buried.srv );
		graveyard.Bury( srvPool, buried.uav );
	}
	buried = buffer_t();
}

void idD3D12IrradianceCache::Release() {
	Bury( entries );
	Bury( accum );
	Bury( touched );
	cleared = false;
}

std::optional<d3d12IrradianceCacheUse_t> idD3D12IrradianceCache::Use( idD3D12RenderGraph & graph, bool write ) {
	if ( device.IsLost() ) {
		return std::nullopt;
	}
	if ( !entries.buffer ) {
		// the clear pass below empties them: WARP's new buffers hold what their memory held
		if ( !Make( entries, FACES_TOTAL * 8, L"doom3 irradiance cache" ) || !Make( accum, FACES_TOTAL * 16, L"doom3 irradiance cache sums" )
			|| !Make( touched, TOUCHED_FIRST + static_cast<uint64>( TOUCHED_CAPACITY ) * 4, L"doom3 irradiance cache touched" ) ) {
			Release();
			return std::nullopt;
		}
		cleared = false;
	}
	if ( !resolve ) {
		const d3d12HlslStage_t & stage = passes.Stage( "internal_rtCacheResolve" );
		resolve = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, L"doom3 rt cache resolve" );
		const d3d12HlslStage_t & clearStage = passes.Stage( "internal_rtCacheClear" );
		clear = D3D12_CreateComputePipeline( device, computeRoot, clearStage.code, clearStage.reflection, L"doom3 rt cache clear" );
	}
	if ( !resolve || !clear ) {
		return std::nullopt;
	}
	d3d12IrradianceCacheUse_t use;
	use.entries = graph.Import( "rt cache", { entries.buffer.Get(), &entries.state, entries.srv, entries.uav, {}, 0, 0 } );
	if ( write || !cleared ) {
		use.accum = graph.Import( "rt cache sums", { accum.buffer.Get(), &accum.state, accum.srv, accum.uav, {}, 0, 0 } );
		use.touched = graph.Import( "rt cache touched", { touched.buffer.Get(), &touched.state, touched.srv, touched.uav, {}, 0, 0 } );
	}
	if ( !cleared ) {
		const d3d12GraphResource_t faces = use.entries;
		const d3d12GraphResource_t sums = use.accum;
		const d3d12GraphResource_t list = use.touched;
		graph.AddPass( "rt cache clear", d3d12GraphPass_t::COMPUTE,
			{ { faces, d3d12GraphAccess_t::UAV }, { sums, d3d12GraphAccess_t::UAV }, { list, d3d12GraphAccess_t::UAV } },
			[this, faces, sums, list]( idD3D12GraphContext & context ) {
				cacheResolveParms_t parms = {};
				parms.entriesUav = context.Uav( faces );
				parms.accumUav = context.Uav( sums );
				parms.touchedUav = context.Uav( list );
				const d3d12UploadSpan_t span = context.Parms( parms );
				DispatchRows( context, clear, span, FACES_TOTAL );
			} );
		cleared = true;
	}
	if ( write ) {
		use.capacity = TOUCHED_CAPACITY;
		use.parity = resolves & 1u;
	} else {
		use.accum = {};
		use.touched = {};
	}
	return use;
}

void idD3D12IrradianceCache::Resolve( idD3D12RenderGraph & graph, const d3d12IrradianceCacheUse_t & use, const rtView_t & view, float preExposure,
	int history ) {
	if ( !use.accum.IsValid() || !use.touched.IsValid() ) {
		return;
	}
	cacheResolveParms_t base = {};
	base.eye[0] = view.origin[0];
	base.eye[1] = view.origin[1];
	base.eye[2] = view.origin[2];
	base.eye[3] = 1.0f / Max( preExposure, 1e-6f );
	base.capacity = use.capacity;
	base.parity = use.parity;
	base.most = static_cast<uint32>( idMath::ClampInt( 1, 255, history ) );
	const d3d12GraphResource_t faces = use.entries;
	const d3d12GraphResource_t sums = use.accum;
	const d3d12GraphResource_t list = use.touched;
	graph.AddPass( "rt cache resolve", d3d12GraphPass_t::COMPUTE,
		{ { faces, d3d12GraphAccess_t::UAV }, { sums, d3d12GraphAccess_t::UAV }, { list, d3d12GraphAccess_t::UAV } },
		[this, base, faces, sums, list]( idD3D12GraphContext & context ) {
			cacheResolveParms_t parms = base;
			parms.entriesUav = context.Uav( faces );
			parms.accumUav = context.Uav( sums );
			parms.touchedUav = context.Uav( list );
			const d3d12UploadSpan_t span = context.Parms( parms );
			DispatchRows( context, resolve, span, parms.capacity );
		} );
	resolves++;
}

idD3D12IrradianceVolume::idD3D12IrradianceVolume( const idD3D12Device & owner, const idD3D12ComputeRootSignature & root,
	idD3D12InternalPasses & internalPasses, idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs ) : device( owner ),
																										computeRoot( root ),
																										passes( internalPasses ),
																										graveyard( graves ),
																										srvPool( srvs ) {
}

void idD3D12IrradianceVolume::Release() {
	if ( buffer ) {
		graveyard.Bury( std::move( buffer ) );
		graveyard.Bury( srvPool, srv );
		graveyard.Bury( srvPool, uav );
	}
	buffer = nullptr;
	srv = d3d12Descriptor_t();
	uav = d3d12Descriptor_t();
	cleared = false;
	updated = false;
}

d3d12VolumeResources_t idD3D12IrradianceVolume::Resources( float scale, std::vector<d3d12GraphRead_t> & reads ) {
	d3d12VolumeResources_t resources;
	if ( !buffer || !updated || device.IsLost() ) {
		return resources;
	}
	resources.words[d3d12VolumeResources_t::PROBES] = srv.index;
	for ( int i = 0; i < 3; i++ ) {
		resources.words[d3d12VolumeResources_t::EYE + i] = std::bit_cast<uint32>( updatedEye[i] );
	}
	resources.words[d3d12VolumeResources_t::SCALE] = std::bit_cast<uint32>( scale );
	reads.push_back( { "rt volume", { buffer.Get(), &state, srv }, d3d12GraphAccess_t::SRV } );
	return resources;
}

d3d12GraphResource_t idD3D12IrradianceVolume::Use( idD3D12RenderGraph & graph ) {
	if ( device.IsLost() ) {
		return {};
	}
	constexpr uint64 BYTES = static_cast<uint64>( PROBES ) * PROBE_BYTES;
	if ( !buffer ) {
		// the clear pass below empties it, as the cache's
		buffer = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_STATE_COMMON, L"doom3 irradiance volume",
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
		if ( !buffer ) {
			return {};
		}
		state = d3d12ResourceState_t();
		state.decays = true;
		srv = srvPool.Allocate();
		uav = srvPool.Allocate();
		srvPool.CreateSrv( srv, *buffer.Get(), RawView<D3D12_SHADER_RESOURCE_VIEW_DESC>( BYTES ) );
		srvPool.CreateUav( uav, *buffer.Get(), RawView<D3D12_UNORDERED_ACCESS_VIEW_DESC>( BYTES ) );
		cleared = false;
	}
	if ( !clear ) {
		const d3d12HlslStage_t & stage = passes.Stage( "internal_rtVolumeClear" );
		clear = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, L"doom3 rt volume clear" );
		if ( !clear ) {
			return {};
		}
	}
	const d3d12GraphResource_t probes = graph.Import( "rt volume", { buffer.Get(), &state, srv, uav, {}, 0, 0 } );
	if ( !cleared ) {
		graph.AddPass( "rt volume clear", d3d12GraphPass_t::COMPUTE, { { probes, d3d12GraphAccess_t::UAV } }, [this, probes]( idD3D12GraphContext & context ) {
			rtVolumeParms_t parms = {};
			parms.probesUav = context.Uav( probes );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( clear, &span, PROBES, 1 );
		} );
		cleared = true;
	}
	return probes;
}
