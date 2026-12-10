// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include <bit>

#include "../tr_local.h"
#include "d3d12_RayTracing.h"
#include "d3d12_Skinning.h"

namespace {

constexpr uint64 AS_ALIGN = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;

[[nodiscard]] constexpr uint64 Align( uint64 bytes, uint64 alignment = AS_ALIGN ) {
	return ( bytes + alignment - 1 ) & ~( alignment - 1 );
}

[[nodiscard]] D3D12_SHADER_RESOURCE_VIEW_DESC RawSrv( uint64 bytes ) {
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.NumElements = static_cast<UINT>( bytes / 4 );
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	return view;
}

// The triangles every ray takes at once: no alpha test, and a shadow caster, since the shadow rays look at the rest
// (a lamp's noshadows model around its light).
[[nodiscard]] bool BlasOpaque( const gpuSceneGeometry_t & record ) {
	constexpr uint32 BOTH = gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW;
	return ( record.flags & BOTH ) == BOTH;
}

// vertices: the geometry's first idDrawVert, or of R26's skinned vertices with their stride.
[[nodiscard]] D3D12_RAYTRACING_GEOMETRY_DESC Triangles( const gpuSceneGeometry_t & record, D3D12_GPU_VIRTUAL_ADDRESS vertices,
	D3D12_GPU_VIRTUAL_ADDRESS indexes, UINT64 stride = sizeof( idDrawVert ) ) {
	D3D12_RAYTRACING_GEOMETRY_DESC desc = {};
	desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	desc.Flags = BlasOpaque( record ) ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
	desc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	desc.Triangles.IndexCount = record.numIndexes;
	desc.Triangles.VertexCount = record.numVerts;
	desc.Triangles.IndexBuffer = indexes + record.indexOffset;
	desc.Triangles.VertexBuffer = { vertices + DRAWVERT_XYZ_OFFSET, stride };
	static_assert( DRAWVERT_XYZ_OFFSET == SKINNEDVERT_XYZ_OFFSET );
	return desc;
}

} // namespace

idD3D12BlasArena::idD3D12BlasArena( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12Graveyard & graves, const wchar_t * label ) : device( owner ),
																																				 submitter( submit ),
																																				 graveyard( graves ),
																																				 name( label ) {
}

std::optional<idD3D12BlasArena::range_t> idD3D12BlasArena::Allocate( uint64 bytes ) {
	bytes = Align( Max( bytes, 1ull ) );
	for ( size_t c = 0; c < chunks.size(); c++ ) {
		std::map<uint64, uint64> & holes = chunks[c].holes;
		for ( auto it = holes.begin(); it != holes.end(); ++it ) {
			if ( it->second < bytes ) {
				continue;
			}
			const range_t range = { static_cast<uint32>( c ), it->first, bytes };
			const uint64 rest = it->second - bytes;
			holes.erase( it );
			if ( rest > 0 ) {
				holes.emplace( range.offset + bytes, rest );
			}
			return range;
		}
	}
	const uint64 chunkBytes = Max( CHUNK, Align( bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT ) );
	idComPtr<ID3D12Resource> made = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, chunkBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
		name, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !made ) {
		return std::nullopt;
	}
	// the first released slot: the ranges of the others keep their chunk index
	const auto empty = std::ranges::find_if( chunks, []( const chunk_t & chunk ) { return !chunk.resource; } );
	const uint32 index = static_cast<uint32>( std::distance( chunks.begin(), empty ) );
	chunk_t & chunk = ( empty != chunks.end() ) ? *empty : chunks.emplace_back();
	chunk.resource = std::move( made );
	chunk.state = {};
	chunk.state.current = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
	chunk.bytes = chunkBytes;
	if ( chunkBytes > bytes ) {
		chunk.holes.emplace( bytes, chunkBytes - bytes );
	}
	return range_t{ index, 0, bytes };
}

void idD3D12BlasArena::Free( const range_t & range ) {
	frees++;
	if ( range.bytes > 0 && range.chunk < chunks.size() ) {
		freed.push_back( { 0, frees, range } );
	}
}

void idD3D12BlasArena::Stamp( uint64 upTo ) {
	const uint64 fence = submitter.PendingFence();
	for ( freed_t & entry : freed ) {
		if ( entry.fence == 0 && entry.serial <= upTo ) {
			entry.fence = fence;
		}
	}
}

void idD3D12BlasArena::Retire() {
	const uint64 waited = submitter.WaitedFence();
	size_t kept = 0;
	for ( const freed_t & entry : freed ) {
		if ( entry.fence == 0 || entry.fence > waited ) {
			freed[kept++] = entry;
		} else {
			Merge( entry.range );
		}
	}
	freed.resize( kept );
	// a buffer that holds nothing goes, but the first: a camera cut's uncompacted builds stay resident no longer
	for ( size_t c = 1; c < chunks.size(); c++ ) {
		chunk_t & chunk = chunks[c];
		if ( chunk.resource && chunk.holes.size() == 1 && chunk.holes.begin()->second == chunk.bytes ) {
			graveyard.Bury( std::move( chunk.resource ) );
			chunk.holes.clear();
			chunk.bytes = 0;
		}
	}
}

