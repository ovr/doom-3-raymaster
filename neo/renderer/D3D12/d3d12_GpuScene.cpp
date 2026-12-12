// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_GpuScene.h"

namespace {

constexpr uint32 NO_SAMPLER = 0xFFFFFFFF;

[[nodiscard]] D3D12_SHADER_RESOURCE_VIEW_DESC RawView( uint64 bytes ) {
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.NumElements = static_cast<UINT>( bytes / 4 );
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	return view;
}

} // namespace

idD3D12GpuScene::idD3D12GpuScene( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Graveyard & graveyard,
	idD3D12DescriptorPool & srvPool, idD3D12Barriers & barriers, idD3D12Uploader & uploader, idD3D12TextureStore & textures,
	idD3D12SamplerHeap & samplers ) : device( device ),
									  submitter( submitter ),
									  graveyard( graveyard ),
									  srvPool( srvPool ),
									  barriers( barriers ),
									  uploader( uploader ),
									  textures( textures ),
									  samplers( samplers ) {
	lightState.decays = true;
}

idD3D12GpuScene::~idD3D12GpuScene() {
	DropRecordTextures();
}

void idD3D12GpuScene::TextureReads( std::vector<d3d12GraphRead_t> & reads ) const {
	const auto add = [this, &reads]( textureHandle_t handle ) {
		if ( const std::optional<d3d12GraphRead_t> read = textures.Read( handle ) ) {
			reads.push_back( *read );
		}
	};
	for ( const auto & [handle, uses] : textureUses ) {
		add( handle );
	}
	for ( const textureHandle_t handle : lightTextures ) {
		add( handle );
	}
}

bool idD3D12GpuScene::WriteLights( std::span<const gpuSceneLightWrite_t> lights ) {
	numLights = 0;
	lightTextures.clear();
	if ( lights.empty() ) {
		return true;
	}
	const int count = static_cast<int>( lights.size() );
	if ( count > lightCapacity ) {
		const int grownCapacity = Max( count, Max( lightCapacity * 2, 64 ) );
		const uint64 bytes = static_cast<uint64>( grownCapacity ) * sizeof( gpuSceneLight_t );
		idComPtr<ID3D12Resource> grown = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, L"gpu scene lights" );
		if ( !grown ) {
			return false;
		}
		if ( lightBuffer ) {
			graveyard.Bury( std::move( lightBuffer ) ); // the graph keeps the state the passes before name it by
			graveyard.Bury( srvPool, lightSrv );
		}
		lightBuffer = std::move( grown );
		lightState = d3d12ResourceState_t();
		lightState.decays = true;
		lightCapacity = grownCapacity;
		lightSrv = srvPool.Allocate();
		srvPool.CreateSrv( lightSrv, *lightBuffer.Get(), RawView( bytes ) );
	}
	lightScratch.resize( lights.size() );
	lightRecordTextures.resize( lights.size() );
	for ( size_t i = 0; i < lights.size(); i++ ) {
		gpuSceneLight_t & light = lightScratch[i];
		light = lights[i].light;
		textureHandle_t sampled;
		light.projection = View( lights[i].textures[0], sampled );
		lightRecordTextures[i][0] = sampled;
		if ( sampled != textureHandle_t::NONE ) {
			lightTextures.push_back( sampled );
		}
		light.falloff = View( lights[i].textures[1], sampled );
		lightRecordTextures[i][1] = sampled;
		if ( sampled != textureHandle_t::NONE ) {
			lightTextures.push_back( sampled );
		}
	}
	uploader.BufferRange( *lightBuffer.Get(), lightState, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, 0,
		std::span( reinterpret_cast<const byte *>( lightScratch.data() ), lightScratch.size() * sizeof( gpuSceneLight_t ) ) );
	numLights = count;
	return true;
}