void idD3D12BlasArena::Merge( const range_t & range ) {
	std::map<uint64, uint64> & holes = chunks[range.chunk].holes;
	uint64 offset = range.offset;
	uint64 bytes = range.bytes;
	const auto next = holes.lower_bound( offset );
	if ( next != holes.begin() ) {
		const auto before = std::prev( next );
		if ( before->first + before->second == offset ) {
			offset = before->first;
			bytes += before->second;
			holes.erase( before );
		}
	}
	if ( next != holes.end() && offset + bytes == next->first ) {
		bytes += next->second;
		holes.erase( next );
	}
	holes.emplace( offset, bytes );
}

void idD3D12BlasArena::Drop() {
	for ( chunk_t & chunk : chunks ) {
		graveyard.Bury( std::move( chunk.resource ) );
	}
	chunks.clear();
	freed.clear();
}

idD3D12RayTracing::idD3D12RayTracing( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12Graveyard & graves,
	idD3D12DescriptorPool & srvs, idD3D12Barriers & barrierBatch, idD3D12Uploader & copies, idD3D12BufferStore & bufferStore, uint64 unused,
	uint64 budget ) : device( owner ),
					  submitter( submit ),
					  graveyard( graves ),
					  srvPool( srvs ),
					  barriers( barrierBatch ),
					  uploader( copies ),
					  buffers( bufferStore ),
					  unusedBuilds( unused ),
					  scratchBudget( budget ),
					  builtArena( owner, submit, graves, L"doom3 rt blas" ),
					  compactedArena( owner, submit, graves, L"doom3 rt blas compacted" ),
					  ownArena( owner, submit, graves, L"doom3 rt blas own" ) {
	scratchState.decays = true;
	tableState.decays = true;
	sizesState.decays = true;
	tlasState.current = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
}

d3d12Descriptor_t idD3D12RayTracing::SkinnedVerticesSrv() const {
	return ( skinning != nullptr ) ? skinning->Srv() : d3d12Descriptor_t{};
}

ID3D12Resource * idD3D12RayTracing::SkinnedVertices() const {
	return ( skinning != nullptr ) ? skinning->Buffer() : nullptr;
}

d3d12ResourceState_t & idD3D12RayTracing::SkinnedVerticesState() {
	assert( skinning != nullptr );
	return skinning->State();
}

std::optional<uint32> idD3D12RayTracing::SkinnedBase( bufferHandle_t vertexBuffer, const gpuSceneInstance_t & instance,
	std::span<const gpuSceneGeometry_t> records ) const {
	if ( skinning == nullptr || !skinning->Valid() || records.empty() ) {
		return std::nullopt;
	}
	std::optional<uint32> base;
	for ( const gpuSceneGeometry_t & record : records ) {
		const std::optional<uint32> first = skinning->Find( vertexBuffer, static_cast<int>( record.vertexOffset / sizeof( idDrawVert ) ),
			instance.jointBuffer, instance.jointOffset );
		const uint32 before = record.skinnedOffset / SKINNED_VERT_BYTES;
		if ( !first || *first < before || ( base && *base != *first - before ) ) {
			return std::nullopt;
		}
		base = *first - before;
	}
	return base;
}

void idD3D12RayTracing::CreateDefaults() {
	sizes = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, MAX_SIZES * sizeof( uint64 ), D3D12_RESOURCE_STATE_COMMON, L"doom3 rt blas sizes",
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	sizesReadback = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_READBACK, MAX_SIZES * sizeof( uint64 ), D3D12_RESOURCE_STATE_COPY_DEST,
		L"doom3 rt blas sizes readback" );
}

bool idD3D12RayTracing::Reserve( idComPtr<ID3D12Resource> & buffer, d3d12ResourceState_t & state, uint64 & capacity, uint64 bytes,
	D3D12_RESOURCE_STATES initial, const wchar_t * name ) {
	if ( buffer && bytes <= capacity ) {
		return true;
	}
	// powers of two, so that a scene growing a little each frame does not make a buffer each frame
	const uint64 grown = Max( std::bit_ceil( Max( bytes, AS_ALIGN ) ), capacity * 2 );
	idComPtr<ID3D12Resource> made = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_DEFAULT, grown, initial, name, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !made ) {
		return false;
	}
	if ( buffer ) {
		barriers.Flush(); // the batch may still name the old state
		graveyard.Bury( std::move( buffer ) );
	}
	d3d12ResourceState_t fresh;
	fresh.decays = state.decays;
	fresh.current = initial;
	state = fresh;
	buffer = std::move( made );
	capacity = grown;
	return true;
}

// A raw view of each static buffer the hits read; the views of dead buffers go to the graveyard.
d3d12Descriptor_t idD3D12RayTracing::BufferSrv( bufferHandle_t handle ) {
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
	const d3d12Buffer_t * buffer = buffers.Find( handle );
	if ( buffer == nullptr ) {
		return {};
	}
	const d3d12Descriptor_t slot = srvPool.Allocate();
	srvPool.CreateSrv( slot, *buffer->resource.Get(), RawSrv( buffer->bytes ) );
	bufferSrvs.emplace_back( handle, slot );
	return slot;
}

void idD3D12RayTracing::DropCache() {
	builtArena.Drop();
	compactedArena.Drop();
	ownArena.Drop();
	cache.clear();
	ownCache.clear();
	pending.clear();
}