bool idD3D12GpuScene::WriteInstances( std::span<const gpuSceneInstance_t> written ) {
	if ( written.empty() ) {
		return true;
	}
	if ( !Reserve( instanceTable, static_cast<int>( written.size() ), sizeof( gpuSceneInstanceRecord_t ), L"gpu scene instances", false ) ) {
		return false;
	}
	instanceScratch.resize( written.size() );
	for ( size_t i = 0; i < written.size(); i++ ) {
		instanceScratch[i] = GpuScene_InstanceRecord( written[i] );
	}
	uploader.BufferRange( *instanceTable.buffer.Get(), instanceTable.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, 0,
		std::span( reinterpret_cast<const byte *>( instanceScratch.data() ), instanceScratch.size() * sizeof( gpuSceneInstanceRecord_t ) ) );
	return true;
}

bool idD3D12GpuScene::WriteSpaces( std::span<const gpuSceneSpace_t> spaces ) {
	if ( spaces.empty() || !Reserve( spaceTable, static_cast<int>( spaces.size() ), sizeof( gpuSceneSpace_t ), L"gpu scene spaces", false ) ) {
		return false;
	}
	uploader.BufferRange( *spaceTable.buffer.Get(), spaceTable.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, 0,
		std::span( reinterpret_cast<const byte *>( spaces.data() ), spaces.size_bytes() ) );
	return true;
}

std::array<d3d12GraphRead_t, 2> idD3D12GpuScene::TableReads() {
	return { d3d12GraphRead_t{ "gpu scene spaces", { spaceTable.buffer.Get(), &spaceTable.state, spaceTable.srv } },
		d3d12GraphRead_t{ "gpu scene materials", { materialTable.buffer.Get(), &materialTable.state, materialTable.srv } } };
}

void idD3D12GpuScene::DrawReads( uint32 material, std::vector<d3d12GraphRead_t> & reads ) const {
	if ( material >= recordTextures.size() ) {
		return;
	}
	for ( const textureHandle_t handle : recordTextures[material] ) {
		if ( const std::optional<d3d12GraphRead_t> read = textures.Read( handle ) ) {
			reads.push_back( *read );
		}
	}
}

uint32 idD3D12GpuScene::View( textureHandle_t handle, textureHandle_t & sampled ) {
	const d3d12Texture_t * texture = textures.Find( handle );
	if ( texture == nullptr || texture->role != textureRole_t::SAMPLED ) {
		sampled = textureHandle_t::NONE;
		return textures.Fallback( textureKind_t::TEX_2D ).index;
	}
	sampled = handle;
	return textures.SampledView( handle, textureKind_t::TEX_2D ).index;
}

void idD3D12GpuScene::SetRecordTexture( size_t record, int slot, textureHandle_t sampled ) {
	textureHandle_t & held = recordTextures[record][slot];
	if ( held == sampled ) {
		return;
	}
	if ( held != textureHandle_t::NONE ) {
		const auto found = textureUses.find( held );
		if ( --found->second == 0 ) {
			textureUses.erase( found );
		}
	}
	if ( sampled != textureHandle_t::NONE ) {
		textureUses[sampled]++;
	}
	held = sampled;
}

// The record holds the texture's sampler as it is now: a slot of its own count, so the texture may change its
// sampler or die without the slot going to another one.
void idD3D12GpuScene::SetRecordSampler( size_t record, int slot, textureHandle_t sampled ) {
	uint32 & held = recordSamplers[record][slot];
	const d3d12Texture_t * texture = ( sampled != textureHandle_t::NONE ) ? textures.Find( sampled ) : nullptr;
	const uint32 next = ( texture != nullptr ) ? samplers.Acquire( texture->sampler ) : NO_SAMPLER;
	if ( held != NO_SAMPLER ) {
		samplers.Release( held );
	}
	held = next;
}

void idD3D12GpuScene::DropRecordTextures() {
	for ( auto & held : recordTextures ) {
		held.fill( textureHandle_t::NONE );
	}
	for ( auto & held : recordSamplers ) {
		for ( uint32 & slot : held ) {
			if ( slot != NO_SAMPLER ) {
				samplers.Release( slot );
				slot = NO_SAMPLER;
			}
		}
	}
	textureUses.clear();
}