// The sizes of a list Waited() has passed; an entry built again since takes none of the old one's.
void idD3D12RayTracing::ReadCompactedSizes() {
	if ( pending.empty() || submitter.WaitedFence() < pendingFence ) {
		return;
	}
	void * mapped = nullptr;
	const D3D12_RANGE everything = { 0, MAX_SIZES * sizeof( uint64 ) };
	// a failed map answers nothing: its entries are asked again
	const uint64 * read = device.Check( sizesReadback->Map( 0, &everything, &mapped ), "Map (rt blas sizes)" ) ? static_cast<const uint64 *>( mapped ) : nullptr;
	for ( const pendingSize_t & size : pending ) {
		auto found = cache.find( size.key );
		if ( found == cache.end() || found->second.builtAt != size.builtAt ) {
			continue;
		}
		blas_t & entry = found->second;
		entry.asked = false;
		if ( read == nullptr ) {
			continue;
		}
		if ( read[size.slot] > 0 && Align( read[size.slot] ) < entry.bytes ) {
			entry.compactedBytes = read[size.slot];
		} else {
			entry.compacted = true; // nothing to gain
		}
	}
	if ( read != nullptr ) {
		const D3D12_RANGE nothingWritten = { 0, 0 };
		sizesReadback->Unmap( 0, &nothingWritten );
	}
	pending.clear();
}

void idD3D12RayTracing::Compact() {
	for ( auto & [key, entry] : cache ) {
		if ( static_cast<int>( compactions.size() ) >= MAX_COMPACTIONS ) {
			break;
		}
		if ( entry.compacted || entry.compactedBytes == 0 ) {
			continue;
		}
		const std::optional<idD3D12BlasArena::range_t> range = compactedArena.Allocate( entry.compactedBytes );
		if ( !range ) {
			return;
		}
		compactions.push_back( { &entry, entry.range } );
		entry.arena = &compactedArena;
		entry.range = *range;
		entry.bytes = range->bytes;
		entry.compacted = true;
		entry.compactedBytes = 0;
	}
}

void idD3D12RayTracing::Evict() {
	for ( auto it = cache.begin(); it != cache.end(); ) {
		if ( builds - it->second.lastUsed > unusedBuilds ) {
			it->second.arena->Free( it->second.range );
			it = cache.erase( it );
		} else {
			++it;
		}
	}
	for ( auto it = ownCache.begin(); it != ownCache.end(); ) {
		if ( builds - it->second.lastUsed > unusedBuilds ) {
			ownArena.Free( it->second.range );
			it = ownCache.erase( it );
		} else {
			++it;
		}
	}
}

// One batch in flight: the static BLAS whose size nobody asked for yet, this build's among them.
void idD3D12RayTracing::AskSizes() {
	if ( !pending.empty() ) {
		return;
	}
	for ( auto & [key, entry] : cache ) {
		if ( static_cast<int>( asking.size() ) >= MAX_SIZES ) {
			break;
		}
		if ( !entry.asked && !entry.compacted && entry.compactedBytes == 0 ) {
			entry.asked = true;
			pending.push_back( { key, entry.builtAt, static_cast<int>( asking.size() ) } );
			asking.push_back( &entry );
		}
	}
}

uint64 idD3D12RayTracing::TakeScratch( uint64 bytes ) {
	const uint64 offset = Align( scratchBytes );
	scratchBytes = offset + Align( Max( bytes, 1ull ) );
	return offset;
}

// The frame's buffers at their sizes, and their views when one was made again.
bool idD3D12RayTracing::PlaceBuffers( uint64 tlasBytes ) {
	ID3D12Resource * const oldTlas = tlas.Get();
	ID3D12Resource * const oldTable = table.Get();
	const uint64 tableBytes = Max<uint64>( instances.size(), 1 ) * sizeof( d3d12RtInstance_t );
	if ( !Reserve( scratch, scratchState, scratchCapacity, scratchBytes, D3D12_RESOURCE_STATE_COMMON, L"doom3 rt scratch" )
		|| !Reserve( tlas, tlasState, tlasCapacity, tlasBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"doom3 rt tlas" )
		|| !Reserve( table, tableState, tableCapacity, tableBytes, D3D12_RESOURCE_STATE_COMMON, L"doom3 rt instance table" ) ) {
		return false;
	}
	if ( tlas.Get() != oldTlas ) {
		if ( tlasSrv.IsValid() ) {
			graveyard.Bury( srvPool, tlasSrv );
		}
		tlasSrv = srvPool.Allocate();
		srvPool.CreateAccelerationStructureSrv( tlasSrv, tlas->GetGPUVirtualAddress() );
	}
	if ( table.Get() != oldTable ) {
		if ( tableSrv.IsValid() ) {
			graveyard.Bury( srvPool, tableSrv );
		}
		tableSrv = srvPool.Allocate();
		srvPool.CreateSrv( tableSrv, *table.Get(), RawSrv( tableCapacity ) );
	}
	return true;
}

// A build that stops after the cache changed: its new entries hold no structure and the compactions none yet.
void idD3D12RayTracing::Abandon() {
	compactions.clear();
	asking.clear();
	DropCache();
}

bool idD3D12RayTracing::Build( idD3D12RenderGraph & graph, const idD3D12GpuScene & scene, idD3D12DebugGroups * groups, gpuSceneStats_t & stats ) {
	if ( device.IsLost() || !scene.Valid() || !sizes || !sizesReadback ) {
		valid = false;
		stats = {};
		return false;
	}
	if ( valid && scene.SceneId() == builtScene && scene.Sequence() == builtSequence ) {
		stats = lastStats;
		return true;
	}
	// a full update whose build does not finish leaves its work to the next one
	fullPending = fullPending || scene.LastStats().full;
	valid = false;
	stats = {};
	builds += gap ? 2 : 1; // nothing was built in the frames between: no skinned BLAS is refitted across them
	gap = false;
	if ( scene.StaticGeneration() != generation ) {
		DropCache();
		generation = scene.StaticGeneration();
	}
	const d3d12Buffer_t * vertexBuffer = buffers.Find( scene.StaticVertexBuffer() );
	const d3d12Buffer_t * indexBuffer = buffers.Find( scene.StaticIndexBuffer() );
	const d3d12Descriptor_t vertexSrv = BufferSrv( scene.StaticVertexBuffer() );
	const d3d12Descriptor_t indexSrv = BufferSrv( scene.StaticIndexBuffer() );
	if ( vertexBuffer == nullptr || indexBuffer == nullptr || !vertexSrv.IsValid() || !indexSrv.IsValid() ) {
		return false;
	}
	staticVertexSrv = vertexSrv;
	staticIndexSrv = indexSrv;
	// R27: the frame's buffers, for the records that name them
	const d3d12Buffer_t * frameVertices = buffers.Find( scene.FrameVertexBuffer() );
	const d3d12Buffer_t * frameIndexes = buffers.Find( scene.FrameIndexBuffer() );
	frameVertexSrv = ( frameVertices != nullptr ) ? BufferSrv( scene.FrameVertexBuffer() ) : d3d12Descriptor_t{};
	frameIndexSrv = ( frameIndexes != nullptr ) ? BufferSrv( scene.FrameIndexBuffer() ) : d3d12Descriptor_t{};
	const bool frameHeld = frameVertexSrv.IsValid() && frameIndexSrv.IsValid();
	// the STAGED ones are uses of the builds' pass
	inputReads.clear();
	for ( const auto & [handle, access] : { std::pair( scene.StaticVertexBuffer(), d3d12GraphAccess_t::VERTEX ), std::pair( scene.StaticIndexBuffer(), d3d12GraphAccess_t::INDEX ),
			  std::pair( scene.FrameVertexBuffer(), d3d12GraphAccess_t::VERTEX ), std::pair( scene.FrameIndexBuffer(), d3d12GraphAccess_t::INDEX ) } ) {
		if ( d3d12Buffer_t * staged = buffers.Staged( handle ) ) {
			inputReads.push_back( { "rt blas inputs", { staged->resource.Get(), &staged->state }, access } );
		}
	}

	geometryDescs.clear();
	blasBuilds.clear();
	built.clear();
	skinnedBuilds = false;
	compactions.clear();
	asking.clear();
	instanceDescs.clear();
	instances.clear();
	scratchBytes = 0;
	builtArena.Retire();
	compactedArena.Retire();
	ownArena.Retire();
	ReadCompactedSizes();
	Evict(); // before anything of this build points at an entry
	Compact();

	const std::span<const gpuSceneGeometry_t> geometries = scene.Geometries();
	const std::span<const gpuSceneInstance_t> sceneInstances = scene.Instances();
	size_t maxDescs = 0;
	for ( const gpuSceneInstance_t & instance : sceneInstances ) {
		maxDescs += instance.numGeometries;
	}
	geometryDescs.reserve( maxDescs ); // the inputs point into it: it must not move
	std::vector<placed_t> placed( sceneInstances.size() );
	std::vector<uint32> skinnedOffsets( sceneInstances.size(), d3d12RtInstance_t::NOT_SKINNED );
	// A full update builds every structure it lacks, so the frame traces all its casters; a delta up to the budget.
	// The builds go in batches of the budget: one batch's run side by side, the next takes the same scratch.
	const bool all = fullPending;
	// what the full update left waiting, until it is built or gone: the frames lack casters they count on
	std::set<uint64> stillLacking;
	const auto wait = [&]( uint64 key ) {
		stats.waiting++;
		if ( all || lacking.contains( key ) ) {
			stats.lacking++;
			if ( key != 0 ) {
				stillLacking.insert( key );
			}
		}
	};
	uint64 staticScratch = 0; // of the build's new static BLAS
	uint64 batchScratch = 0;  // of the batch being filled
	uint64 batchRegion = 0;	  // the largest batch
	uint32 batch = 0;

	for ( size_t i = 0; i < sceneInstances.size(); i++ ) {
		const gpuSceneInstance_t & instance = sceneInstances[i];
		const size_t first = instance.firstGeometry;
		// mask 0: no ray meets it (the weapon)
		if ( instance.mask == 0 || instance.numGeometries == 0 || first + instance.numGeometries > geometries.size() ) {
			continue;
		}
		const std::span<const gpuSceneGeometry_t> records = geometries.subspan( first, instance.numGeometries );
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
		inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		inputs.NumDescs = instance.numGeometries;

		if ( ( instance.flags & gpuSceneInstance_t::INST_FRAME ) != 0 ) {
			// R27: records of the frame's buffers and maybe the static ones, a BLAS of its own built anew
			if ( !frameHeld ) {
				wait( instance.blasKey );
				continue;
			}
			const size_t firstDesc = geometryDescs.size();
			std::vector<blasGeometry_t> madeFrom;
			for ( const gpuSceneGeometry_t & record : records ) {
				const d3d12Buffer_t * vertices = ( record.flags & gpuSceneGeometry_t::GEO_FRAME_VERTS ) != 0 ? frameVertices : vertexBuffer;
				const d3d12Buffer_t * indexes = ( record.flags & gpuSceneGeometry_t::GEO_FRAME_INDEXES ) != 0 ? frameIndexes : indexBuffer;
				geometryDescs.push_back( Triangles( record, vertices->gpu + record.vertexOffset, indexes->gpu ) );
				madeFrom.push_back( { 0, 0, record.numIndexes, record.numVerts, BlasOpaque( record ) } ); // the sizes are of the counts
				stats.frameVerts += static_cast<int>( record.numVerts );
			}
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
			inputs.pGeometryDescs = &geometryDescs[firstDesc];
			auto found = ownCache.find( instance.firstGeometry );
			if ( found != ownCache.end() && ( !found->second.frame || found->second.geometries != madeFrom ) ) {
				ownArena.Free( found->second.range );
				ownCache.erase( found );
				found = ownCache.end();
			}
			if ( found == ownCache.end() ) {
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
				device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &inputs, &info );
				const std::optional<idD3D12BlasArena::range_t> range = ownArena.Allocate( info.ResultDataMaxSizeInBytes );
				if ( !range ) {
					geometryDescs.resize( firstDesc );
					wait( instance.blasKey );
					continue;
				}
				ownBlas_t entry;
				entry.geometries = std::move( madeFrom );
				entry.range = *range;
				entry.buildScratch = info.ScratchDataSizeInBytes;
				entry.frame = true;
				found = ownCache.emplace( instance.firstGeometry, std::move( entry ) ).first;
			}
			ownBlas_t & entry = found->second;
			entry.lastUsed = builds;
			build_t & build = blasBuilds.emplace_back();
			build.inputs = inputs;
			build.firstDesc = firstDesc;
			build.target = ownArena.Buffer( entry.range.chunk ).Get();
			build.targetOffset = entry.range.offset;
			build.scratchOffset = TakeScratch( entry.buildScratch ); // after the batches' region, once that is known
			build.batch = batch;
			build.own = true;
			placed[i] = { std::addressof( ownArena.Buffer( entry.range.chunk ) ), entry.range.offset };
			stats.frame++;
			continue;
		}
		if ( instance.blasKey == 0 ) {
			// skinned: R26's vertices of the frame, in its geometries' order, and a BLAS of its own
			const std::optional<uint32> base = SkinnedBase( scene.StaticVertexBuffer(), instance, records );
			if ( instance.skinnedVerts == 0 || !base ) {
				wait( instance.blasKey );
				continue;
			}
			const uint64 baseBytes = static_cast<uint64>( *base ) * SKINNED_VERT_BYTES;
			const D3D12_GPU_VIRTUAL_ADDRESS skinnedAddress = skinning->Buffer()->GetGPUVirtualAddress() + baseBytes;
			const size_t firstDesc = geometryDescs.size();
			std::vector<blasGeometry_t> madeFrom;
			for ( const gpuSceneGeometry_t & record : records ) {
				geometryDescs.push_back( Triangles( record, skinnedAddress + record.skinnedOffset, indexBuffer->gpu, SKINNED_VERT_BYTES ) );
				madeFrom.push_back( { record.vertexOffset, record.indexOffset, record.numIndexes, record.numVerts, BlasOpaque( record ) } );
			}
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			inputs.pGeometryDescs = &geometryDescs[firstDesc];
			auto found = ownCache.find( instance.firstGeometry );
			if ( found != ownCache.end() && ( found->second.frame || found->second.geometries != madeFrom ) ) {
				ownArena.Free( found->second.range ); // another model took the records
				ownCache.erase( found );
				found = ownCache.end();
			}
			if ( found == ownCache.end() ) {
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
				device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &inputs, &info );
				const std::optional<idD3D12BlasArena::range_t> range = ownArena.Allocate( info.ResultDataMaxSizeInBytes );
				if ( !range ) {
					geometryDescs.resize( firstDesc );
					wait( instance.blasKey );
					continue;
				}
				ownBlas_t entry;
				entry.geometries = std::move( madeFrom );
				entry.range = *range;
				entry.buildScratch = info.ScratchDataSizeInBytes;
				entry.updateScratch = info.UpdateScratchDataSizeInBytes;
				entry.refitsLeft = -static_cast<int>( instance.firstGeometry % SKINNED_REBUILD ); // models that come together are built again apart
				found = ownCache.emplace( instance.firstGeometry, std::move( entry ) ).first;
			}
			ownBlas_t & entry = found->second;
			// not in the build before: the records may be another entity's now, or the pose far off
			const bool refit = entry.refitsLeft > 0 && entry.lastUsed + 1 == builds;
			entry.refitsLeft = refit ? entry.refitsLeft - 1 : SKINNED_REBUILD - 1 + Min( entry.refitsLeft, 0 );
			entry.lastUsed = builds;
			if ( refit ) {
				inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				stats.refitted++;
			}
			skinnedBuilds = true;
			build_t & build = blasBuilds.emplace_back();
			build.inputs = inputs;
			build.firstDesc = firstDesc;
			build.target = ownArena.Buffer( entry.range.chunk ).Get();
			build.targetOffset = entry.range.offset;
			build.scratchOffset = TakeScratch( refit ? entry.updateScratch : entry.buildScratch ); // after the batches' region, once that is known
			build.batch = batch;
			build.own = true;
			placed[i] = { std::addressof( ownArena.Buffer( entry.range.chunk ) ), entry.range.offset };
			skinnedOffsets[i] = static_cast<uint32>( baseBytes );
			stats.skinned++;
			stats.skinnedVerts += static_cast<int>( instance.skinnedVerts );
			continue;
		}

		auto found = cache.find( instance.blasKey );
		if ( found != cache.end() ) {
			const std::vector<blasGeometry_t> & madeFrom = found->second.geometries;
			bool same = madeFrom.size() == records.size();
			for ( size_t g = 0; same && g < records.size(); g++ ) {
				same = madeFrom[g] == blasGeometry_t{ records[g].vertexOffset, records[g].indexOffset, records[g].numIndexes, records[g].numVerts, BlasOpaque( records[g] ) };
			}
			if ( !same ) {
				wait( instance.blasKey ); // two models with one key: the second waits for the first to go
				continue;
			}
			found->second.lastUsed = builds;
			placed[i] = { std::addressof( found->second.arena->Buffer( found->second.range.chunk ) ), found->second.range.offset };
			continue;
		}
		if ( !all && staticScratch >= scratchBudget ) {
			wait( instance.blasKey );
			continue;
		}
		blas_t entry;
		const size_t firstDesc = geometryDescs.size();
		for ( const gpuSceneGeometry_t & record : records ) {
			geometryDescs.push_back( Triangles( record, vertexBuffer->gpu + record.vertexOffset, indexBuffer->gpu ) );
			entry.geometries.push_back( { record.vertexOffset, record.indexOffset, record.numIndexes, record.numVerts,
				BlasOpaque( record ) } );
		}
		inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
		inputs.pGeometryDescs = &geometryDescs[firstDesc];
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
		device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &inputs, &info );
		const std::optional<idD3D12BlasArena::range_t> range = builtArena.Allocate( info.ResultDataMaxSizeInBytes );
		if ( !range ) {
			geometryDescs.resize( firstDesc );
			wait( instance.blasKey );
			continue;
		}
		entry.arena = &builtArena;
		entry.range = *range;
		entry.bytes = range->bytes;
		entry.lastUsed = builds;
		entry.builtAt = builds;
		blas_t & made = cache.emplace( instance.blasKey, std::move( entry ) ).first->second;
		build_t & build = blasBuilds.emplace_back();
		build.inputs = inputs;
		build.firstDesc = firstDesc;
		build.target = builtArena.Buffer( made.range.chunk ).Get();
		build.targetOffset = made.range.offset;
		const uint64 scratchNeed = Align( Max<uint64>( info.ScratchDataSizeInBytes, 1 ) );
		if ( batchScratch > 0 && batchScratch + scratchNeed > scratchBudget ) {
			batch++;
			batchScratch = 0;
		}
		build.scratchOffset = batchScratch;
		build.batch = batch;
		batchScratch += scratchNeed;
		batchRegion = Max( batchRegion, batchScratch );
		staticScratch += scratchNeed;
		built.push_back( &made );
		placed[i] = { std::addressof( builtArena.Buffer( made.range.chunk ) ), made.range.offset };
		stats.built++;
	}
	AskSizes();

	// the scratch of the skinned and frame builds and of the TLAS lies after the batches' region
	for ( build_t & build : blasBuilds ) {
		if ( build.own ) {
			build.scratchOffset += batchRegion;
		}
	}
	scratchBytes += batchRegion;

	// the TLAS of every placed instance
	for ( size_t i = 0; i < sceneInstances.size(); i++ ) {
		if ( placed[i].buffer != nullptr ) {
			const gpuSceneInstance_t & instance = sceneInstances[i];
			instances.push_back( { instance.firstGeometry, instance.numGeometries, skinnedOffsets[i], static_cast<uint32>( i ) } );
		}
	}
	tlasBuild = {};
	tlasBuild.inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	tlasBuild.inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	tlasBuild.inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	tlasBuild.inputs.NumDescs = static_cast<UINT>( instances.size() );
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo = {};
	device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &tlasBuild.inputs, &tlasInfo );
	tlasBuild.scratchOffset = TakeScratch( tlasInfo.ScratchDataSizeInBytes );
	if ( !PlaceBuffers( Align( tlasInfo.ResultDataMaxSizeInBytes ) ) ) {
		Abandon();
		return false;
	}

	for ( const d3d12RtInstance_t & entry : instances ) {
		const gpuSceneInstance_t & instance = sceneInstances[entry.sceneInstance];
		D3D12_RAYTRACING_INSTANCE_DESC & desc = instanceDescs.emplace_back();
		memset( &desc, 0, sizeof( desc ) );
		memcpy( desc.Transform, instance.transform, sizeof( desc.Transform ) );
		desc.InstanceID = instance.firstGeometry & 0xFFFFFF;
		desc.InstanceMask = instance.mask & 0xFF;
		// Doom 3 draws the side that winds clockwise in GL's window: DXR's back face, unless flipped. The rays cull
		// back faces, and an instance culls as a whole: its geometries are all two-sided or none is (R15)
		desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_FRONT_COUNTERCLOCKWISE;
		const std::span<const gpuSceneGeometry_t> records = geometries.subspan( instance.firstGeometry, instance.numGeometries );
		const auto twoSided = []( const gpuSceneGeometry_t & geometry ) { return ( geometry.flags & gpuSceneGeometry_t::GEO_TWO_SIDED ) != 0; };
		assert( std::ranges::all_of( records, twoSided ) || std::ranges::none_of( records, twoSided ) );
		if ( !records.empty() && twoSided( records.front() ) ) {
			desc.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
		}
		desc.AccelerationStructure = ( *placed[entry.sceneInstance].buffer )->GetGPUVirtualAddress() + placed[entry.sceneInstance].offset;
	}
	if ( !instances.empty() ) {
		uploader.BufferRange( *table.Get(), tableState, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, 0,
			std::span( reinterpret_cast<const byte *>( instances.data() ), instances.size() * sizeof( d3d12RtInstance_t ) ) );
	}

	// the passes record at the frame's end: they stamp the frees and take the readback's fence then
	for ( const compaction_t & compaction : compactions ) {
		builtArena.Free( compaction.source );
	}
	if ( !asking.empty() ) {
		pendingFence = UINT64_MAX;
	}
	AddPasses( graph );
	graph.FlushPoint( groups );

	stats.tlasInstances = static_cast<int>( instances.size() );
	stats.blas = static_cast<int>( cache.size() );
	stats.compacted = static_cast<int>( compactions.size() );
	for ( const auto & [key, entry] : cache ) {
		stats.blasBytes += entry.bytes;
	}
	stats.frameBytes = scratchCapacity + tlasCapacity + tableCapacity;
	for ( const auto & [first, entry] : ownCache ) {
		stats.frameBytes += entry.range.bytes;
	}
	lacking = std::move( stillLacking );
	fullPending = false;
	valid = !device.IsLost();
	stats.traceable = valid;
	lastStats = stats;
	builtScene = scene.SceneId();
	builtSequence = scene.Sequence();
	return valid;
}