bool idD3D12GpuScene::Reserve( table_t & table, int records, size_t stride, const wchar_t * name, bool keep ) {
	if ( records <= table.capacity ) {
		return true;
	}
	const int grownCapacity = Max( records, table.capacity * 2 );
	const uint64 bytes = static_cast<uint64>( grownCapacity ) * stride;
	idComPtr<ID3D12Resource> grown = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, name );
	if ( !grown ) {
		return false;
	}
	d3d12ResourceState_t grownState;
	grownState.decays = true;
	if ( table.buffer ) {
		if ( keep && graph != nullptr ) {
			// the old table's nodes, the copy's source too, keep its state in the graph (RG3); the grown one takes the slot
			const uint64 kept = static_cast<uint64>( table.capacity ) * stride;
			ID3D12Resource * source = table.buffer.Get();
			ID3D12Resource * target = grown.Get();
			const d3d12GraphResource_t from = graph->Import( "gpu scene table", { source, &table.state } );
			graph->Retire( *source );
			table.state = grownState;
			const d3d12GraphResource_t to = graph->Import( "gpu scene grown table", { target, &table.state } );
			graph->AddPass( "gpu scene grow", d3d12GraphPass_t::COPY, { { from, d3d12GraphAccess_t::COPY_SOURCE }, { to, d3d12GraphAccess_t::COPY_DEST } }, [source, target, kept]( idD3D12GraphContext & context ) { context.List().CopyBufferRegion( target, 0, source, 0, kept ); }, true );
			graph->FlushPoint( ( groups != nullptr && groups->Depth() > 0 ) ? groups : nullptr );
			grownState = table.state;
		} else if ( keep ) {
			const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
			barriers.Transition( *table.buffer.Get(), table.state, D3D12_RESOURCE_STATE_COPY_SOURCE );
			barriers.Transition( *grown.Get(), grownState, D3D12_RESOURCE_STATE_COPY_DEST );
			barriers.Flush();
			submitter.List().CopyBufferRegion( grown.Get(), 0, table.buffer.Get(), 0, static_cast<uint64>( table.capacity ) * stride );
		}
		graveyard.Bury( std::move( table.buffer ) );
		graveyard.Bury( srvPool, table.srv );
	}
	table.buffer = std::move( grown );
	table.state = grownState;
	table.capacity = grownCapacity;
	table.srv = srvPool.Allocate();
	srvPool.CreateSrv( table.srv, *table.buffer.Get(), RawView( bytes ) );
	return true;
}

// A destroyed SAMPLED texture ends the scene only when a held record views it: a video or GUI image made again at
// another size must not drop every reflection.
bool idD3D12GpuScene::RecordTexturesLive() {
	if ( textures.SampledDestroyed() == sampledDestroyed ) {
		return true;
	}
	for ( const auto & [handle, uses] : textureUses ) {
		if ( textures.Find( handle ) == nullptr ) {
			return false;
		}
	}
	sampledDestroyed = textures.SampledDestroyed();
	return true;
}

// A delta's writes are all since base: they follow that update and any earlier one of its own frame (the first eye's).
gpuSceneRefusal_t idD3D12GpuScene::DeltaRefusal( const gpuSceneFrame_t & frame ) {
	if ( !valid ) {
		return gpuSceneRefusal_t::NOTHING_HELD;
	}
	if ( frame.sceneId != sceneId ) {
		return gpuSceneRefusal_t::OTHER_SCENE;
	}
	if ( frame.base > sequence || sequence >= frame.sequence ) {
		return gpuSceneRefusal_t::GAP;
	}
	if ( frame.staticGeneration != staticGeneration ) {
		return gpuSceneRefusal_t::STATIC_BUFFERS;
	}
	return RecordTexturesLive() ? gpuSceneRefusal_t::NONE : gpuSceneRefusal_t::TEXTURE_DESTROYED;
}

// One copy per run of consecutive records.
void idD3D12GpuScene::WriteGeometries( const gpuSceneFrame_t & frame ) {
	for ( int first = 0; first < frame.numWrites; ) {
		int end = first + 1;
		while ( end < frame.numWrites && frame.writes[end].index == frame.writes[end - 1].index + 1 ) {
			end++;
		}
		scratch.resize( static_cast<size_t>( end - first ) * sizeof( gpuSceneGeometry_t ) );
		for ( int i = first; i < end; i++ ) {
			const gpuSceneWrite_t & write = frame.writes[i];
			assert( write.index >= 0 && write.index < geometryTable.capacity );
			mirror[static_cast<size_t>( write.index )] = write.record;
			memcpy( scratch.data() + static_cast<size_t>( i - first ) * sizeof( gpuSceneGeometry_t ), &write.record, sizeof( write.record ) );
		}
		uploader.BufferRange( *geometryTable.buffer.Get(), geometryTable.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
			static_cast<uint64>( frame.writes[first].index ) * sizeof( gpuSceneGeometry_t ), scratch );
		stats.copies++;
		stats.bytes += scratch.size();
		first = end;
	}
}

void idD3D12GpuScene::TextureViewChanged( textureHandle_t texture ) {
	const uint32 view = textures.SampledView( texture, textureKind_t::TEX_2D ).index;
	for ( int index = 0; lightBuffer && index < numLights; index++ ) {
		gpuSceneLight_t & light = lightScratch[static_cast<size_t>( index )];
		const std::array<textureHandle_t, 2> & named = lightRecordTextures[static_cast<size_t>( index )];
		if ( named[0] != texture && named[1] != texture ) {
			continue;
		}
		light.projection = ( named[0] == texture ) ? view : light.projection;
		light.falloff = ( named[1] == texture ) ? view : light.falloff;
		uploader.BufferRange( *lightBuffer.Get(), lightState, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
			static_cast<uint64>( index ) * sizeof( gpuSceneLight_t ), std::span( reinterpret_cast<const byte *>( &light ), sizeof( light ) ) );
		stats.copies++;
		stats.bytes += sizeof( light );
	}
	if ( !textureUses.contains( texture ) || !materialTable.buffer ) {
		return;
	}
	for ( size_t index = 0; index < recordTextures.size() && index < materialMirror.size(); index++ ) {
		bool named = false;
		for ( int t = 0; t < GPU_SCENE_IMAGES; t++ ) {
			if ( recordTextures[index][t] == texture ) {
				materialMirror[index].textures[t] = view;
				named = true;
			}
		}
		if ( named ) {
			const gpuSceneMaterial_t & record = materialMirror[index];
			uploader.BufferRange( *materialTable.buffer.Get(), materialTable.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
				static_cast<uint64>( index ) * sizeof( gpuSceneMaterial_t ), std::span( reinterpret_cast<const byte *>( &record ), sizeof( record ) ) );
			stats.copies++;
			stats.bytes += sizeof( record );
		}
	}
}