void idD3D12RayTracing::AddPasses( idD3D12RenderGraph & graph ) {
	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;
	const idD3D12ParallelPasses serial( graph, false ); // they flush the shared batch and take fences
	const d3d12GraphResource_t scratchUse = graph.Import( "rt scratch", { scratch.Get(), &scratchState, {}, {}, {}, 0, 0 } );
	const d3d12GraphResource_t skinnedUse = skinnedBuilds
		? graph.Import( "skinned vertices", { skinning->Buffer(), &skinning->State(), skinning->Srv(), {}, {}, 0, 0 } )
		: d3d12GraphResource_t{};
	const d3d12GraphResource_t tlasUse = graph.Import( "rt tlas", { tlas.Get(), &tlasState, tlasSrv, {}, {}, 0, 0 } );
	const d3d12GraphResource_t sizesUse = graph.Import( "rt blas sizes", { sizes.Get(), &sizesState, {}, {}, {}, 0, 0 } );
	// one import per buffer of the arenas, named once in a pass
	std::map<std::pair<const idD3D12BlasArena *, uint32>, d3d12GraphResource_t> imports;
	const auto Use = [&graph, &imports]( idD3D12BlasArena & arena, uint32 chunk ) {
		auto [it, inserted] = imports.try_emplace( std::make_pair( &arena, chunk ) );
		if ( inserted ) {
			it->second = graph.Import( "rt blas", { arena.Buffer( chunk ).Get(), &arena.State( chunk ), {}, {}, {}, 0, 0 } );
		}
		return it->second;
	};
	const auto Add = []( std::vector<d3d12GraphUse_t> & uses, d3d12GraphResource_t resource, access what ) {
		if ( std::ranges::none_of( uses, [&]( const d3d12GraphUse_t & use ) { return use.resource == resource && use.access == what; } ) ) {
			uses.push_back( { resource, what } );
		}
	};

	// the passes own the build's inputs: stereo's other eye builds again before they record
	struct recorded_t {
		std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometryDescs; // a moved vector keeps its storage: the inputs point into it
		std::vector<build_t> blasBuilds;
		std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instanceDescs;
		build_t tlas;
	};
	const auto recorded = std::make_shared<const recorded_t>( recorded_t{ std::move( geometryDescs ), std::move( blasBuilds ), std::move( instanceDescs ), tlasBuild } );

	std::vector<d3d12GraphUse_t> tlasUses = { { tlasUse, access::AS_WRITE }, { scratchUse, access::UAV } };
	if ( !recorded->blasBuilds.empty() ) {
		std::vector<d3d12GraphUse_t> uses = { { scratchUse, access::UAV } };
		for ( const blas_t * entry : built ) {
			Add( uses, Use( *entry->arena, entry->range.chunk ), access::AS_WRITE );
			Add( tlasUses, Use( *entry->arena, entry->range.chunk ), access::AS_READ );
		}
		for ( const auto & [first, entry] : ownCache ) {
			if ( entry.lastUsed == builds ) { // built or refitted
				Add( uses, Use( ownArena, entry.range.chunk ), access::AS_WRITE );
				Add( tlasUses, Use( ownArena, entry.range.chunk ), access::AS_READ );
			}
		}
		if ( skinnedBuilds ) {
			uses.push_back( { skinnedUse, access::SRV } );
		}
		for ( const d3d12GraphRead_t & read : inputReads ) {
			Add( uses, graph.Import( read.name, read.import ), read.access );
		}
		graph.AddPass( "rt blas", pass::AS_BUILD, uses, [this, scratchUse, recorded]( idD3D12GraphContext & context ) {
			uint32 batch = 0;
			for ( const build_t & build : recorded->blasBuilds ) {
				// the builds before are done with the scratch the next batch takes
				if ( build.batch != batch ) {
					context.UavBarrier( scratchUse );
					barriers.Flush(); // the graph's batch: a raw build flushes nothing
					batch = build.batch;
				}
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {};
				desc.Inputs = build.inputs;
				desc.DestAccelerationStructureData = build.target->GetGPUVirtualAddress() + build.targetOffset;
				// a refit in place
				desc.SourceAccelerationStructureData = ( build.inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE ) != 0
					? desc.DestAccelerationStructureData
					: 0;
				desc.ScratchAccelerationStructureData = context.Address( scratchUse ) + build.scratchOffset;
				context.List().BuildRaytracingAccelerationStructure( &desc, 0, nullptr );
			}
		} );
	}

	if ( !compactions.empty() ) {
		std::vector<d3d12GraphUse_t> uses;
		std::vector<std::pair<D3D12_GPU_VIRTUAL_ADDRESS, D3D12_GPU_VIRTUAL_ADDRESS>> pairs;
		for ( const compaction_t & compaction : compactions ) {
			const d3d12GraphResource_t target = Use( compactedArena, compaction.entry->range.chunk );
			Add( uses, Use( builtArena, compaction.source.chunk ), access::AS_READ );
			Add( uses, target, access::AS_WRITE );
			Add( tlasUses, target, access::AS_READ );
			pairs.emplace_back( builtArena.Address( compaction.source ), compactedArena.Address( compaction.entry->range ) );
		}
		graph.AddPass( "rt blas compact", pass::AS_BUILD, uses, [pairs]( idD3D12GraphContext & context ) {
			for ( const auto & [source, target] : pairs ) {
				context.List().CopyRaytracingAccelerationStructure( target, source, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT );
			}
		} );
	}

	const std::array<uint64, 3> frees = { builtArena.Frees(), compactedArena.Frees(), ownArena.Frees() };
	graph.AddPass( "rt tlas", pass::AS_BUILD, tlasUses, [this, tlasUse, scratchUse, recorded, frees]( idD3D12GraphContext & context ) {
		// what the build freed was last used by the passes recorded before this one
		builtArena.Stamp( frees[0] );
		compactedArena.Stamp( frees[1] );
		ownArena.Stamp( frees[2] );
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {};
		desc.Inputs = recorded->tlas.inputs;
		if ( !recorded->instanceDescs.empty() ) {
			const d3d12UploadSpan_t descs = context.Parms( std::span( reinterpret_cast<const byte *>( recorded->instanceDescs.data() ),
				recorded->instanceDescs.size() * sizeof( D3D12_RAYTRACING_INSTANCE_DESC ) ) );
			desc.Inputs.InstanceDescs = descs.gpu;
		}
		desc.DestAccelerationStructureData = context.Address( tlasUse );
		desc.ScratchAccelerationStructureData = context.Address( scratchUse ) + recorded->tlas.scratchOffset;
		context.List().BuildRaytracingAccelerationStructure( &desc, 0, nullptr );
	} );

	if ( !asking.empty() ) {
		std::vector<d3d12GraphUse_t> uses = { { sizesUse, access::UAV } };
		std::vector<D3D12_GPU_VIRTUAL_ADDRESS> sources;
		for ( const blas_t * entry : asking ) {
			Add( uses, Use( *entry->arena, entry->range.chunk ), access::AS_READ );
			sources.push_back( entry->arena->Address( entry->range ) );
		}
		graph.AddPass( "rt blas sizes", pass::AS_BUILD, uses, [sizesUse, sources]( idD3D12GraphContext & context ) {
			const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC desc = { context.Address( sizesUse ),
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE };
			context.List().EmitRaytracingAccelerationStructurePostbuildInfo( &desc, static_cast<UINT>( sources.size() ), sources.data() );
		} );
		const uint64 bytes = sources.size() * sizeof( uint64 );
		graph.AddPass( "rt blas readback", pass::COPY, { { sizesUse, access::COPY_SOURCE } }, [this, sizesUse, bytes]( idD3D12GraphContext & context ) {
			context.List().CopyBufferRegion( sizesReadback.Get(), 0, &context.Resource( sizesUse ), 0, bytes );
			pendingFence = submitter.PendingFence(); // a submit later in the pass's Execute signals it
		},
			true );
	}
}