void idD3D12GpuScene::WriteMaterials( const gpuSceneFrame_t & frame ) {
	for ( int first = 0; first < frame.numMaterialWrites; ) {
		int end = first + 1;
		while ( end < frame.numMaterialWrites && frame.materialWrites[end].index == frame.materialWrites[end - 1].index + 1 ) {
			end++;
		}
		scratch.resize( static_cast<size_t>( end - first ) * sizeof( gpuSceneMaterial_t ) );
		for ( int i = first; i < end; i++ ) {
			const gpuSceneMaterialWrite_t & write = frame.materialWrites[i];
			assert( write.index >= 0 && write.index < materialTable.capacity );
			const size_t index = static_cast<size_t>( write.index );
			gpuSceneMaterial_t & record = materialMirror[index];
			record = write.record;
			for ( int t = 0; t < GPU_SCENE_IMAGES; t++ ) {
				textureHandle_t sampled;
				record.textures[t] = View( write.textures[t], sampled );
				SetRecordTexture( index, t, sampled );
				SetRecordSampler( index, t, sampled );
				const uint32 slot = recordSamplers[index][t];
				record.samplers[t] = ( slot != NO_SAMPLER ) ? slot : samplers.FallbackSlot();
			}
			const d3d12Texture_t * diffuse = textures.Find( recordTextures[index][static_cast<int>( gpuSceneTexture_t::DIFFUSE )] );
			if ( diffuse != nullptr && diffuse->surface.RgbDiffuse() ) {
				record.flags |= gpuSceneMaterial_t::MAT_DIFFUSE_RGB;
			}
			pbr = pbr || ( record.flags & ( gpuSceneMaterial_t::MAT_ROUGHNESS | gpuSceneMaterial_t::MAT_METALNESS | gpuSceneMaterial_t::MAT_DIFFUSE_RGB ) ) != 0;
			memcpy( scratch.data() + static_cast<size_t>( i - first ) * sizeof( gpuSceneMaterial_t ), &record, sizeof( record ) );
		}
		uploader.BufferRange( *materialTable.buffer.Get(), materialTable.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
			static_cast<uint64>( frame.materialWrites[first].index ) * sizeof( gpuSceneMaterial_t ), scratch );
		first = end;
	}
}

bool idD3D12GpuScene::Update( const gpuSceneUpdate_t & update ) {
	const gpuSceneFrame_t & frame = *update.frame;
	refusal = gpuSceneRefusal_t::NONE;
	if ( device.IsLost() ) {
		valid = false;
		refusal = gpuSceneRefusal_t::DEVICE_LOST;
		return false;
	}
	if ( valid && frame.sceneId == sceneId && frame.sequence == sequence ) {
		return true;
	}
	const std::span<const gpuSceneInstance_t> written( frame.instances, static_cast<size_t>( frame.numInstances ) );
	refusal = frame.full ? gpuSceneRefusal_t::NONE : DeltaRefusal( frame );
	if ( refusal == gpuSceneRefusal_t::NONE
		&& ( !Reserve( geometryTable, frame.geometryCapacity, sizeof( gpuSceneGeometry_t ), L"gpu scene geometries", true )
			|| !Reserve( materialTable, frame.materialCapacity, sizeof( gpuSceneMaterial_t ), L"gpu scene materials", true )
			|| !WriteLights( std::span( frame.lights, static_cast<size_t>( frame.numLights ) ) ) || !WriteInstances( written ) ) ) {
		refusal = gpuSceneRefusal_t::NO_MEMORY;
	}
	if ( refusal != gpuSceneRefusal_t::NONE ) {
		valid = false;
		instances.clear();
		numLights = 0;
		return false;
	}
	std::array<uint32, GPU_SCENE_IMAGES> noSamplers;
	noSamplers.fill( NO_SAMPLER );
	mirror.resize( static_cast<size_t>( geometryTable.capacity ) );
	materialMirror.resize( static_cast<size_t>( materialTable.capacity ) );
	recordTextures.resize( static_cast<size_t>( materialTable.capacity ) );
	recordSamplers.resize( static_cast<size_t>( materialTable.capacity ), noSamplers );
	if ( frame.full ) {
		staticGeneration = frame.staticGeneration;
		sampledDestroyed = textures.SampledDestroyed();
		// the records it does not write are of no live slot: what they viewed may be dead
		DropRecordTextures();
		pbr = false;
	}

	stats = {};
	stats.full = frame.full;
	stats.writes = frame.numWrites;
	stats.materials = frame.numMaterialWrites;
	WriteGeometries( frame );
	WriteMaterials( frame );

	instances.assign( written.begin(), written.end() );
	staticVertexBuffer = update.staticVertexBuffer;
	staticIndexBuffer = update.staticIndexBuffer;
	frameVertexBuffer = update.frameVertexBuffer;
	frameIndexBuffer = update.frameIndexBuffer;
	traces = frame.trace;
	sceneId = frame.sceneId;
	sequence = frame.sequence;
	valid = true;
	return true;
}
