// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "../renderer/tr_local.h"
#include "../renderer/Aces2.h"
#include "../renderer/BlueNoise.h"
#include "../renderer/D3D12/d3d12_Buffers.h"
#include "../renderer/D3D12/d3d12_Copies.h"
#include "../renderer/D3D12/d3d12_Draw.h"
#include "../renderer/D3D12/d3d12_GpuScene.h"
#include "../renderer/D3D12/d3d12_LightClusters.h"
#include "../renderer/D3D12/d3d12_RayTracing.h"
#include "../renderer/D3D12/d3d12_Skinning.h"
#include "../renderer/D3D12/d3d12_Hdr.h"
#include "../renderer/D3D12/d3d12_Dxc.h"
#include "../renderer/D3D12/d3d12_Fsr.h"
#include "../renderer/D3D12/d3d12_HlslCompiler.h"
#include "../renderer/D3D12/d3d12_Nrd.h"
#include "../renderer/D3D12/d3d12_Pipelines.h"
#include "../renderer/D3D12/d3d12_Programs.h"
#include "../renderer/D3D12/d3d12_RenderGraph.h"
#include "../renderer/D3D12/d3d12_RtHistory.h"
#include "../renderer/D3D12/d3d12_RtPasses.h"
#include "../renderer/D3D12/d3d12_SceneDraws.h"
#include "../renderer/D3D12/d3d12_ScreenFog.h"
#include "../renderer/D3D12/d3d12_StateMap.h"
#include "../renderer/D3D12/d3d12_Textures.h"
#include "../renderer/D3D12/d3d12_Timers.h"
#include "../renderer/DXT/DXTCodec.h"

#if defined( USE_NRD )
#include <NRD.h>
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/*
	d3d12Tests: the parts of the Direct3D 12 backend that run without a window. The ring, the handle
	table and the format and sampler tables are pure arithmetic; the uploader, the buffer and texture
	stores and the sampler heap run on a WARP device with the debug layer. The texture tests that a
	driver could get wrong (Q3's border, RGB565, BC decoding) also run on the GPU, when there is one.
	DXC compiles every stage of the repo's base/shaders, and the reflection of every program is held
	to neo/tests/d3d12_golden/renderProgInfo.txt (id's programs as GL reported them on mars_city1).
	The pipeline state map runs per GLS family and on random keys; the PSO factory, the journal replayed
	into the next run, the pipeline library and the render graph's compute and raster passes on WARP. The screen
	copies run on a 64 x 64 scene target, on WARP and the GPU, and so do the
	GPU timers of r_pix and the draw recorder over every placement of the vertex cache's FRAME buffers.

	Usage: d3d12Tests [filter]     filter: run the tests whose name contains it; "all" runs every test
	D3D12_TESTS_VERBOSE=1 prints every failed check, not only the first 20 of a test.
*/

namespace {

int numChecks = 0;
int numFailures = 0;
int numFailuresInTest = 0;
int maxFailuresPerTest = 20;

bool Check( bool condition, const char * what, const std::source_location where = std::source_location::current() ) {
	numChecks++;
	if ( condition ) {
		return true;
	}
	numFailures++;
	numFailuresInTest++;
	if ( numFailuresInTest <= maxFailuresPerTest ) {
		printf( "  FAIL line %u: %s\n", static_cast<unsigned>( where.line() ), what );
	}
	return false;
}

[[nodiscard]] std::vector<byte> Pattern( size_t bytes, uint32 seed ) {
	std::vector<byte> data( bytes );
	uint32 x = seed;
	for ( byte & b : data ) {
		x = x * 1664525u + 1013904223u;
		b = static_cast<byte>( x >> 24 );
	}
	return data;
}

// ---- the ring ----------------------------------------------------------------------------------------------

// A per-frame handle is of the frame its 15-bit field names, 0 of none: also where the counter wraps, where a surface
// made anew once skipped its upload and drew the frame's first bytes.
void Test_VertexCacheHandleOfFrame() {
	const auto handleOf = []( int frame ) {
		return ( static_cast<vertCacheHandle_t>( frame & VERTCACHE_FRAME_MASK ) << VERTCACHE_FRAME_SHIFT ) | ( 1ull << VERTCACHE_SIZE_SHIFT );
	};
	for ( const int frame : { 0, 1, 32767, 32768, 32769, 65536 } ) {
		Check( !idVertexCache::HandleOfFrame( 0, frame ), va( "0 is of no frame (%d)", frame ) );
		Check( idVertexCache::HandleOfFrame( handleOf( frame ), frame ), va( "a handle of frame %d is of it", frame ) );
		Check( !idVertexCache::HandleOfFrame( handleOf( frame ), frame + 1 ), va( "and not of the next (%d)", frame ) );
	}
}

void Test_RingWrap() {
	idD3D12RingAllocator ring( 1000 );
	Check( ring.TryAllocate( 400, 1 ) == 0u, "the first allocation is at 0" );
	ring.CloseChunk( 1 );
	Check( ring.TryAllocate( 400, 1 ) == 400u, "the second follows it" );
	ring.CloseChunk( 2 );
	Check( !ring.TryAllocate( 300, 1 ), "200 bytes at the end and nothing retired: no room" );
	ring.Retire( 1 );
	Check( ring.TryAllocate( 300, 1 ) == 0u, "wraps to 0 instead of splitting" );
	Check( ring.Used() == 900, va( "used %llu: the skipped 200 bytes count", static_cast<unsigned long long>( ring.Used() ) ) );
	ring.CloseChunk( 3 );
	Check( ring.OldestFence() == 2, "fence order" );
	ring.Retire( 3 );
	Check( ring.Used() == 0 && ring.OldestFence() == 0, "every chunk retired" );
}

void Test_RingRelease() {
	idD3D12RingAllocator ring( 1024 );
	Check( ring.TryAllocate( 100, 1 ) == 0u, "first" );
	ring.CloseChunk( 5 );
	Check( ring.TryAllocate( 100, 1 ) == 100u, "second" );
	ring.CloseChunk( 6 );
	ring.Retire( 4 );
	Check( ring.Used() == 200 && ring.OldestFence() == 5, "an earlier fence frees nothing" );
	ring.Retire( 5 );
	Check( ring.Used() == 100 && ring.OldestFence() == 6, "fence 5 frees its chunk only" );
	Check( ring.TryAllocate( 50, 1 ) == 200u, "an open allocation" );
	ring.Retire( 100 );
	Check( ring.Used() == 50 && ring.OldestFence() == 0, "an open allocation is no chunk yet: it stays" );
	ring.CloseChunk( 7 );
	ring.Retire( 7 );
	Check( ring.Used() == 0, "empty" );
	Check( ring.TryAllocate( 1024, 1 ) == 0u, "an empty ring starts over: its whole length is free" );
}

void Test_RingFull() {
	idD3D12RingAllocator ring( 256 );
	Check( !ring.TryAllocate( 257, 1 ), "more than the ring" );
	Check( ring.TryAllocate( 256, 1 ) == 0u, "the whole ring" );
	Check( !ring.TryAllocate( 1, 1 ), "full" );
	ring.CloseChunk( 9 );
	ring.Retire( 8 );
	Check( !ring.TryAllocate( 1, 1 ), "full until fence 9 is waited for" );
	ring.Retire( 9 );
	Check( ring.TryAllocate( 10, 1 ) == 0u, "free again" );
	Check( ring.TryAllocate( 10, 64 ) == 64u, "aligned" );
	Check( ring.Used() == 74, "the alignment gap counts" );
}

// ---- the handle table ----------------------------------------------------------------------------------------

enum class testHandle_t : uint64 {
	NONE = 0
};
using testTable_t = idD3D12HandleTable<int, testHandle_t>;

[[nodiscard]] constexpr uint64 Bits( testHandle_t handle ) {
	return static_cast<uint64>( handle );
}
[[nodiscard]] constexpr uint64 IndexOf( testHandle_t handle ) {
	return ( Bits( handle ) & 0xFFFFFFFFull ) - 1;
}

void Test_HandleGenerations() {
	testTable_t table;
	const testHandle_t a = table.Add( 10 );
	Check( Bits( a ) == ( ( 1ull << 32 ) | 1 ), "index 0, generation 1" );
	Check( table.Find( a ) != nullptr && *table.Find( a ) == 10, "Find a live handle" );
	Check( table.Remove( a ) == 10, "Remove gives the record back" );
	Check( table.Find( a ) == nullptr, "a removed handle is dead" );
	const testHandle_t b = table.Add( 20 );
	Check( Bits( b ) == ( ( 2ull << 32 ) | 1 ), "the slot is reused with generation 2" );
	Check( table.Find( a ) == nullptr, "the old handle stays dead after the reuse" );
	Check( table.Get( b ) == 20 && table.Num() == 1, "Get and Num" );
}

void Test_HandleFindDead() {
	testTable_t table;
	Check( table.Find( testHandle_t::NONE ) == nullptr, "NONE" );
	const testHandle_t a = table.Add( 1 );
	Check( table.Find( static_cast<testHandle_t>( Bits( a ) + ( 1ull << 32 ) ) ) == nullptr, "a later generation" );
	Check( table.Find( static_cast<testHandle_t>( Bits( a ) + 1 ) ) == nullptr, "an index never used" );
	Check( table.Find( static_cast<testHandle_t>( ( 1ull << 32 ) | 257 ) ) == nullptr, "a chunk never allocated" );
	Check( table.Find( static_cast<testHandle_t>( ( 1ull << 32 ) | 65537 ) ) == nullptr, "an index beyond the table" );
	Check( table.Find( static_cast<testHandle_t>( 1ull << 32 ) ) == nullptr, "index + 1 = 0 is no index" );
	const testTable_t & constTable = table;
	Check( constTable.Find( a ) != nullptr && *constTable.Find( a ) == 1, "const Find" );
}

void Test_HandleLowestFree() {
	testTable_t table;
	std::array<testHandle_t, 5> handles = {};
	for ( int i = 0; i < 5; i++ ) {
		handles[i] = table.Add( int( i ) );
	}
	Check( table.Remove( handles[3] ) == 3 && table.Remove( handles[1] ) == 1, "Remove" );
	const testHandle_t c = table.Add( 100 );
	const testHandle_t d = table.Add( 101 );
	const testHandle_t e = table.Add( 102 );
	Check( IndexOf( c ) == 1 && IndexOf( d ) == 3 && IndexOf( e ) == 5, "the lowest free index first: handles repeat run to run" );
	std::vector<int> order;
	table.ForEach( [&order]( testHandle_t, int & value ) { order.push_back( value ); } );
	Check( order == std::vector<int>{ 0, 100, 2, 101, 4, 102 }, "ForEach in index order" );
}

int destroyedRecords = 0;
struct countedRecord_t {
	~countedRecord_t() { destroyedRecords++; }
};

void Test_HandleClear() {
	idD3D12HandleTable<std::unique_ptr<countedRecord_t>, testHandle_t> table;
	destroyedRecords = 0;
	std::array<testHandle_t, 10> handles = {};
	for ( testHandle_t & handle : handles ) {
		handle = table.Add( std::make_unique<countedRecord_t>() );
	}
	{
		const std::unique_ptr<countedRecord_t> removed = table.Remove( handles[4] );
		Check( destroyedRecords == 0, "Remove moves the record out" );
	}
	Check( destroyedRecords == 1, "the removed record dies with its owner" );
	table.Clear();
	Check( destroyedRecords == 10 && table.Num() == 0, "Clear destroys every live record" );
	bool anyLive = false;
	for ( const testHandle_t handle : handles ) {
		anyLive |= table.Find( handle ) != nullptr;
	}
	Check( !anyLive, "every handle is dead after Clear" );
	const testHandle_t again = table.Add( std::make_unique<countedRecord_t>() );
	Check( IndexOf( again ) == 0 && again != handles[0], "index 0 again, a new generation" );
}

void Test_HandleFull() {
	idD3D12HandleTable<int, testHandle_t, 256> table;
	bool allIssued = true;
	for ( int i = 0; i < 256; i++ ) {
		allIssued &= table.Add( int( i ) ) != testHandle_t::NONE;
	}
	Check( allIssued && table.Num() == 256, "256 records" );
	Check( table.Add( 256 ) == testHandle_t::NONE, "a full table gives NONE" );
}

// MapBuffer: the vertex cache maps its static set from the game thread while the main thread adds buffers.
void Test_HandleFindDuringAdd() {
	const auto table = std::make_unique<testTable_t>();
	const testHandle_t watched = table->Add( 42 );
	std::atomic<bool> stop = false;
	std::atomic<int> finds = 0;
	std::atomic<int> wrong = 0;
	std::thread reader( [&]() {
		const testTable_t & readOnly = *table;
		while ( !stop.load( std::memory_order_acquire ) ) {
			const int * value = readOnly.Find( watched );
			if ( value == nullptr || *value != 42 ) {
				wrong++;
			}
			finds++;
		}
	} );
	while ( finds.load() == 0 ) {
		std::this_thread::yield();
	}
	int notIssued = 0;
	for ( int i = 0; i < 60000; i++ ) {
		notIssued += ( table->Add( int( i ) ) == testHandle_t::NONE ) ? 1 : 0;
	}
	stop.store( true, std::memory_order_release );
	reader.join();
	Check( notIssued == 0 && table->Num() == 60001, "60000 adds into 235 chunks" );
	Check( wrong.load() == 0, va( "%d of %d Finds from the other thread failed", wrong.load(), finds.load() ) );
}

// ---- WARP: the uploader and the buffer store ----------------------------------------------------------------

// The context's submission without a window: one list, the staging ring and the graveyard, retired by
// explicit waits only.
class idTestGpu final : public idD3D12Submitter {
public:
	idTestGpu( idD3D12Library && loadedLibrary, idD3D12Device && createdDevice, uint64 stagingSize, d3d12BufferPlacement_t framePlacement ) : library( std::move( loadedLibrary ) ),
																																			  device( std::move( createdDevice ) ),
																																			  liveObjects( device ),
																																			  queue( device ),
																																			  graveyard( queue ),
																																			  commands( device, queue ),
																																			  parallel( device, queue ),
																																			  computeQueue( device, queue ),
																																			  barriers( *this ),
																																			  srvPool( device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SHADER_VISIBLE_SRVS ),
																																			  rtvPool( device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV ),
																																			  samplers( device, graveyard ),
																																			  staging( device, stagingSize, L"test staging page" ),
																																			  uploader( device, *this, staging, barriers, graveyard ),
																																			  buffers( device, graveyard, uploader, barriers, framePlacement ),
																																			  textures( device, graveyard, srvPool, rtvPool, samplers, uploader, barriers, device.Features().unalignedBlocks ) {
	}
	~idTestGpu() {
		if ( !device.IsLost() ) {
			WaitIdle();
		}
		buffers.DestroyAll();
		textures.DestroyAll();
		graveyard.CollectAll();
	}
	idTestGpu( const idTestGpu & ) = delete;
	idTestGpu & operator=( const idTestGpu & ) = delete;

	ID3D12GraphicsCommandList4 & List() override {
		if ( commands.IsOpen() ) {
			return commands.List();
		}
		ID3D12GraphicsCommandList4 & list = commands.Open();
		if ( opened ) {
			opened( list ); // as the context's List() binds a new list
		}
		return list;
	}
	uint64 SubmitChunk() override {
		if ( !commands.IsOpen() ) {
			return queue.LastSignaled();
		}
		barriers.EndSplits();
		barriers.Flush();
		const uint64 fence = commands.CloseAndExecute( !unsignaled, parallel.Close() );
		parallel.Retire( fence );
		staging.CloseChunk( fence );
		submits++;
		return fence;
	}
	void WaitFor( uint64 fence ) override {
		waits += ( fence > queue.Waited() ) ? 1 : 0;
		queue.Wait( fence );
		staging.Retire( queue.Waited() );
		graveyard.Collect();
	}
	void WaitIdle() override {
		SubmitChunk();
		WaitFor( queue.Signal() );
	}
	uint64 PendingFence() const override { return queue.LastSignaled() + 1; }
	uint64 ListSerial() const override { return commands.IsOpen() ? commands.Serial() : commands.Serial() + 1; }
	uint64 WaitedFence() const override { return queue.Waited(); }
	void SetUnsignaled( bool on ) override { unsignaled = on; }
	std::span<ID3D12GraphicsCommandList4 * const> OpenParallel( int count, const char * pass ) override {
		static_cast<void>( List() );
		return parallel.Open( count, pass, [this]( ID3D12GraphicsCommandList4 & list ) {
			if ( opened ) {
				opened( list );
			}
		} );
	}

	// bytes of resource at offset through a READBACK buffer; state nullptr = an UPLOAD buffer, GENERIC_READ for good.
	[[nodiscard]] std::vector<byte> Read( ID3D12Resource & resource, d3d12ResourceState_t * state, uint64 offset, uint64 bytes );
	// Blocks until the GPU has run everything submitted, behind the queue's back: Waited() does not move.
	void FinishUnwaited();

	idD3D12Library library;
	idD3D12Device device;
	idD3D12LiveObjectReport liveObjects;
	idD3D12Queue queue;
	idD3D12Graveyard graveyard;
	idD3D12CommandStream commands;
	idD3D12ParallelLists parallel;
	idD3D12ComputeQueue computeQueue;
	idD3D12Barriers barriers;
	static constexpr uint32 SHADER_VISIBLE_SRVS = 4096;
	idD3D12DescriptorPool srvPool;
	idD3D12DescriptorPool rtvPool;
	idD3D12SamplerHeap samplers;
	idD3D12UploadPages staging;
	idD3D12Uploader uploader;
	idD3D12BufferStore buffers;
	idD3D12TextureStore textures;
	int submits = 0;
	int waits = 0;
	bool unsignaled = false;
	bool asyncCompute = false; // the ray scenes' graphs put their ASYNC_COMPUTE passes on computeQueue
	std::function<void( ID3D12GraphicsCommandList4 & )> opened;
};

std::vector<byte> idTestGpu::Read( ID3D12Resource & resource, d3d12ResourceState_t * state, uint64 offset, uint64 bytes ) {
	idComPtr<ID3D12Resource> readback = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
		L"test readback" );
	if ( !readback ) {
		return {};
	}
	if ( state != nullptr ) {
		barriers.Transition( resource, *state, D3D12_RESOURCE_STATE_COPY_SOURCE );
		barriers.Flush();
	}
	List().CopyBufferRegion( readback.Get(), 0, &resource, offset, bytes );
	WaitIdle();
	std::vector<byte> data( static_cast<size_t>( bytes ) );
	const D3D12_RANGE everything = { 0, static_cast<SIZE_T>( bytes ) };
	void * mapped = nullptr;
	if ( device.Check( readback->Map( 0, &everything, &mapped ), "Map (test readback)" ) ) {
		memcpy( data.data(), mapped, data.size() );
		const D3D12_RANGE nothingWritten = { 0, 0 };
		readback->Unmap( 0, &nothingWritten );
	}
	return data;
}

void idTestGpu::FinishUnwaited() {
	idComPtr<ID3D12Fence> fence;
	if ( !device.Check( device.Get().CreateFence( 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS( &fence ) ), "CreateFence (test)" ) ) {
		return;
	}
	device.Check( queue.Get().Signal( fence.Get(), 1 ), "Signal (test)" );
	device.Check( fence->SetEventOnCompletion( 1, nullptr ), "SetEventOnCompletion (test)" ); // no event: blocks
}

[[nodiscard]] std::unique_ptr<idTestGpu> CreateWarp( uint64 stagingSize, d3d12BufferPlacement_t framePlacement = d3d12BufferPlacement_t::UPLOAD ) {
	auto library = idD3D12Library::Load();
	if ( !library ) {
		Check( false, va( "idD3D12Library::Load: %s", library.error().c_str() ) );
		return nullptr;
	}
	auto device = idD3D12Device::Create( *library, "warp", 1 );
	if ( !device ) {
		Check( false, va( "idD3D12Device::Create( warp ): %s", device.error().c_str() ) );
		return nullptr;
	}
	if ( device->DebugLevel() == 0 ) {
		printf( "  no debug layer (D3D12\\d3d12SDKLayers.dll): the API usage is not validated\n" );
	}
	return std::make_unique<idTestGpu>( std::move( *library ), std::move( *device ), stagingSize, framePlacement );
}

// The high-performance adapter; nullptr (the test skipped, not failed) on a machine without one.
[[nodiscard]] std::unique_ptr<idTestGpu> CreateHardware( uint64 stagingSize, d3d12BufferPlacement_t framePlacement = d3d12BufferPlacement_t::UPLOAD ) {
	auto library = idD3D12Library::Load();
	if ( !library ) {
		Check( false, va( "idD3D12Library::Load: %s", library.error().c_str() ) );
		return nullptr;
	}
	auto device = idD3D12Device::Create( *library, "", 1 );
	if ( !device || device->Features().warp ) {
		printf( "  skipped: no hardware adapter\n" );
		return nullptr;
	}
	printf( "  adapter %s\n", device->Features().adapterName.c_str() );
	return std::make_unique<idTestGpu>( std::move( *library ), std::move( *device ), stagingSize, framePlacement );
}

void CheckNoLayerErrors( const idTestGpu & gpu ) {
	const int errors = gpu.device.DrainMessages();
	Check( errors == 0, va( "%d debug layer errors", errors ) );
}

// 50 MB through a 40 MB page between frames: Room waits for the oldest piece and Pace submits every 16 MB.
void Test_WarpStaticBuffer() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 40 << 20 );
	if ( !gpu ) {
		return;
	}
	constexpr uint64 SIZE = 50 << 20;
	std::vector<byte> data = Pattern( SIZE, 1 );
	const bufferHandle_t handle = gpu->buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, static_cast<int>( SIZE ), data.data() );
	if ( !Check( handle != bufferHandle_t::NONE, "Create" ) ) {
		return;
	}
	const d3d12Buffer_t & buffer = gpu->buffers.Get( handle );
	Check( buffer.placement == d3d12BufferPlacement_t::STAGED && buffer.bytes == SIZE, "STATIC is staged" );
	Check( gpu->uploader.BytesThisFrame() == SIZE, "the data went through the staging ring" );
	Check( gpu->submits >= 3, va( "%d submits: one every 16 MB", gpu->submits ) );
	Check( gpu->waits >= 1 && gpu->staging.Pages() == 1, va( "%d waits: the page waited for its oldest piece", gpu->waits ) );
	Check( gpu->buffers.Bytes( bufferUsage_t::STATIC ) == SIZE && gpu->buffers.MirrorBytes() == SIZE, "the byte counts" );

	gpu->WaitIdle();
	d3d12ResourceState_t state;
	state.decays = true;
	Check( gpu->Read( *buffer.resource.Get(), &state, 0, SIZE ) == data, "the GPU copy equals the data" );

	byte * mapped = static_cast<byte *>( gpu->buffers.Map( handle ) );
	Check( mapped == buffer.cpu, "Map gives the mirror" );
	for ( int i = 0; i < 4096; i++ ) {
		mapped[1000 + i] = data[1000 + i] = static_cast<byte>( i * 7 );
	}
	gpu->uploader.ResetFrameCounters();
	gpu->buffers.Unmap( handle, 1000, 4096 );
	Check( gpu->uploader.BytesThisFrame() == 4096, "Unmap copies the dirty range only" );
	gpu->WaitIdle();
	const std::vector<byte> head = gpu->Read( *buffer.resource.Get(), &state, 0, 8192 );
	Check( head.size() == 8192 && std::equal( head.begin(), head.end(), data.begin() ), "the dirty range reached the GPU" );

	gpu->buffers.Destroy( handle );
	Check( gpu->buffers.Num() == 0 && gpu->buffers.Bytes( bufferUsage_t::STATIC ) == 0 && gpu->buffers.MirrorBytes() == 0, "Destroy" );
	CheckNoLayerErrors( *gpu );
}

// A STATIC buffer with a capacity is written past its end, then grows: the mapped memory stays, the handle changes.
void Test_WarpStaticBufferGrows() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 8 << 20 );
	if ( !gpu ) {
		return;
	}
	constexpr int SIZE = 1 << 20;
	constexpr int CAPACITY = 64 << 20;
	constexpr int USED = 3 << 20;
	const bufferHandle_t handle = gpu->buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC, SIZE, nullptr, CAPACITY );
	if ( !Check( handle != bufferHandle_t::NONE, "Create" ) ) {
		return;
	}
	Check( gpu->buffers.Get( handle ).capacity == CAPACITY && gpu->buffers.Get( handle ).bytes == SIZE, "the resource has the size, the mirror the capacity" );
	Check( gpu->buffers.MirrorBytes() == SIZE, "the mirror counts what the buffer holds" );
	byte * mapped = static_cast<byte *>( gpu->buffers.Map( handle ) );
	Check( mapped[CAPACITY - 1] == 0, "the whole capacity is readable and zero" );
	const std::vector<byte> data = Pattern( USED, 3 );
	memcpy( mapped, data.data(), data.size() );
	gpu->buffers.Unmap( handle, 0, SIZE );

	Check( gpu->buffers.Resize( handle, SIZE ) == bufferHandle_t::NONE, "no smaller or equal size" );
	Check( gpu->buffers.Resize( handle, CAPACITY + 1 ) == bufferHandle_t::NONE, "not past the capacity" );
	Check( gpu->buffers.Find( handle ) != nullptr, "a refused Resize leaves the buffer" );
	const bufferHandle_t grown = gpu->buffers.Resize( handle, 4 << 20 );
	if ( !Check( grown != bufferHandle_t::NONE && grown != handle, "Resize gives a new handle" ) ) {
		return;
	}
	Check( gpu->buffers.Find( handle ) == nullptr && gpu->buffers.Num() == 1, "the old handle is dead" );
	Check( gpu->buffers.Map( grown ) == mapped, "Map gives the same memory" );
	Check( gpu->buffers.Bytes( bufferUsage_t::STATIC ) == ( 4 << 20 ) && gpu->buffers.MirrorBytes() == ( 4 << 20 ), "the byte counts" );
	gpu->buffers.Unmap( grown, 0, USED );
	gpu->WaitIdle();
	const d3d12Buffer_t & buffer = gpu->buffers.Get( grown );
	d3d12ResourceState_t state;
	state.decays = true;
	Check( gpu->Read( *buffer.resource.Get(), &state, 0, USED ) == data, "what was written past the old end reached the GPU" );

	const bufferHandle_t plain = gpu->buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC, SIZE, nullptr );
	Check( gpu->buffers.Resize( plain, 2 * SIZE ) == bufferHandle_t::NONE, "a buffer without a capacity does not grow" );
	gpu->buffers.Destroy( plain );
	gpu->buffers.Destroy( grown );
	Check( gpu->buffers.Num() == 0 && gpu->buffers.Bytes( bufferUsage_t::STATIC ) == 0 && gpu->buffers.MirrorBytes() == 0, "Destroy" );
	CheckNoLayerErrors( *gpu );
}

// A FRAME buffer in each place r_d3d12FrameBuffers has: what the CPU writes between Map and Unmap reaches the GPU;
// only a STAGED one goes through the staging ring.
void FrameBuffers( idTestGpu & gpu, d3d12BufferPlacement_t placement ) {
	gpu.buffers.CreateDefaults();
	Check( gpu.buffers.ZeroParms() != 0, "the zero parms" );
	const D3D12_VERTEX_BUFFER_VIEW attribs = gpu.buffers.DefaultAttribs();
	Check( attribs.BufferLocation != 0 && attribs.SizeInBytes == 16 && attribs.StrideInBytes == 0, "the default attribute: stride 0" );

	std::vector<byte> data = Pattern( 1024, 2 );
	const bufferHandle_t handle = gpu.buffers.Create( bufferType_t::JOINT, bufferUsage_t::FRAME, 1024, data.data() );
	if ( !Check( handle != bufferHandle_t::NONE, "Create" ) ) {
		return;
	}
	const d3d12Buffer_t & buffer = gpu.buffers.Get( handle );
	constexpr uint64 BYTES = 1024;
	const bool staged = ( placement == d3d12BufferPlacement_t::STAGED );
	Check( buffer.placement == placement && buffer.bytes == BYTES, va( "FRAME in %s", D3D12_PlacementName( placement ) ) );
	Check( gpu.buffers.Bytes( bufferUsage_t::FRAME ) == BYTES && gpu.buffers.MirrorBytes() == ( staged ? 1024u : 0u ), "the byte counts" );
	Check( staged ? gpu.uploader.BytesThisFrame() == 1024 : ( gpu.uploader.BytesThisFrame() == 0 && gpu.submits == 0 ),
		"the data is copied only when staged" );

	byte * mapped = static_cast<byte *>( gpu.buffers.Map( handle ) );
	Check( mapped == buffer.cpu, "Map gives the mapped heap or the mirror" );
	for ( int i = 0; i < 64; i++ ) {
		mapped[i] = data[i] = static_cast<byte>( 0xA0 + i );
	}
	gpu.uploader.ResetFrameCounters();
	gpu.buffers.Unmap( handle, 0, 64 );
	Check( staged ? ( gpu.buffers.InPlaceBytesThisFrame() == 0 && gpu.uploader.BytesThisFrame() == 64 )
				  : ( gpu.buffers.InPlaceBytesThisFrame() == 64 && gpu.uploader.BytesThisFrame() == 0 ),
		"Unmap copies the dirty range of a staged buffer only" );
	gpu.WaitIdle(); // a staged buffer decays to COMMON
	d3d12ResourceState_t decayed;
	decayed.decays = true;
	const std::vector<byte> read = gpu.Read( *buffer.resource.Get(), staged ? &decayed : nullptr, 0, BYTES );
	Check( read.size() == BYTES && std::equal( data.begin(), data.end(), read.begin() ), "the GPU reads what the CPU wrote" );
	gpu.buffers.Destroy( handle );
	Check( gpu.buffers.Bytes( bufferUsage_t::FRAME ) == 0 && gpu.buffers.MirrorBytes() == 0, "Destroy" );
	CheckNoLayerErrors( gpu );
}

void Test_WarpFrameBuffers() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 ) ) {
		FrameBuffers( *gpu, d3d12BufferPlacement_t::UPLOAD );
	}
}

void Test_WarpFrameBuffersStaged() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20, d3d12BufferPlacement_t::STAGED ) ) {
		FrameBuffers( *gpu, d3d12BufferPlacement_t::STAGED );
	}
}

// OPTIONS16: Resizable BAR; the context falls back to UPLOAD without it.
void Test_GpuFrameBuffersGpuUpload() {
	const std::unique_ptr<idTestGpu> gpu = CreateHardware( 16 << 20, d3d12BufferPlacement_t::GPU_UPLOAD );
	if ( !gpu ) {
		return;
	}
	if ( !gpu->device.Features().gpuUploadHeap ) {
		printf( "  skipped: the adapter has no GPU upload heap\n" );
		return;
	}
	FrameBuffers( *gpu, d3d12BufferPlacement_t::GPU_UPLOAD );
}

// The biggest texture levels do not fit a ring piece: a temporary buffer that dies with the list.
void Test_WarpLargeStage() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	constexpr uint64 SIZE = 20 << 20;
	const std::optional<d3d12UploadSpan_t> span = gpu->uploader.Stage( SIZE, 512 );
	if ( !Check( span.has_value(), "Stage( 20 MB )" ) ) {
		return;
	}
	Check( gpu->graveyard.Pending() == 1 && gpu->staging.Used() == 0, "a temporary buffer, buried at once, not a page" );
	const std::vector<byte> data = Pattern( SIZE, 3 );
	memcpy( span->cpu, data.data(), data.size() );

	idComPtr<ID3D12Resource> target = D3D12_CreateBuffer( gpu->device, D3D12_HEAP_TYPE_DEFAULT, SIZE, D3D12_RESOURCE_STATE_COMMON,
		L"test large stage target" );
	d3d12ResourceState_t state;
	state.decays = true;
	gpu->barriers.Transition( *target.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST );
	gpu->barriers.Flush();
	gpu->List().CopyBufferRegion( target.Get(), 0, span->buffer, span->offset, SIZE );
	gpu->WaitIdle();
	Check( gpu->graveyard.Pending() == 0, "collected after the wait for its list" );
	Check( gpu->Read( *target.Get(), &state, 0, SIZE ) == data, "the copy equals the data" );
	CheckNoLayerErrors( *gpu );
}

// R3: a destroyed buffer dies after an explicit wait for its list, never because the GPU happens to be done.
void Test_WarpGravesWaitForWaited() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	const std::vector<byte> data = Pattern( 4096, 4 );
	const bufferHandle_t handle = gpu->buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC, 4096, data.data() );
	gpu->buffers.Destroy( handle );
	Check( gpu->graveyard.Pending() == 1, "buried with the list that copies into it" );
	const uint64 fence = gpu->SubmitChunk();
	gpu->FinishUnwaited();
	gpu->graveyard.Collect();
	Check( gpu->graveyard.Pending() == 1 && gpu->queue.Waited() < fence, "the GPU is done, nobody waited: it stays" );
	gpu->WaitFor( fence );
	Check( gpu->graveyard.Pending() == 0, "the wait frees it" );
	CheckNoLayerErrors( *gpu );
}

void Test_WarpPagesRetireByWaited() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	Check( gpu->staging.TryAllocate( 16 << 20, 16 ).has_value(), "the whole page" );
	static_cast<void>( gpu->List() );
	const uint64 fence = gpu->SubmitChunk();
	gpu->FinishUnwaited();
	Check( !gpu->staging.TryAllocate( 16, 16 ) && gpu->staging.OldestFence() == fence, "the GPU is done, nobody waited: still full" );
	gpu->WaitFor( fence );
	Check( gpu->staging.TryAllocate( 16, 16 ).has_value(), "the wait frees it" );
	CheckNoLayerErrors( *gpu );
}

// ---- the format table and the sampler map --------------------------------------------------------------------

enum testMap_t : UINT {
	R = 0,
	G = 1,
	B = 2,
	A = 3,
	ZERO = 4,
	ONE = 5
};

[[nodiscard]] constexpr UINT Mapping( testMap_t r, testMap_t g, testMap_t b, testMap_t a ) {
	return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING( r, g, b, a );
}

struct formatRow_t {
	const char * name;
	textureFormat_t format;
	textureColor_t color;
	textureRole_t role;
	int width, height;
	bool unalignedBlocks;
	DXGI_FORMAT resource;
	DXGI_FORMAT rtv;
	UINT mapping;
	uint8 blockBytes, sourceBytes;
	bool compressed, sourceBlocks;
	d3d12Convert_t convert;
};

void Test_FormatTable() {
	using enum d3d12Convert_t;
	constexpr textureRole_t SAMPLED = textureRole_t::SAMPLED;
	const UINT IDENTITY = Mapping( R, G, B, A );
	const formatRow_t rows[] = {
		{ "RGBA8", FMT_RGBA8, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 4, 4, false, false, NONE },
		{ "COLOR_COPY", FMT_DXT5, CFM_DEFAULT, textureRole_t::COLOR_COPY, 64, 64, true, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 4, 4,
			false, false, NONE },
		{ "DEPTH_COPY wins over RGBA8", FMT_RGBA8, CFM_DEFAULT, textureRole_t::DEPTH_COPY, 64, 64, true, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT,
			Mapping( R, R, R, ONE ), 4, 4, false, false, NONE },
		{ "XRGB8", FMT_XRGB8, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( R, G, B, ONE ), 4, 4,
			false, false, NONE },
		{ "ALPHA", FMT_ALPHA, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( ONE, ONE, ONE, R ), 1, 1,
			false, false, NONE },
		{ "L8A8", FMT_L8A8, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( R, R, R, G ), 2, 2,
			false, false, NONE },
		{ "LUM8", FMT_LUM8, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( R, R, R, ONE ), 1, 1,
			false, false, NONE },
		{ "INT8 (Q3: R8, the mapping applies to the border)", FMT_INT8, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_UNKNOWN,
			Mapping( R, R, R, R ), 1, 1, false, false, NONE },
		{ "DXT1", FMT_DXT1, CFM_DEFAULT, SAMPLED, 64, 64, false, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 8, 8, true, true, NONE },
		{ "DXT1 green alpha", FMT_DXT1, CFM_GREEN_ALPHA, SAMPLED, 64, 64, false, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( ONE, ONE, ONE, G ),
			8, 8, true, true, NONE },
		{ "DXT5", FMT_DXT5, CFM_NORMAL_DXT5, SAMPLED, 64, 64, false, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 16, 16, true, true, NONE },
		{ "DXT1 6x6 with OPTIONS8", FMT_DXT1, CFM_DEFAULT, SAMPLED, 6, 6, true, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 8, 8,
			true, true, NONE },
		{ "DXT1 6x8 without OPTIONS8", FMT_DXT1, CFM_DEFAULT, SAMPLED, 6, 8, false, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 4, 8,
			false, true, DECODE_DXT1 },
		{ "DXT5 8x2 without OPTIONS8", FMT_DXT5, CFM_DEFAULT, SAMPLED, 8, 2, false, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, IDENTITY, 4, 16,
			false, true, DECODE_DXT5 },
		{ "DXT1 decoded, green alpha", FMT_DXT1, CFM_GREEN_ALPHA, SAMPLED, 2, 2, false, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN,
			Mapping( ONE, ONE, ONE, G ), 4, 8, false, true, DECODE_DXT1 },
		{ "RGB565", FMT_RGB565, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( R, G, B, ONE ), 2, 2,
			false, false, SWAP_565 },
		{ "DEPTH", FMT_DEPTH, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, Mapping( R, R, R, ONE ), 4, 4,
			false, false, NONE },
		{ "X16", FMT_X16, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( R, R, R, R ), 2, 2, false, false, NONE },
		{ "Y16_X16", FMT_Y16_X16, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_UNKNOWN, Mapping( R, R, R, G ), 4, 4,
			false, false, NONE },
		{ "NONE", FMT_NONE, CFM_DEFAULT, SAMPLED, 64, 64, true, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0, 0,
			false, false, NONE },
	};
	for ( const formatRow_t & row : rows ) {
		const d3d12FormatInfo_t info = D3D12_FormatFor( row.format, row.color, row.role, row.width, row.height, row.unalignedBlocks );
		Check( info.resource == row.resource && info.srv == row.resource, va( "%s: resource and view format %d", row.name, info.resource ) );
		Check( info.rtv == row.rtv, va( "%s: render target view", row.name ) );
		Check( info.mapping == row.mapping, va( "%s: mapping 0x%x, expected 0x%x", row.name, info.mapping, row.mapping ) );
		Check( info.blockBytes == row.blockBytes && info.sourceBytes == row.sourceBytes, va( "%s: bytes %d / %d", row.name, info.blockBytes, info.sourceBytes ) );
		Check( info.compressed == row.compressed && info.sourceBlocks == row.sourceBlocks, va( "%s: blocks", row.name ) );
		Check( info.convert == row.convert, va( "%s: conversion %d", row.name, static_cast<int>( info.convert ) ) );
	}
}

void Test_SamplerPacking() {
	constexpr samplerDesc_t DEFAULT_SAMPLER = { samplerFilter_t::NEAREST, samplerAddress_t::REPEAT, 1.0f, 0.0f };
	Check( D3D12_PackSampler( DEFAULT_SAMPLER ) == 0, "point, repeat, no anisotropy, no bias packs to 0" );
	Check( D3D12_UnpackSampler( 0 ) == DEFAULT_SAMPLER, "0 unpacks to it" );
	const samplerDesc_t samplers[] = {
		{ samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::BORDER_TRANSPARENT, 16.0f, -0.5f },
		{ samplerFilter_t::LINEAR_MIP_NEAREST, samplerAddress_t::CLAMP, 8.0f, 0.25f },
		{ samplerFilter_t::LINEAR, samplerAddress_t::BORDER_BLACK, 1.0f, 3.0f },
	};
	for ( const samplerDesc_t & sampler : samplers ) {
		Check( D3D12_UnpackSampler( D3D12_PackSampler( sampler ) ) == sampler, va( "filter %d address %d: the round trip", static_cast<int>( sampler.filter ), static_cast<int>( sampler.address ) ) );
	}
	Check( D3D12_PackSampler( samplers[0] ) != D3D12_PackSampler( { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::BORDER_TRANSPARENT, 16.0f, 0.5f } ),
		"the bias is part of the key" );
	Check( D3D12_UnpackSampler( D3D12_PackSampler( { samplerFilter_t::LINEAR, samplerAddress_t::REPEAT, 99.0f, 0.0f } ) ).maxAnisotropy == 16.0f,
		"anisotropy is clamped to 16" );
}

void Test_SamplerMap() {
	struct row_t {
		samplerFilter_t filter;
		float anisotropy;
		bool anisoPointMip;
		D3D12_FILTER expected;
		float maxLod;
	};
	const row_t rows[] = {
		{ samplerFilter_t::NEAREST, 1.0f, false, D3D12_FILTER_MIN_MAG_MIP_POINT, 0.0f },
		{ samplerFilter_t::LINEAR, 1.0f, false, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 0.0f },
		{ samplerFilter_t::LINEAR_MIP_NEAREST, 1.0f, true, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D12_FLOAT32_MAX },
		{ samplerFilter_t::LINEAR_MIP_NEAREST, 8.0f, true, D3D12_FILTER_MIN_MAG_ANISOTROPIC_MIP_POINT, D3D12_FLOAT32_MAX },
		{ samplerFilter_t::LINEAR_MIP_NEAREST, 8.0f, false, D3D12_FILTER_ANISOTROPIC, D3D12_FLOAT32_MAX },
		{ samplerFilter_t::LINEAR_MIP_LINEAR, 1.0f, true, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_FLOAT32_MAX },
		{ samplerFilter_t::LINEAR_MIP_LINEAR, 4.0f, true, D3D12_FILTER_ANISOTROPIC, D3D12_FLOAT32_MAX },
		{ samplerFilter_t::LINEAR_MIP_LINEAR, 4.0f, false, D3D12_FILTER_ANISOTROPIC, D3D12_FLOAT32_MAX },
	};
	for ( const row_t & row : rows ) {
		const D3D12_SAMPLER_DESC desc = D3D12_SamplerFor( D3D12_PackSampler( { row.filter, samplerAddress_t::REPEAT, row.anisotropy, 0.0f } ),
			row.anisoPointMip );
		Check( desc.Filter == row.expected, va( "filter %d, anisotropy %g, OPTIONS19 %d: D3D12 filter 0x%x", static_cast<int>( row.filter ), row.anisotropy, row.anisoPointMip, desc.Filter ) );
		Check( desc.MaxLOD == row.maxLod && desc.MinLOD == 0.0f, va( "filter %d: MaxLOD %g", static_cast<int>( row.filter ), desc.MaxLOD ) );
		Check( desc.MaxAnisotropy == static_cast<UINT>( row.anisotropy ), "MaxAnisotropy" );
	}
	struct address_t {
		samplerAddress_t address;
		D3D12_TEXTURE_ADDRESS_MODE mode;
		float alpha;
	};
	const address_t addresses[] = {
		{ samplerAddress_t::REPEAT, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 0.0f },
		{ samplerAddress_t::CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f },
		{ samplerAddress_t::BORDER_BLACK, D3D12_TEXTURE_ADDRESS_MODE_BORDER, 1.0f },
		{ samplerAddress_t::BORDER_TRANSPARENT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, 0.0f },
	};
	for ( const address_t & row : addresses ) {
		const D3D12_SAMPLER_DESC desc = D3D12_SamplerFor( D3D12_PackSampler( { samplerFilter_t::LINEAR, row.address, 1.0f, 0.0f } ), false );
		Check( desc.AddressU == row.mode && desc.AddressV == row.mode && desc.AddressW == row.mode, va( "address %d", static_cast<int>( row.address ) ) );
		Check( desc.BorderColor[0] == 0.0f && desc.BorderColor[1] == 0.0f && desc.BorderColor[2] == 0.0f && desc.BorderColor[3] == row.alpha,
			va( "address %d: border colour", static_cast<int>( row.address ) ) );
	}
	const D3D12_SAMPLER_DESC biased = D3D12_SamplerFor( D3D12_PackSampler( { samplerFilter_t::LINEAR, samplerAddress_t::REPEAT, 1.0f, 40.0f } ), false );
	Check( biased.MipLODBias == D3D12_MIP_LOD_BIAS_MAX, "the bias is clamped to D3D12's range" );
	Check( D3D12_SamplerFor( D3D12_PackSampler( { samplerFilter_t::LINEAR, samplerAddress_t::REPEAT, 1.0f, -0.5f } ), false ).MipLODBias == -0.5f,
		"the bias" );
}

// A slot per packed sampler that something holds, the fallback's first; the views of an SRV pool reach its
// shader-visible heap at their slots.
void Test_WarpDescriptorSlots() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	{
		idD3D12SamplerHeap heap( gpu->device, gpu->graveyard );
		const uint64 linear = D3D12_PackSampler( { samplerFilter_t::LINEAR, samplerAddress_t::REPEAT, 1.0f, 0.0f } );
		const uint64 point = D3D12_PackSampler( { samplerFilter_t::NEAREST, samplerAddress_t::CLAMP, 1.0f, 0.0f } );
		heap.ResetFrameCounters();
		const uint32 first = heap.Acquire( linear );
		const uint32 second = heap.Acquire( point );
		Check( heap.FallbackSlot() == 0 && first == 1 && second == 2 && heap.Acquire( linear ) == 1 && heap.Used() == 3 && heap.BuiltThisFrame() == 2,
			"the fallback and two samplers, three slots, each made once" );
		heap.ResetFrameCounters();
		Check( heap.Acquire( point ) == 2 && heap.BuiltThisFrame() == 0, "a held sampler is not made again" );
		Check( heap.Heap() != nullptr && heap.Heap()->GetDesc().NumDescriptors == idD3D12SamplerHeap::SIZE
				&& ( heap.Heap()->GetDesc().Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ) != 0,
			"one shader-visible heap of 2048" );
	}

	idD3D12DescriptorPool pool( gpu->device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8 );
	const d3d12Descriptor_t slot = pool.Allocate();
	Check( slot.index == 0 && pool.Used() == 1 && pool.ShaderVisibleHeap() != nullptr && pool.ShaderVisibleHeap()->GetDesc().NumDescriptors == 8,
		"the pool's shader-visible heap" );
	idD3D12DescriptorPool tables( gpu->device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16 );
	const d3d12Descriptor_t a = tables.AllocateRange( 2 );
	const d3d12Descriptor_t b = tables.AllocateRange( 3 );
	const d3d12Descriptor_t c = tables.AllocateRange( 2 );
	tables.FreeRange( a, 2 );
	tables.FreeRange( c, 2 );
	tables.FreeRange( b, 3 );
	Check( a.index == 0 && b.index == 2 && c.index == 5 && tables.AllocateRange( 7 ).index == 0,
		"a freed range merges with the free ones on both sides" );
	CheckNoLayerErrors( *gpu );
}

// ---- textures, sampled as a shader sees them -----------------------------------------------------------------

constexpr std::string_view SAMPLE_HLSL = R"(
cbuffer points : register( b0 ) {
	float4 coords[16];		// xy: uv, or xyz: a direction; w: the mip level
};
Texture2D<float4> image : register( t0 );
TextureCube<float4> cube : register( t1 );
SamplerState imageSampler : register( s0 );
float4 vsMain( uint vertexId : SV_VertexID ) : SV_Position {
	float2 corner = float2( ( vertexId << 1 ) & 2, vertexId & 2 );
	return float4( corner.x * 2.0 - 1.0, 1.0 - corner.y * 2.0, 0.0, 1.0 );
}
float4 psImage( float4 position : SV_Position ) : SV_Target {
	float4 c = coords[uint( position.x )];
	return image.SampleLevel( imageSampler, c.xy, c.w );
}
float4 psCube( float4 position : SV_Position ) : SV_Target {
	float4 c = coords[uint( position.x )];
	return cube.SampleLevel( imageSampler, c.xyz, c.w );
}
)";

// Draws one pixel per point into a float target and reads them back.
class idTestSampler {
public:
	static constexpr int POINTS = 16;
	explicit idTestSampler( idTestGpu & gpu );
	[[nodiscard]] bool Ready() const { return pipelines[0] && pipelines[1] && mapped != nullptr; }
	// The view must be readable by a pixel shader once the batch is flushed (MakeReadable's ALL_SHADER_RESOURCE).
	[[nodiscard]] std::vector<idVec4> Sample( d3d12Descriptor_t view, textureKind_t kind, const D3D12_SAMPLER_DESC & sampler,
		std::span<const idVec4> points );

private:
	[[nodiscard]] d3d12Bytecode_t Compile( const char * entry, const char * profile );

	idTestGpu & gpu;
	idComPtr<ID3D12RootSignature> root;
	std::array<idComPtr<ID3D12PipelineState>, 2> pipelines; // by textureKind_t
	idComPtr<ID3D12DescriptorHeap> viewHeap, samplerHeap, rtvHeap;
	idComPtr<ID3D12Resource> target, constants, readback;
	d3d12ResourceState_t targetState;
	idVec4 * mapped = nullptr;
};

d3d12Bytecode_t idTestSampler::Compile( const char * entry, const char * profile ) {
	auto output = D3D12_DxcCompile( gpu.library, SAMPLE_HLSL, "d3d12 test sampler", entry, profile );
	Check( output.has_value(), va( "compile %s: %s", entry, output ? "" : output.error().c_str() ) );
	return output ? std::move( output->code ) : d3d12Bytecode_t();
}

idTestSampler::idTestSampler( idTestGpu & owner ) : gpu( owner ) {
	ID3D12Device5 & device = gpu.device.Get();
	D3D12_DESCRIPTOR_RANGE1 views = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0 };
	D3D12_DESCRIPTOR_RANGE1 samplers = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0 };
	std::array<D3D12_ROOT_PARAMETER1, 3> parameters = {};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[1].DescriptorTable = { 1, &views };
	parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[2].DescriptorTable = { 1, &samplers };
	parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1.NumParameters = static_cast<UINT>( parameters.size() );
	desc.Desc_1_1.pParameters = parameters.data();
	idComPtr<ID3DBlob> blob;
	idComPtr<ID3DBlob> error;
	if ( !Check( SUCCEEDED( gpu.library.serializeRootSignature( &desc, &blob, &error ) ), "serialize the test root signature" )
		|| !gpu.device.Check( device.CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( &root ) ),
			"CreateRootSignature (test)" ) ) {
		return;
	}

	const d3d12Bytecode_t vertex = Compile( "vsMain", "vs_6_6" );
	for ( const textureKind_t kind : { textureKind_t::TEX_2D, textureKind_t::TEX_CUBE } ) {
		const d3d12Bytecode_t pixel = Compile( ( kind == textureKind_t::TEX_2D ) ? "psImage" : "psCube", "ps_6_6" );
		if ( vertex.empty() || pixel.empty() ) {
			return;
		}
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
		pso.pRootSignature = root.Get();
		pso.VS = { vertex.data(), vertex.size() };
		pso.PS = { pixel.data(), pixel.size() };
		pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pso.SampleMask = UINT_MAX;
		pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pso.NumRenderTargets = 1;
		pso.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
		pso.SampleDesc.Count = 1;
		gpu.device.Check( device.CreateGraphicsPipelineState( &pso, IID_PPV_ARGS( &pipelines[static_cast<size_t>( kind )] ) ), "CreateGraphicsPipelineState (test)" );
	}

	const auto heap = [&]( D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible ) {
		const D3D12_DESCRIPTOR_HEAP_DESC heapDesc = { type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		idComPtr<ID3D12DescriptorHeap> created;
		gpu.device.Check( device.CreateDescriptorHeap( &heapDesc, IID_PPV_ARGS( &created ) ), "CreateDescriptorHeap (test)" );
		return created;
	};
	viewHeap = heap( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true );
	samplerHeap = heap( D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, true );
	rtvHeap = heap( D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false );

	D3D12_HEAP_PROPERTIES defaultHeap = {};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC targetDesc = {};
	targetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	targetDesc.Width = POINTS;
	targetDesc.Height = 1;
	targetDesc.DepthOrArraySize = 1;
	targetDesc.MipLevels = 1;
	targetDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	targetDesc.SampleDesc.Count = 1;
	targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	targetState.current = D3D12_CreatedTextureState( gpu.device, D3D12_RESOURCE_STATE_RENDER_TARGET );
	if ( !gpu.device.Check( device.CreateCommittedResource( &defaultHeap, D3D12_HEAP_FLAG_NONE, &targetDesc, targetState.current, nullptr,
								IID_PPV_ARGS( &target ) ),
			 "CreateCommittedResource (test target)" ) ) {
		return;
	}
	device.CreateRenderTargetView( target.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart() );
	constants = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_UPLOAD, POINTS * sizeof( idVec4 ), D3D12_RESOURCE_STATE_GENERIC_READ, L"test points" );
	readback = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_READBACK, POINTS * sizeof( idVec4 ), D3D12_RESOURCE_STATE_COPY_DEST, L"test sampled" );
	const D3D12_RANGE nothingRead = { 0, 0 };
	void * cpu = nullptr;
	if ( constants && readback && gpu.device.Check( constants->Map( 0, &nothingRead, &cpu ), "Map (test points)" ) ) {
		mapped = static_cast<idVec4 *>( cpu );
	}
}

std::vector<idVec4> idTestSampler::Sample( d3d12Descriptor_t view, textureKind_t kind, const D3D12_SAMPLER_DESC & sampler, std::span<const idVec4> points ) {
	if ( !Ready() || points.size() > POINTS ) {
		Check( false, "the test sampler is not ready" );
		return {};
	}
	ID3D12Device5 & device = gpu.device.Get();
	const UINT increment = device.GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	const UINT slot = ( kind == textureKind_t::TEX_CUBE ) ? 1 : 0;
	D3D12_CPU_DESCRIPTOR_HANDLE views = viewHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
	none.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	none.ViewDimension = ( slot == 0 ) ? D3D12_SRV_DIMENSION_TEXTURECUBE : D3D12_SRV_DIMENSION_TEXTURE2D;
	none.Texture2D.MipLevels = 1;
	D3D12_CPU_DESCRIPTOR_HANDLE other = views;
	other.ptr += static_cast<SIZE_T>( 1 - slot ) * increment;
	device.CreateShaderResourceView( nullptr, &none, other );
	D3D12_CPU_DESCRIPTOR_HANDLE mine = views;
	mine.ptr += static_cast<SIZE_T>( slot ) * increment;
	device.CopyDescriptorsSimple( 1, mine, gpu.srvPool.Cpu( view ), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	device.CreateSampler( &sampler, samplerHeap->GetCPUDescriptorHandleForHeapStart() );
	std::fill_n( mapped, POINTS, idVec4( 0.0f, 0.0f, 0.0f, 0.0f ) );
	std::copy( points.begin(), points.end(), mapped );

	gpu.barriers.Transition( *target.Get(), targetState, D3D12_RESOURCE_STATE_RENDER_TARGET );
	gpu.barriers.Flush();
	ID3D12GraphicsCommandList4 & list = gpu.List();
	ID3D12DescriptorHeap * heaps[] = { viewHeap.Get(), samplerHeap.Get() };
	list.SetDescriptorHeaps( 2, heaps );
	list.SetGraphicsRootSignature( root.Get() );
	list.SetPipelineState( pipelines[slot].Get() );
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	list.OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
	const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>( POINTS ), 1.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor = { 0, 0, POINTS, 1 };
	list.RSSetViewports( 1, &viewport );
	list.RSSetScissorRects( 1, &scissor );
	list.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	list.SetGraphicsRootConstantBufferView( 0, constants->GetGPUVirtualAddress() );
	list.SetGraphicsRootDescriptorTable( 1, viewHeap->GetGPUDescriptorHandleForHeapStart() );
	list.SetGraphicsRootDescriptorTable( 2, samplerHeap->GetGPUDescriptorHandleForHeapStart() );
	list.DrawInstanced( 3, 1, 0, 0 );

	gpu.barriers.Transition( *target.Get(), targetState, D3D12_RESOURCE_STATE_COPY_SOURCE );
	gpu.barriers.Flush();
	D3D12_TEXTURE_COPY_LOCATION destination = {};
	destination.pResource = readback.Get();
	destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	destination.PlacedFootprint.Footprint = { DXGI_FORMAT_R32G32B32A32_FLOAT, POINTS, 1, 1, POINTS * sizeof( idVec4 ) };
	D3D12_TEXTURE_COPY_LOCATION source = {};
	source.pResource = target.Get();
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list.CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
	gpu.WaitIdle();

	std::vector<idVec4> result( points.size() );
	const D3D12_RANGE everything = { 0, POINTS * sizeof( idVec4 ) };
	void * read = nullptr;
	if ( gpu.device.Check( readback->Map( 0, &everything, &read ), "Map (test sampled)" ) ) {
		memcpy( result.data(), read, result.size() * sizeof( idVec4 ) );
		const D3D12_RANGE nothingWritten = { 0, 0 };
		readback->Unmap( 0, &nothingWritten );
	}
	return result;
}

[[nodiscard]] D3D12_SAMPLER_DESC SamplerOf( samplerFilter_t filter, samplerAddress_t address ) {
	return D3D12_SamplerFor( D3D12_PackSampler( { filter, address, 1.0f, 0.0f } ), false );
}

[[nodiscard]] bool Near( const idVec4 & a, const idVec4 & b, float tolerance ) {
	for ( int i = 0; i < 4; i++ ) {
		if ( !( std::fabs( a[i] - b[i] ) <= tolerance ) ) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] const char * Text( const idVec4 & v ) {
	return va( "(%.4f %.4f %.4f %.4f)", v.x, v.y, v.z, v.w );
}

[[nodiscard]] idImageOpts Opts( textureFormat_t format, int width, int height, int levels, textureType_t type = TT_2D,
	textureColor_t color = CFM_DEFAULT ) {
	idImageOpts opts;
	opts.textureType = type;
	opts.format = format;
	opts.colorFormat = color;
	opts.width = width;
	opts.height = height;
	opts.numLevels = levels;
	return opts;
}

constexpr samplerDesc_t POINT_CLAMP = { samplerFilter_t::NEAREST, samplerAddress_t::CLAMP, 1.0f, 0.0f };

// The 16 texel centres of a 4 x 4 level.
[[nodiscard]] std::vector<idVec4> TexelCentres4x4( float level = 0.0f ) {
	std::vector<idVec4> points;
	for ( int y = 0; y < 4; y++ ) {
		for ( int x = 0; x < 4; x++ ) {
			points.emplace_back( ( x + 0.5f ) / 4.0f, ( y + 0.5f ) / 4.0f, 0.0f, level );
		}
	}
	return points;
}

[[nodiscard]] float Unorm8( byte b ) {
	return b / 255.0f;
}

[[nodiscard]] float Unorm16( const byte * p ) {
	return static_cast<float>( p[0] | ( p[1] << 8 ) ) / 65535.0f;
}

// What GL sampled from one texel of the uploaded data: its internal format, then the swizzle of GL_SetTexParameters.
[[nodiscard]] idVec4 GlTexel( textureFormat_t format, const byte * p ) {
	switch ( format ) {
		case FMT_RGBA8:	  return idVec4( Unorm8( p[0] ), Unorm8( p[1] ), Unorm8( p[2] ), Unorm8( p[3] ) );
		case FMT_XRGB8:	  return idVec4( Unorm8( p[0] ), Unorm8( p[1] ), Unorm8( p[2] ), 1.0f );
		case FMT_ALPHA:	  return idVec4( 1.0f, 1.0f, 1.0f, Unorm8( p[0] ) );
		case FMT_L8A8:	  return idVec4( Unorm8( p[0] ), Unorm8( p[0] ), Unorm8( p[0] ), Unorm8( p[1] ) );
		case FMT_LUM8:	  return idVec4( Unorm8( p[0] ), Unorm8( p[0] ), Unorm8( p[0] ), 1.0f );
		case FMT_INT8:	  return idVec4( Unorm8( p[0] ), Unorm8( p[0] ), Unorm8( p[0] ), Unorm8( p[0] ) );
		case FMT_X16:	  return idVec4( Unorm16( p ), Unorm16( p ), Unorm16( p ), Unorm16( p ) );
		case FMT_Y16_X16: return idVec4( Unorm16( p ), Unorm16( p ), Unorm16( p ), Unorm16( p + 2 ) );
		case FMT_DEPTH:	  {
			float depth;
			memcpy( &depth, p, sizeof( depth ) );
			return idVec4( depth, depth, depth, 1.0f );
		}
		case FMT_RGB565: {
			// UNPACK_SWAP_BYTES: the words of the file are big-endian
			const int word = ( p[0] << 8 ) | p[1];
			return idVec4( ( word >> 11 ) / 31.0f, ( ( word >> 5 ) & 63 ) / 63.0f, ( word & 31 ) / 31.0f, 1.0f );
		}
		default: return idVec4( 0.0f, 0.0f, 0.0f, 0.0f );
	}
}

[[nodiscard]] int TexelBytes( textureFormat_t format ) {
	switch ( format ) {
		case FMT_ALPHA:
		case FMT_LUM8:
		case FMT_INT8:	 return 1;
		case FMT_L8A8:
		case FMT_RGB565:
		case FMT_X16:	 return 2;
		default:		 return 4;
	}
}

[[nodiscard]] std::vector<byte> TexelData( textureFormat_t format, int texels, uint32 seed ) {
	std::vector<byte> data = Pattern( static_cast<size_t>( texels ) * TexelBytes( format ), seed );
	if ( format == FMT_DEPTH ) {
		for ( int i = 0; i < texels; i++ ) {
			const float depth = static_cast<float>( i ) / texels;
			memcpy( data.data() + i * 4, &depth, sizeof( depth ) );
		}
	}
	return data;
}

// Every uncompressed format: 4 x 4 texels uploaded and sampled at their centres equal GL's swizzled texels.
void TextureFormats( idTestGpu & gpu ) {
	idTestSampler sampler( gpu );
	if ( !sampler.Ready() ) {
		return;
	}
	const D3D12_SAMPLER_DESC point = SamplerOf( samplerFilter_t::NEAREST, samplerAddress_t::CLAMP );
	constexpr textureFormat_t FORMATS[] = { FMT_RGBA8, FMT_XRGB8, FMT_ALPHA, FMT_L8A8, FMT_LUM8, FMT_INT8, FMT_RGB565, FMT_DEPTH, FMT_X16, FMT_Y16_X16 };
	for ( const textureFormat_t format : FORMATS ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( format, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test format" );
		if ( !Check( handle != textureHandle_t::NONE, va( "Create format %d", format ) ) ) {
			continue;
		}
		const std::vector<byte> data = TexelData( format, 16, 10 + format );
		gpu.textures.Upload( handle, 0, 0, 4, 4, data.data(), 0 );
		gpu.textures.MakeReadable( handle );
		const std::vector<idVec4> points = TexelCentres4x4();
		const std::vector<idVec4> sampled = sampler.Sample( gpu.textures.SampledView( handle, textureKind_t::TEX_2D ), textureKind_t::TEX_2D, point, points );
		const int bytes = TexelBytes( format );
		const float tolerance = ( format == FMT_X16 || format == FMT_Y16_X16 || format == FMT_DEPTH ) ? 1e-5f : 0.5f / 255.0f;
		for ( size_t i = 0; i < sampled.size(); i++ ) {
			const idVec4 expected = GlTexel( format, data.data() + i * bytes );
			Check( Near( sampled[i], expected, tolerance ), va( "format %d texel %d: %s, GL %s", format, static_cast<int>( i ), Text( sampled[i] ), Text( expected ) ) );
		}
		gpu.textures.Destroy( handle );
	}
	CheckNoLayerErrors( gpu );
}

void Test_WarpTextureFormats() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 ) ) {
		TextureFormats( *gpu );
	}
}

void Test_GpuTextureFormats() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateHardware( 16 << 20 ) ) {
		TextureFormats( *gpu );
	}
}

// Q3: GL swizzles the border colour, so outside the texture a BORDER sampler gives swizzle( base format( border ) ).
void Borders( idTestGpu & gpu ) {
	idTestSampler sampler( gpu );
	if ( !sampler.Ready() ) {
		return;
	}
	struct row_t {
		textureFormat_t format;
		samplerAddress_t address;
		idVec4 gl;
	};
	const row_t rows[] = {
		{ FMT_INT8, samplerAddress_t::BORDER_BLACK, idVec4( 0.0f, 0.0f, 0.0f, 0.0f ) }, // _noFalloff
		{ FMT_INT8, samplerAddress_t::BORDER_TRANSPARENT, idVec4( 0.0f, 0.0f, 0.0f, 0.0f ) },
		{ FMT_ALPHA, samplerAddress_t::BORDER_BLACK, idVec4( 1.0f, 1.0f, 1.0f, 0.0f ) },
		{ FMT_L8A8, samplerAddress_t::BORDER_BLACK, idVec4( 0.0f, 0.0f, 0.0f, 0.0f ) },
		{ FMT_LUM8, samplerAddress_t::BORDER_TRANSPARENT, idVec4( 0.0f, 0.0f, 0.0f, 1.0f ) },
		{ FMT_RGB565, samplerAddress_t::BORDER_TRANSPARENT, idVec4( 0.0f, 0.0f, 0.0f, 1.0f ) }, // lights with alphazeroclamp
		{ FMT_XRGB8, samplerAddress_t::BORDER_TRANSPARENT, idVec4( 0.0f, 0.0f, 0.0f, 1.0f ) },
		{ FMT_RGBA8, samplerAddress_t::BORDER_BLACK, idVec4( 0.0f, 0.0f, 0.0f, 1.0f ) },
		{ FMT_RGBA8, samplerAddress_t::BORDER_TRANSPARENT, idVec4( 0.0f, 0.0f, 0.0f, 0.0f ) },
	};
	for ( const row_t & row : rows ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( row.format, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test border" );
		const std::vector<byte> data( 16 * 4, 200 );
		gpu.textures.Upload( handle, 0, 0, 4, 4, data.data(), 0 );
		gpu.textures.MakeReadable( handle );
		const idVec4 points[] = { idVec4( -0.5f, 0.5f, 0.0f, 0.0f ), idVec4( 0.5f, 1.5f, 0.0f, 0.0f ), idVec4( 0.5f, 0.5f, 0.0f, 0.0f ) };
		const std::vector<idVec4> sampled = sampler.Sample( gpu.textures.SampledView( handle, textureKind_t::TEX_2D ), textureKind_t::TEX_2D,
			SamplerOf( samplerFilter_t::NEAREST, row.address ), points );
		if ( sampled.size() == 3 ) {
			printf( "  format %2d address %d: border %s, inside %s\n", row.format, static_cast<int>( row.address ), Text( sampled[0] ), Text( sampled[2] ) );
			Check( Near( sampled[0], row.gl, 1e-6f ) && Near( sampled[1], row.gl, 1e-6f ), va( "format %d address %d: border %s, GL %s", row.format, static_cast<int>( row.address ), Text( sampled[0] ), Text( row.gl ) ) );
			Check( Near( sampled[2], GlTexel( row.format, data.data() ), 0.5f / 255.0f ), va( "format %d: inside %s", row.format, Text( sampled[2] ) ) );
		}
		gpu.textures.Destroy( handle );
	}
	CheckNoLayerErrors( gpu );
}

void Test_WarpBorders() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 ) ) {
		Borders( *gpu );
	}
}

void Test_GpuBorders() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateHardware( 16 << 20 ) ) {
		Borders( *gpu );
	}
}

// DXT blocks the decoder and the GPU agree on, a few LSB apart (hardware interpolates exactly).
[[nodiscard]] std::vector<byte> Decoded( textureFormat_t format, const std::vector<byte> & blocks, int width, int height ) {
	std::vector<byte> rgba( static_cast<size_t>( width ) * height * 4 );
	idDxtDecoder decoder;
	if ( format == FMT_DXT1 ) {
		decoder.DecompressImageDXT1( blocks.data(), rgba.data(), width, height );
	} else {
		decoder.DecompressImageDXT5( blocks.data(), rgba.data(), width, height );
	}
	return rgba;
}

// A 6 x 6 DXT1 and DXT5 base (whole blocks: 8 x 8 of data), native with OPTIONS8, decoded into RGBA8 without.
void UnalignedBlocks( idTestGpu & gpu ) {
	idTestSampler sampler( gpu );
	if ( !sampler.Ready() ) {
		return;
	}
	idD3D12TextureStore decoding( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool, gpu.samplers, gpu.uploader, gpu.barriers, false );
	decoding.RecordUploads( true );
	gpu.textures.RecordUploads( true );
	const D3D12_SAMPLER_DESC point = SamplerOf( samplerFilter_t::NEAREST, samplerAddress_t::CLAMP );
	for ( const textureFormat_t format : { FMT_DXT1, FMT_DXT5 } ) {
		const std::vector<byte> blocks = Pattern( 4 * ( ( format == FMT_DXT1 ) ? 8 : 16 ), 20 + format );
		const std::vector<byte> rgba = Decoded( format, blocks, 8, 8 );
		for ( const bool native : { false, true } ) {
			idD3D12TextureStore & store = native ? gpu.textures : decoding;
			if ( native && !gpu.device.Features().unalignedBlocks ) {
				printf( "  no OPTIONS8: format %d 6 x 6 is decoded here too\n", format );
			}
			const textureHandle_t handle = store.Create( Opts( format, 6, 6, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test unaligned" );
			if ( !Check( handle != textureHandle_t::NONE, "Create 6 x 6" ) ) {
				continue;
			}
			const bool decoded = store.Get( handle ).format.convert != d3d12Convert_t::NONE;
			Check( decoded == ( !native || !gpu.device.Features().unalignedBlocks ), va( "format %d native %d: decoded %d", format, native, decoded ) );
			store.Upload( handle, 0, 0, 6, 6, blocks.data(), 0 );
			store.MakeReadable( handle );
			std::vector<idVec4> points;
			for ( int i = 0; i < 16; i++ ) {
				const int x = ( i * 5 ) % 6;
				const int y = ( i * 7 + i / 6 ) % 6;
				points.emplace_back( ( x + 0.5f ) / 6.0f, ( y + 0.5f ) / 6.0f, static_cast<float>( x ), static_cast<float>( y ) );
			}
			std::vector<idVec4> lookups = points;
			for ( idVec4 & p : lookups ) {
				p.z = 0.0f;
				p.w = 0.0f;
			}
			const std::vector<idVec4> sampled = sampler.Sample( store.SampledView( handle, textureKind_t::TEX_2D ), textureKind_t::TEX_2D, point, lookups );
			// the decoded copy is the decoder's output exactly; the GPU's BC decoding may round differently
			const float tolerance = decoded ? 0.5f / 255.0f : 3.5f / 255.0f;
			for ( size_t i = 0; i < sampled.size(); i++ ) {
				const byte * texel = rgba.data() + ( static_cast<int>( points[i].w ) * 8 + static_cast<int>( points[i].z ) ) * 4;
				const idVec4 expected( Unorm8( texel[0] ), Unorm8( texel[1] ), Unorm8( texel[2] ), Unorm8( texel[3] ) );
				Check( Near( sampled[i], expected, tolerance ), va( "format %d native %d texel %d,%d: %s, decoder %s", format, native, static_cast<int>( points[i].z ), static_cast<int>( points[i].w ), Text( sampled[i] ), Text( expected ) ) );
			}
		}
	}
	idD3D12TextureCheck check( gpu.device, gpu, gpu.barriers, gpu.graveyard );
	const d3d12TextureCheckResult_t decodedCheck = check.Run( decoding );
	Check( decodedCheck.subresources == 2 && decodedCheck.mismatches == 0, "the decoded copies read back as the decoder wrote them" );
	const d3d12TextureCheckResult_t nativeCheck = check.Run( gpu.textures );
	Check( nativeCheck.subresources == 2 && nativeCheck.mismatches == 0, "the blocks read back as uploaded" );
	gpu.WaitIdle();
	decoding.DestroyAll();
	CheckNoLayerErrors( gpu );
}

void Test_WarpUnalignedBlocks() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 ) ) {
		UnalignedBlocks( *gpu );
	}
}

void Test_GpuUnalignedBlocks() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateHardware( 16 << 20 ) ) {
		UnalignedBlocks( *gpu );
	}
}

// GL's face order and orientation: face f texel ( i, j ) is what the GL direction of its centre samples.
[[nodiscard]] idVec3 CubeDirection( int face, float s, float t ) {
	const float sc = s * 2.0f - 1.0f;
	const float tc = t * 2.0f - 1.0f;
	switch ( face ) {
		case 0:	 return idVec3( 1.0f, -tc, -sc );
		case 1:	 return idVec3( -1.0f, -tc, sc );
		case 2:	 return idVec3( sc, 1.0f, tc );
		case 3:	 return idVec3( sc, -1.0f, -tc );
		case 4:	 return idVec3( sc, -tc, 1.0f );
		default: return idVec3( -sc, -tc, -1.0f );
	}
}

void Test_WarpCubeFaces() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	idTestSampler sampler( *gpu );
	if ( !sampler.Ready() ) {
		return;
	}
	gpu->textures.CreateDefaults();
	const textureHandle_t handle = gpu->textures.Create( Opts( FMT_RGBA8, 2, 0, 2, TT_CUBIC ), textureRole_t::SAMPLED, POINT_CLAMP, "test cube" );
	if ( !Check( handle != textureHandle_t::NONE, "Create a cube" ) ) {
		return;
	}
	const d3d12Texture_t & cube = gpu->textures.Get( handle );
	Check( cube.surface.faces == 6 && cube.surface.width == 2 && cube.surface.height == 2 && cube.surface.levels == 2, "6 faces of 2 x 2, 2 levels" );
	for ( int face = 0; face < 6; face++ ) {
		byte texels[4][4];
		for ( int i = 0; i < 4; i++ ) {
			texels[i][0] = static_cast<byte>( 40 * face + 10 * i );
			texels[i][1] = static_cast<byte>( 255 - 30 * face );
			texels[i][2] = static_cast<byte>( 60 * i );
			texels[i][3] = 255;
		}
		gpu->textures.Upload( handle, 0, face, 2, 2, texels, 0 );
		const byte level1[4] = { static_cast<byte>( face ), 1, 2, 255 };
		gpu->textures.Upload( handle, 1, face, 1, 1, level1, 0 );
	}
	gpu->textures.MakeReadable( handle );
	const D3D12_SAMPLER_DESC point = SamplerOf( samplerFilter_t::NEAREST, samplerAddress_t::CLAMP );
	for ( int firstFace = 0; firstFace < 6; firstFace += 4 ) {
		std::vector<idVec4> points;
		std::vector<idVec4> expected;
		for ( int face = firstFace; face < Min( firstFace + 4, 6 ); face++ ) {
			for ( int i = 0; i < 4; i++ ) {
				const idVec3 direction = CubeDirection( face, ( ( i & 1 ) + 0.5f ) / 2.0f, ( ( i >> 1 ) + 0.5f ) / 2.0f );
				points.emplace_back( direction.x, direction.y, direction.z, 0.0f );
				expected.emplace_back( ( 40 * face + 10 * i ) / 255.0f, ( 255 - 30 * face ) / 255.0f, ( 60 * i ) / 255.0f, 1.0f );
			}
		}
		const std::vector<idVec4> sampled = sampler.Sample( gpu->textures.SampledView( handle, textureKind_t::TEX_CUBE ), textureKind_t::TEX_CUBE, point,
			points );
		for ( size_t i = 0; i < sampled.size(); i++ ) {
			Check( Near( sampled[i], expected[i], 0.5f / 255.0f ), va( "face %d texel %d: %s, expected %s", firstFace + static_cast<int>( i ) / 4, static_cast<int>( i ) % 4, Text( sampled[i] ), Text( expected[i] ) ) );
		}
	}
	const D3D12_SAMPLER_DESC mips = SamplerOf( samplerFilter_t::LINEAR_MIP_NEAREST, samplerAddress_t::CLAMP );
	const idVec4 level1[] = { idVec4( 0.0f, 0.0f, -1.0f, 1.0f ), idVec4( 1.0f, 0.0f, 0.0f, 1.0f ) };
	const std::vector<idVec4> sampledLevel = sampler.Sample( gpu->textures.SampledView( handle, textureKind_t::TEX_CUBE ), textureKind_t::TEX_CUBE, mips,
		level1 );
	Check( sampledLevel.size() == 2 && Near( sampledLevel[0], idVec4( 5 / 255.0f, 1 / 255.0f, 2 / 255.0f, 1.0f ), 0.5f / 255.0f )
			&& Near( sampledLevel[1], idVec4( 0.0f, 1 / 255.0f, 2 / 255.0f, 1.0f ), 0.5f / 255.0f ),
		"level 1 of -Z and +X" );

	// R11: the fallbacks, and a view of the other kind, read opaque black
	const idVec4 centre[] = { idVec4( 0.5f, 0.5f, 1.0f, 0.0f ) };
	const idVec4 black( 0.0f, 0.0f, 0.0f, 1.0f );
	const std::vector<idVec4> none2D = sampler.Sample( gpu->textures.SampledView( textureHandle_t::NONE, textureKind_t::TEX_2D ), textureKind_t::TEX_2D,
		point, centre );
	const std::vector<idVec4> cubeAs2D = sampler.Sample( gpu->textures.SampledView( handle, textureKind_t::TEX_2D ), textureKind_t::TEX_2D, point, centre );
	const std::vector<idVec4> noneCube = sampler.Sample( gpu->textures.SampledView( textureHandle_t::NONE, textureKind_t::TEX_CUBE ),
		textureKind_t::TEX_CUBE, point, centre );
	Check( none2D.size() == 1 && Near( none2D[0], black, 0.0f ), va( "NONE as 2D: %s", none2D.empty() ? "-" : Text( none2D[0] ) ) );
	Check( cubeAs2D.size() == 1 && Near( cubeAs2D[0], black, 0.0f ), "a cube bound as 2D samples the black 2D fallback" );
	Check( noneCube.size() == 1 && Near( noneCube[0], black, 0.0f ), "NONE as a cube" );
	CheckNoLayerErrors( *gpu );
}

// BC levels under 4 pixels come as whole blocks, a cube's with width 4; mips and the round trip of every subresource.
void Test_WarpTextureLevels() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	idTestSampler sampler( *gpu );
	if ( !sampler.Ready() ) {
		return;
	}
	gpu->textures.RecordUploads( true );
	const textureHandle_t bc = gpu->textures.Create( Opts( FMT_DXT1, 8, 8, 4 ), textureRole_t::SAMPLED, POINT_CLAMP, "test bc levels" );
	const textureHandle_t rgba = gpu->textures.Create( Opts( FMT_RGBA8, 8, 4, 4 ), textureRole_t::SAMPLED, POINT_CLAMP, "test rgba levels" );
	const textureHandle_t lum = gpu->textures.Create( Opts( FMT_LUM8, 5, 3, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test pitch" );
	if ( !Check( bc != textureHandle_t::NONE && rgba != textureHandle_t::NONE && lum != textureHandle_t::NONE, "Create" ) ) {
		return;
	}
	for ( int level = 0; level < 4; level++ ) {
		const int size = Max( 4, 8 >> level );
		const std::vector<byte> blocks = Pattern( static_cast<size_t>( size / 4 ) * ( size / 4 ) * 8, 30 + level );
		gpu->textures.Upload( bc, level, 0, size, size, blocks.data(), 0 );
		const byte colour[4] = { static_cast<byte>( 50 * level ), 7, 9, 255 };
		std::vector<byte> rgbaLevel;
		for ( int i = 0; i < Max( 1, 8 >> level ) * Max( 1, 4 >> level ); i++ ) {
			rgbaLevel.insert( rgbaLevel.end(), colour, colour + 4 );
		}
		gpu->textures.Upload( rgba, level, 0, Max( 1, 8 >> level ), Max( 1, 4 >> level ), rgbaLevel.data(), 0 );
	}
	// a cinematic plane: 5 x 3 of a buffer 8 pixels wide
	const std::vector<byte> plane = Pattern( 8 * 3, 40 );
	gpu->textures.Upload( lum, 0, 0, 5, 3, plane.data(), 8 );
	gpu->textures.MakeReadable( rgba );
	gpu->textures.MakeReadable( lum );

	const D3D12_SAMPLER_DESC mips = SamplerOf( samplerFilter_t::LINEAR_MIP_NEAREST, samplerAddress_t::CLAMP );
	std::vector<idVec4> levelPoints;
	for ( int level = 0; level < 4; level++ ) {
		levelPoints.emplace_back( 0.5f, 0.5f, 0.0f, static_cast<float>( level ) );
	}
	const std::vector<idVec4> levels = sampler.Sample( gpu->textures.SampledView( rgba, textureKind_t::TEX_2D ), textureKind_t::TEX_2D, mips, levelPoints );
	for ( size_t level = 0; level < levels.size(); level++ ) {
		Check( Near( levels[level], idVec4( 50 * level / 255.0f, 7 / 255.0f, 9 / 255.0f, 1.0f ), 0.5f / 255.0f ), va( "RGBA8 level %d: %s", static_cast<int>( level ), Text( levels[level] ) ) );
	}
	std::vector<idVec4> pitchPoints;
	for ( int i = 0; i < 15; i++ ) {
		pitchPoints.emplace_back( ( i % 5 + 0.5f ) / 5.0f, ( i / 5 + 0.5f ) / 3.0f, 0.0f, 0.0f );
	}
	const std::vector<idVec4> pitched = sampler.Sample( gpu->textures.SampledView( lum, textureKind_t::TEX_2D ), textureKind_t::TEX_2D,
		SamplerOf( samplerFilter_t::NEAREST, samplerAddress_t::CLAMP ), pitchPoints );
	for ( size_t i = 0; i < pitched.size(); i++ ) {
		const float l = Unorm8( plane[( i / 5 ) * 8 + i % 5] );
		Check( Near( pitched[i], idVec4( l, l, l, 1.0f ), 0.5f / 255.0f ), va( "LUM8 with a pitch, texel %d: %s", static_cast<int>( i ), Text( pitched[i] ) ) );
	}

	idD3D12TextureCheck check( gpu->device, *gpu, gpu->barriers, gpu->graveyard );
	const d3d12TextureCheckResult_t result = check.Run( gpu->textures );
	Check( result.textures == 3 && result.subresources == 9 && result.mismatches == 0 && result.unrecorded == 0,
		va( "the round trip: %d textures, %d subresources, %d mismatches", result.textures, result.subresources, result.mismatches ) );
	gpu->textures.Get( rgba ).uploads[2].hash ^= 1;
	const d3d12TextureCheckResult_t broken = check.Run( gpu->textures );
	Check( broken.mismatches == 1, "a wrong hash is one mismatch" );
	CheckNoLayerErrors( *gpu );
}

// R3: the resource and its view slot die after an explicit wait for the open list; the slot is reused.
void Test_WarpTextureGraves() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	const textureHandle_t first = gpu->textures.Create( Opts( FMT_RGBA8, 64, 64, 7 ), textureRole_t::SAMPLED, POINT_CLAMP, "test grave" );
	const textureHandle_t depth = gpu->textures.Create( Opts( FMT_RGBA8, 32, 32, 1 ), textureRole_t::DEPTH_COPY, POINT_CLAMP, "test depth copy" );
	if ( !Check( first != textureHandle_t::NONE && depth != textureHandle_t::NONE, "Create" ) ) {
		return;
	}
	Check( gpu->textures.Get( depth ).surface.rtv.IsValid() && !gpu->textures.Get( first ).surface.rtv.IsValid(), "only DEPTH_COPY has an RTV" );
	const uint64 bytes = gpu->textures.Bytes();
	Check( gpu->textures.Num() == 2 && bytes >= 64 * 64 * 4 + 32 * 32 * 4, va( "%llu bytes", static_cast<unsigned long long>( bytes ) ) );
	const d3d12Descriptor_t slot = gpu->textures.Get( first ).surface.srv;
	const std::vector<byte> data = Pattern( 64 * 64 * 4, 50 );
	gpu->textures.Upload( first, 0, 0, 64, 64, data.data(), 0 );
	gpu->textures.Destroy( first );
	gpu->textures.Destroy( depth );
	Check( gpu->textures.Find( first ) == nullptr && gpu->textures.Num() == 0 && gpu->textures.Bytes() == 0, "the handles die at once" );
	Check( gpu->graveyard.Pending() == 6, va( "%d graves: two resources, two views, an RTV and the sampler they held", gpu->graveyard.Pending() ) );
	const textureHandle_t early = gpu->textures.Create( Opts( FMT_RGBA8, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test early" );
	Check( gpu->textures.Get( early ).surface.srv != slot, "the slot is not reused before the wait" );
	gpu->textures.Destroy( early );
	gpu->WaitIdle();
	Check( gpu->graveyard.Pending() == 0, "collected after the wait" );
	const textureHandle_t again = gpu->textures.Create( Opts( FMT_RGBA8, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test again" );
	Check( gpu->textures.Get( again ).surface.srv == slot, "the lowest slot again" );
	Check( gpu->textures.Create( Opts( FMT_NONE, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test none" ) == textureHandle_t::NONE, "FMT_NONE" );
	CheckNoLayerErrors( *gpu );
}

// ---- base/shaders through DXC -------------------------------------------------------------------------------

[[nodiscard]] std::optional<idStr> ReadDiskText( const idStr & path ) {
	FILE * file = nullptr;
	if ( fopen_s( &file, path.c_str(), "rb" ) != 0 || file == nullptr ) {
		return std::nullopt;
	}
	idStr text;
	char buffer[4096];
	for ( size_t read; ( read = fread( buffer, 1, sizeof( buffer ), file ) ) > 0; ) {
		text.Append( buffer, static_cast<int>( read ) );
	}
	fclose( file );
	return text;
}

[[nodiscard]] idStr WithoutCarriageReturns( const idStr & text ) {
	idStr out = text;
	out.Replace( "\r", "" );
	return out;
}

[[nodiscard]] idStr RepoPath( const char * relative ) {
	return idStr( D3D12_TESTS_SOURCE_DIR ) + "/" + relative;
}

[[nodiscard]] std::unique_ptr<idD3D12Library> LoadLibraries() {
	auto library = idD3D12Library::Load();
	if ( !library ) {
		Check( false, va( "idD3D12Library::Load: %s", library.error().c_str() ) );
		return nullptr;
	}
	return std::make_unique<idD3D12Library>( std::move( *library ) );
}

[[nodiscard]] idStr ParmList( const shaderStageInfo_t & info ) {
	if ( info.numParms == 0 ) {
		return "-";
	}
	idStr list;
	for ( int i = 0; i < info.numParms; i++ ) {
		list += va( ( i > 0 ) ? ",%d" : "%d", info.parms[i] );
	}
	return list;
}

// The value of key=value in a renderProgInfo line.
[[nodiscard]] idStr InfoField( const idStr & line, const char * key ) {
	const idStr prefix = idStr( " " ) + key + "=";
	const int start = line.Find( prefix );
	if ( start < 0 ) {
		return idStr();
	}
	idStr value = line.c_str() + start + prefix.Length();
	const int end = value.Find( ' ' );
	if ( end >= 0 ) {
		value.CapLength( end );
	}
	return value;
}

// A path under base/ from the repo, as fileSystem gives it to the engine.
[[nodiscard]] d3d12ShaderReader_t RepoReader() {
	return []( const char * path ) { return ReadDiskText( RepoPath( idStr( "base/" ) + path ) ); };
}

// A stage by the name shared code gives it ("gui.vfp", "depth_skinned"), from base/shaders.
[[nodiscard]] std::expected<d3d12ShaderStage_t, idStr> RepoStage( idD3D12HlslCompiler & compiler, const char * name, shaderStageType_t type ) {
	const std::optional<d3d12HlslSource_t> source = D3D12_FindHlslSource( name, compiler.Reader() );
	if ( !source ) {
		return std::unexpected( idStr( va( "%s: no HLSL", name ) ) );
	}
	return D3D12_BuildHlslStage( compiler, type, name, *source );
}

// Every stage of a shaders/*.hlsl, the SKINNED variant included.
[[nodiscard]] std::vector<d3d12HlslEntry_t> HlslStages( const idD3D12Library & library, const char * file ) {
	const std::optional<d3d12HlslSource_t> plain = D3D12_FindHlslSource( file, RepoReader() );
	if ( !Check( plain.has_value(), va( "%s: not found", file ) ) ) {
		return {};
	}
	auto entries = D3D12_HlslEntries( library, *plain, RepoReader() );
	if ( !Check( entries.has_value(), va( "%s: %s", file, entries ? "" : entries.error().c_str() ) ) ) {
		return {};
	}
	return std::move( *entries );
}

// The masks are the b3 members a stage reads, as GL's are its active sampler uniforms: a texture declared
// but not sampled counts for nothing. A register binding of a texture is refused.
void Test_HlslBindless() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	const auto source = []( const char * text ) {
		d3d12HlslSource_t made;
		made.name = "test_bindless";
		made.path = "shaders/test_bindless.hlsl";
		made.text = text;
		return made;
	};
	const auto built = compiler.Build( source(
										   "#include \"include/bindless.hlsli\"\n"
										   "TEXTURE2D( Texture2D, bumpMap, 0 );\n"
										   "TEXTURECUBE( TextureCube, environmentMap, 2 );\n"
										   "TEXTURE2D( Texture2D, unusedMap, 3 );\n"
										   "SAMPLER( bumpSampler, 0 );\n"
										   "SAMPLER( environmentSampler, 2 );\n"
										   "float4 PSMain( float4 position : SV_Position, float3 direction : TEXCOORD0 ) : SV_Target {\n"
										   "	return bumpMap.Sample( bumpSampler, direction.xy ) + environmentMap.Sample( environmentSampler, direction );\n"
										   "}\n" ),
		shaderStageType_t::FRAGMENT, hlslParms_t::ANY );
	if ( Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		Check( built->reflection.samplerMask == 0x5 && built->reflection.cubeMask == 0x4, va( "samplers 0x%x, cubes 0x%x: not 0x5 and 0x4", built->reflection.samplerMask, built->reflection.cubeMask ) );
	}
	const auto bound = compiler.Build( source(
										   "Texture2D map : register( t0 );\n"
										   "SamplerState mapSampler : register( s0 );\n"
										   "float4 PSMain( float4 position : SV_Position ) : SV_Target { return map.Sample( mapSampler, position.xy ); }\n" ),
		shaderStageType_t::FRAGMENT, hlslParms_t::ANY );
	Check( !bound && bound.error().Find( "bindless.hlsli" ) >= 0, bound ? "a texture at t0 compiled" : bound.error().c_str() );
	// a draw fills sampler<n> from the texture at n: a program reading another slot's sampler is refused
	const auto lone = compiler.Build( source(
										  "#include \"include/bindless.hlsli\"\n"
										  "TEXTURE2D( Texture2D, map, 1 );\n"
										  "SAMPLER( mapSampler, 0 );\n"
										  "float4 PSMain( float4 position : SV_Position ) : SV_Target { return map.Sample( mapSampler, position.xy ); }\n" ),
		shaderStageType_t::FRAGMENT );
	Check( !lone && lone.error().Find( "SAMPLER( ..., 0 )" ) >= 0, lone ? "sampler 0 with texture 1 compiled" : lone.error().c_str() );

	// b4 is the GPU scene, for the pixel stage of a program the table marks as tracing and for nothing else
	const char * tracing =
		"#include \"include/rtDraw.hlsli\"\n"
		"float4 PSMain( float4 position : SV_Position ) : SV_Target { return RtDrawValid() ? float4( rtNoise, 0.0, 0.0, 1.0 ) : 0.0; }\n";
	for ( const hlslParms_t parms : { hlslParms_t::RENDER_PARMS, hlslParms_t::ANY } ) {
		const auto refused = compiler.Build( source( tracing ), shaderStageType_t::FRAGMENT, parms );
		Check( !refused && refused.error().Find( "marks as tracing" ) >= 0, refused ? "b4 compiled without the mark" : refused.error().c_str() );
	}
	const auto traced = compiler.Build( source( tracing ), shaderStageType_t::FRAGMENT, hlslParms_t::TRACING );
	Check( traced.has_value() && traced->reflection.traces, traced ? "b4 is not reflected as tracing" : traced.error().c_str() );
	if ( built ) {
		Check( !built->reflection.traces, "a stage without b4 does not trace" );
	}
	const auto vertexTrace = compiler.Build( source(
												 "#include \"include/rtDraw.hlsli\"\n"
												 "float4 VSMain( float4 position : POSITION ) : SV_Position { return RtDrawValid() ? position : 0.0; }\n" ),
		shaderStageType_t::VERTEX, hlslParms_t::TRACING );
	Check( !vertexTrace && vertexTrace.error().Find( "marks as tracing" ) >= 0, vertexTrace ? "b4 compiled in a vertex stage" : vertexTrace.error().c_str() );
	const auto shifted = compiler.Build( source(
											 "cbuffer TraceResources : register( b4 ) { uint rtTlas; uint rtFlags; };\n"
											 "float4 PSMain( float4 position : SV_Position ) : SV_Target { return float4( rtTlas, rtFlags, 0.0, 1.0 ); }\n" ),
		shaderStageType_t::FRAGMENT, hlslParms_t::TRACING );
	Check( !shifted && shifted.error().Find( "rtDraw.hlsli" ) >= 0, shifted ? "another b4 layout compiled" : shifted.error().c_str() );
}

// renderer/BlueNoise.h: each channel holds every value 16 times, its means over 8 x 8 blocks are flat (white noise:
// a variance of 85.3) and its neighbours far apart (white noise: 85.3 on average); the two channels are two textures.
void Test_NoiseTable() {
	constexpr int SIZE = BLUE_NOISE_SIZE;
	std::array<double, 2> means = {};
	for ( int channel = 0; channel < 2; channel++ ) {
		const auto at = [channel]( int x, int y ) { return static_cast<int>( blueNoise[( ( y & ( SIZE - 1 ) ) * SIZE + ( x & ( SIZE - 1 ) ) ) * 2 + channel] ); };
		std::array<int, 256> counts = {};
		double step = 0.0;
		for ( int y = 0; y < SIZE; y++ ) {
			for ( int x = 0; x < SIZE; x++ ) {
				counts[at( x, y )]++;
				step += abs( at( x, y ) - at( x + 1, y ) ) + abs( at( x, y ) - at( x, y + 1 ) );
				means[channel] += at( x, y );
			}
		}
		step /= 2.0 * SIZE * SIZE;
		means[channel] /= SIZE * SIZE;
		Check( std::ranges::all_of( counts, []( int count ) { return count == SIZE * SIZE / 256; } ), va( "channel %d: every value %d times", channel, SIZE * SIZE / 256 ) );
		double variance = 0.0;
		for ( int by = 0; by < SIZE; by += 8 ) {
			for ( int bx = 0; bx < SIZE; bx += 8 ) {
				double block = 0.0;
				for ( int i = 0; i < 64; i++ ) {
					block += at( bx + ( i & 7 ), by + ( i >> 3 ) );
				}
				variance += Square( block / 64.0 - means[channel] );
			}
		}
		variance /= ( SIZE / 8 ) * ( SIZE / 8 );
		Check( variance < 20.0, va( "channel %d: the variance of the 8 x 8 means is %.2f", channel, variance ) );
		Check( step > 95.0, va( "channel %d: neighbours differ by %.2f on average", channel, step ) );
	}
	double covariance = 0.0;
	std::array<double, 2> spread = {};
	for ( int i = 0; i < SIZE * SIZE; i++ ) {
		const double a = blueNoise[i * 2] - means[0];
		const double b = blueNoise[i * 2 + 1] - means[1];
		covariance += a * b;
		spread[0] += a * a;
		spread[1] += b * b;
	}
	const double correlation = covariance / sqrt( spread[0] * spread[1] );
	Check( fabs( correlation ) < 0.1, va( "the channels correlate by %.3f", correlation ) );
}

// The preprocess sees the stage's profile: a file that parts its stages by __SHADER_TARGET_STAGE builds both.
void Test_HlslTargetMacros() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	d3d12HlslSource_t source;
	source.name = "test_target";
	source.path = "shaders/test_target.hlsl";
	source.text =
		"#if __SHADER_TARGET_STAGE == __SHADER_STAGE_VERTEX\n"
		"float4 VSMain() : SV_Position { return 0; }\n"
		"#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_PIXEL\n"
		"float4 PSMain() : SV_Target { return 1; }\n"
		"#else\n"
		"#error no stage\n"
		"#endif\n";
	for ( const shaderStageType_t stage : { shaderStageType_t::VERTEX, shaderStageType_t::FRAGMENT } ) {
		const auto built = compiler.Build( source, stage, hlslParms_t::ANY );
		Check( built.has_value(), va( "%s: %s", D3D12_StageEntry( stage ), built ? "" : built.error().c_str() ) );
	}
	Check( compiler.Compiled() == 2, va( "two texts, two DXC runs: %d", compiler.Compiled() ) );
}

// Every stage of the backend's own passes builds from base/shaders/internal.
void Test_HlslInternalStages() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	std::vector<d3d12HlslSource_t> sources;
	for ( const d3d12InternalStage_t & stage : D3D12_InternalStages() ) {
		std::optional<d3d12HlslSource_t> source = D3D12_InternalSource( stage, RepoReader() );
		if ( Check( source.has_value(), va( "shaders/internal/%s.hlsl", stage.file ) ) ) {
			sources.push_back( std::move( *source ) );
		}
	}
	if ( sources.size() != D3D12_InternalStages().size() ) {
		return;
	}
	std::vector<d3d12HlslRequest_t> requests;
	for ( size_t i = 0; i < sources.size(); i++ ) {
		requests.push_back( { &sources[i], D3D12_InternalStages()[i].type, hlslParms_t::ANY } );
	}
	const std::vector<d3d12HlslResult_t> built = compiler.BuildAll( requests );
	for ( size_t i = 0; i < built.size(); i++ ) {
		Check( built[i].has_value(), va( "%s: %s", sources[i].name.c_str(), built[i] ? "" : built[i].error().c_str() ) );
	}
}

// A compute stage binds b0 and b1 (at most the root constants) and reads its resources through ResourceDescriptorHeap.
void Test_HlslCompute() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	const auto source = []( const char * text ) {
		d3d12HlslSource_t made;
		made.name = "test_compute";
		made.path = "shaders/test_compute.hlsl";
		made.text = text;
		return made;
	};
	const auto built = compiler.Build( source(
										   "cbuffer Parms : register( b0 ) { uint target; };\n"
										   "cbuffer Level : register( b1 ) { uint level; };\n"
										   "[numthreads( 8, 4, 1 )]\n"
										   "void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
										   "	RWTexture2D<float4> output = ResourceDescriptorHeap[target];\n"
										   "	output[id.xy] = float4( level, 0.0, 0.0, 1.0 );\n"
										   "}\n" ),
		shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	if ( Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		const std::array<uint32, 3> & group = built->reflection.threadGroup;
		Check( group[0] == 8 && group[1] == 4 && group[2] == 1, va( "numthreads %u %u %u, not 8 4 1", group[0], group[1], group[2] ) );
	}
	const auto bound = compiler.Build( source(
										   "RWTexture2D<float4> output : register( u0 );\n"
										   "[numthreads( 8, 8, 1 )]\n"
										   "void CSMain( uint3 id : SV_DispatchThreadID ) { output[id.xy] = 1.0; }\n" ),
		shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	Check( !bound && bound.error().Find( "ResourceDescriptorHeap" ) >= 0, bound ? "a UAV at u0 compiled" : bound.error().c_str() );
	const auto large = compiler.Build( source(
										   "cbuffer Parms : register( b0 ) { uint target; };\n"
										   "cbuffer Level : register( b1 ) { uint4 a; uint4 b; uint c; };\n"
										   "[numthreads( 8, 8, 1 )]\n"
										   "void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
										   "	RWTexture2D<float4> output = ResourceDescriptorHeap[target];\n"
										   "	output[id.xy] = float4( a.x, b.x, c, 1.0 );\n"
										   "}\n" ),
		shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	Check( !large && large.error().Find( "root constants" ) >= 0, large ? "36 bytes at b1 compiled" : large.error().c_str() );
}

// Stages from the preprocessed text: names in comments, and a SKINNED that changes nothing, add none.
void Test_HlslEntries() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	const d3d12ShaderReader_t reader = []( const char * path ) -> std::optional<idStr> {
		if ( idStr::Icmp( path, "shaders/include/a.hlsli" ) == 0 ) {
			return idStr( "#if SKINNED\nfloat4 Skin( float4 p ) { return p * 2.0; }\n#endif\n" );
		}
		return std::nullopt;
	};
	const auto Entries = [&]( const char * text ) {
		d3d12HlslSource_t source;
		source.name = "test";
		source.path = "shaders/test.hlsl";
		source.text = text;
		idStr list;
		if ( const auto entries = D3D12_HlslEntries( *library, source, reader ) ) {
			for ( const auto & [variant, stage] : *entries ) {
				list += va( "%s%s:%s", list.IsEmpty() ? "" : " ", variant.name.c_str(), ( stage == shaderStageType_t::VERTEX ) ? "VS" : "PS" );
			}
		} else {
			list = entries.error();
		}
		return list;
	};
	const idStr vsOnly = Entries( "// no PSMain here, and SKINNED is a word\nfloat4 VSMain() : SV_Position { return 0; }\n" );
	Check( vsOnly == "test:VS", va( "a comment adds nothing: %s", vsOnly.c_str() ) );
	const idStr both = Entries( "float4 VSMain () : SV_Position { return 0; }\nfloat4 PSMainColor() { return 1; }\nfloat4 PSMain() : SV_Target { return 1; }\n" );
	Check( both == "test:VS test:PS", va( "whole names before a '(': %s", both.c_str() ) );
	const idStr skinned = Entries( "#include \"include/a.hlsli\"\nfloat4 VSMain( float4 p : POSITION ) : SV_Position { return p; }\n" );
	Check( skinned == "test:VS test_skinned:VS", va( "SKINNED in an include makes a variant: %s", skinned.c_str() ) );
	const idStr unchanged = Entries( "#if SKINNED\n#endif\nfloat4 VSMain() : SV_Position { return 0; }\n" );
	Check( unchanged == "test:VS", va( "an empty SKINNED block makes none: %s", unchanged.c_str() ) );
}

// DXC compiles every stage of base/shaders without a warning; the backend can fill every binding it has.
void Test_HlslSourcesCompile() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	int stages = 0;
	for ( const std::filesystem::directory_entry & entry : std::filesystem::directory_iterator( RepoPath( "base/shaders" ).c_str() ) ) {
		if ( !entry.is_regular_file() || entry.path().extension() != ".hlsl" ) {
			continue;
		}
		for ( const auto & [source, type] : HlslStages( *library, entry.path().filename().string().c_str() ) ) {
			stages++;
			const char * entryPoint = D3D12_StageEntry( type );
			std::vector<const char *> defines;
			for ( int i = 0; i < source.defines.Num(); i++ ) {
				defines.push_back( source.defines[i].c_str() );
			}
			const d3d12ShaderReader_t reader = RepoReader();
			const auto preprocessed = D3D12_DxcPreprocess( *library, std::string_view( source.text.c_str(), source.text.Length() ), source.path,
				defines, reader );
			if ( !Check( preprocessed.has_value(), va( "%s %s: %s", source.name.c_str(), entryPoint, preprocessed ? "" : preprocessed.error().c_str() ) ) ) {
				continue;
			}
			const auto output = D3D12_DxcCompile( *library, std::string_view( preprocessed->c_str(), preprocessed->Length() ), source.path, entryPoint,
				( type == shaderStageType_t::VERTEX ) ? "vs_6_6" : "ps_6_6" );
			if ( Check( output.has_value(), va( "%s %s: %s", source.name.c_str(), entryPoint, output ? "" : output.error().c_str() ) ) ) {
				Check( output->warnings.IsEmpty(), va( "%s %s: %s", source.name.c_str(), entryPoint, output->warnings.c_str() ) );
				Check( D3D12_DxilSigned( output->code ), va( "%s %s: signed", source.name.c_str(), entryPoint ) );
			}
			const auto built = compiler.Build( source, type, D3D12_ProgramParms( source.name ) );
			Check( built.has_value(), va( "%s %s: %s", source.name.c_str(), entryPoint, built ? "" : built.error().c_str() ) );
		}
	}
	printf( "  %d stages\n", stages );
	Check( stages > 0, "base/shaders has stages" );
}

// renderProgInfo.txt against base/shaders: every program has its stages there, with the same parms in the same
// order, masks and tracing, and the PS reads what the VS writes. id's programs are there as GL reported
// them on mars_city1 (attribMask a superset of GL's), ours as they were reviewed (attribMask the same).
void Test_HlslProgramInterfaces() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	const std::optional<idStr> reference = ReadDiskText( RepoPath( "neo/tests/d3d12_golden/renderProgInfo.txt" ) );
	if ( !library || !Check( reference.has_value(), "no neo/tests/d3d12_golden/renderProgInfo.txt" ) ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	const idStr text = WithoutCarriageReturns( *reference );
	int programs = 0;
	for ( int start = 0, newline; ( newline = text.Find( '\n', start ) ) >= 0; start = newline + 1 ) {
		const idStr line = text.Mid( start, newline - start );
		if ( line.IsEmpty() || line[0] == '#' ) {
			continue;
		}
		const idStr vertexName = InfoField( line, "vs" );
		const idStr fragmentName = InfoField( line, "fs" );
		programs++;
		const auto vertex = RepoStage( compiler, vertexName, shaderStageType_t::VERTEX );
		const auto fragment = ( fragmentName != "-" ) ? RepoStage( compiler, fragmentName, shaderStageType_t::FRAGMENT )
													  : std::expected<d3d12ShaderStage_t, idStr>( std::unexpected( idStr( "-" ) ) );
		if ( !vertex || ( !fragment && fragmentName != "-" ) ) {
			Check( false, va( "%s|%s: %s", vertexName.c_str(), fragmentName.c_str(), !vertex ? vertex.error().c_str() : fragment.error().c_str() ) );
			continue;
		}
		auto program = D3D12_LinkProgram( *vertex, fragment ? &*fragment : nullptr );
		if ( !Check( program.has_value(), va( "%s|%s: link: %s", vertexName.c_str(), fragmentName.c_str(), program ? "" : program.error().c_str() ) ) ) {
			continue;
		}
		const programInfo_t & info = program->info;
		const uint16 glAttribs = static_cast<uint16>( strtoul( InfoField( line, "attribMask" ), nullptr, 16 ) );
		const idStr d3d12 = va( "samplerMask=0x%04x cubeMask=0x%04x vsParms=%s fsParms=%s traces=%d", info.samplerMask, info.cubeMask,
			ParmList( vertex->info ).c_str(), fragment ? ParmList( fragment->info ).c_str() : "-", program->traces ? 1 : 0 );
		const idStr traces = InfoField( line, "traces" );
		const idStr held = va( "samplerMask=%s cubeMask=%s vsParms=%s fsParms=%s traces=%s", InfoField( line, "samplerMask" ).c_str(),
			InfoField( line, "cubeMask" ).c_str(), InfoField( line, "vsParms" ).c_str(),
			InfoField( line, "fsParms" ).c_str(), traces.IsEmpty() ? "0" : traces.c_str() );
		Check( d3d12 == held, va( "%s|%s: HLSL %s, the file %s", vertexName.c_str(), fragmentName.c_str(), d3d12.c_str(), held.c_str() ) );
		const std::optional<renderProgStage_t> row = R_FindRenderProg( fragmentName != "-" ? fragmentName.c_str() : vertexName.c_str() );
		Check( row && row->program->traces == program->traces, va( "%s: the table and the pixel stage agree on tracing", vertexName.c_str() ) );
		// GL listed the attributes its compiler kept; a program of our own is held to its exact set
		const bool exact = row && row->program->own;
		Check( exact ? info.attribMask == glAttribs : ( info.attribMask & glAttribs ) == glAttribs, va( "%s|%s: attribMask 0x%04x %s the file's 0x%04x", vertexName.c_str(), fragmentName.c_str(), info.attribMask, exact ? "is not" : "lacks some of", glAttribs ) );
	}
	printf( "  %d programs\n", programs );
	Check( programs == 44, va( "renderProgInfo.txt has %d programs, 44 expected", programs ) );
}

// The program table against base/shaders and the interface file: each program has its file with exactly the
// stages and the skinned variant the table lists, each file is a program, each builtin is made once, and every
// stage of the interface file is in the table.
void Test_HlslProgramTable() {
	const std::optional<renderProgStage_t> skinned = R_FindRenderProg( "GBUFFER_skinned.vfp" );
	Check( skinned && skinned->skinned && idStr::Cmp( skinned->program->name, "gbuffer" ) == 0, "a skinned name, case ignored" );
	Check( !R_FindRenderProg( "heatHaze_skinned.vfp" ) && !R_FindRenderProg( "interaction_skinned.vfp" ) && !R_FindRenderProg( "ambientLight.vfp" ),
		"names the table lacks" );

	std::array<int, static_cast<size_t>( renderProgBuiltin_t::COUNT )> builtins = {};
	for ( const renderProgDef_t & program : R_RenderProgs() ) {
		for ( const renderProgBuiltin_t builtin : { program.builtin, program.skinned } ) {
			if ( builtin != renderProgBuiltin_t::NONE ) {
				builtins[static_cast<size_t>( builtin )]++;
			}
		}
		const idStr stage = R_RenderProgStageName( program, false );
		const std::optional<renderProgStage_t> found = R_FindRenderProg( stage.c_str() );
		Check( found && found->program == &program && !found->skinned, va( "%s finds its row", stage.c_str() ) );
	}
	for ( size_t i = 0; i < builtins.size(); i++ ) {
		Check( builtins[i] == 1, va( "builtin %zu is made %d times", i, builtins[i] ) );
	}

	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( library ) {
		for ( const renderProgDef_t & program : R_RenderProgs() ) {
			idStr have;
			for ( const auto & [source, type] : HlslStages( *library, va( "%s.hlsl", program.name ) ) ) {
				have += va( "%s%s:%s", have.IsEmpty() ? "" : " ", source.name.c_str(), ( type == shaderStageType_t::VERTEX ) ? "VS" : "PS" );
			}
			idStr want = va( "%s:VS %s:PS", program.name, program.name );
			if ( program.skinned != renderProgBuiltin_t::NONE ) {
				want += va( " %s_skinned:VS", program.name );
			}
			// a fragment stage SKINNED does not change is the plain one
			const idStr skinnedFragment = va( " %s_skinned:PS", program.name );
			if ( program.skinned != renderProgBuiltin_t::NONE && have.Find( skinnedFragment ) >= 0 ) {
				want += skinnedFragment;
			}
			Check( have == want, va( "shaders/%s.hlsl has %s, the table %s", program.name, have.c_str(), want.c_str() ) );
		}
	}
	for ( const std::filesystem::directory_entry & entry : std::filesystem::directory_iterator( RepoPath( "base/shaders" ).c_str() ) ) {
		if ( entry.is_regular_file() && entry.path().extension() == ".hlsl" ) {
			const std::string stem = entry.path().stem().string();
			const std::optional<renderProgStage_t> found = R_FindRenderProg( stem );
			Check( found && !found->skinned, va( "shaders/%s.hlsl is no program of the table", stem.c_str() ) );
		}
	}

	const std::optional<idStr> reference = ReadDiskText( RepoPath( "neo/tests/d3d12_golden/renderProgInfo.txt" ) );
	if ( !Check( reference.has_value(), "no neo/tests/d3d12_golden/renderProgInfo.txt" ) ) {
		return;
	}
	const idStr text = WithoutCarriageReturns( *reference );
	int held = 0;
	std::set<std::string> heldRows;
	for ( int start = 0, newline; ( newline = text.Find( '\n', start ) ) >= 0; start = newline + 1 ) {
		const idStr line = text.Mid( start, newline - start );
		if ( line.IsEmpty() || line[0] == '#' ) {
			continue;
		}
		held++;
		const idStr vertex = InfoField( line, "vs" );
		const idStr fragment = InfoField( line, "fs" );
		Check( R_FindRenderProg( vertex.c_str() ).has_value(), va( "%s of the file is no vertex stage of the table", vertex.c_str() ) );
		Check( R_FindRenderProg( fragment.c_str() ).has_value(), va( "%s of the file is no fragment stage of the table", fragment.c_str() ) );
		if ( const std::optional<renderProgStage_t> row = R_FindRenderProg( vertex.c_str() ) ) {
			heldRows.insert( R_RenderProgStageName( *row->program, row->skinned ).c_str() );
		}
	}
	// a program of ours has no GL to be held to: its interface is reviewed in the file
	for ( const renderProgDef_t & program : R_RenderProgs() ) {
		for ( const bool skinned : { false, true } ) {
			if ( program.own && ( !skinned || program.skinned != renderProgBuiltin_t::NONE ) ) {
				const idStr stage = R_RenderProgStageName( program, skinned );
				Check( heldRows.contains( stage.c_str() ), va( "%s is ours and has no line in renderProgInfo.txt", stage.c_str() ) );
			}
		}
	}
	printf( "  %d programs in the table, the stages of the file's %d in it\n", static_cast<int>( R_RenderProgs().size() ), held );
}

// include/gbuffer.hlsli's flags of the id (GB4), above the record's bits
constexpr uint32 GBUFFER_ID_NO_REFLECT = 1u << 24;
constexpr uint32 GBUFFER_ID_FORWARD = 1u << 25;

// R21: a program draws from the GPU scene's tables when a stage reads the scene members of b3, the last five; the
// constants of include/sceneDraw.hlsli are the records' layout.
void Test_HlslSceneDraw() {
	d3d12DrawResources_t resources;
	const uint32 records[3] = { 7, 9, 11 };
	resources.SetScene( 3, 5, records );
	Check( d3d12DrawResources_t::COUNT == 31 && d3d12DrawResources_t::SCENE_SPACES == d3d12DrawResources_t::PRE_EXPOSURE + 1 && resources.indices[26] == 3
			&& resources.indices[27] == 5 && resources.indices[28] == 7 && resources.indices[29] == 9 && resources.indices[30] == 11,
		"b3: the tables and the draw's three records after preExposure" );
	static_assert( sizeof( drawCall_t::sceneRecord ) == 3 * sizeof( uint32 ) );

	// the id's bits are include/gbuffer.hlsli's, and the two flags stand clear of the record and of each other
	const std::optional<idStr> gbufferText = ReadDiskText( RepoPath( "base/shaders/include/gbuffer.hlsli" ) );
	const auto idConstant = [&]( const char * name, const char * value ) {
		const idStr key = va( "static const uint %s = %s", name, value );
		const int at = gbufferText ? gbufferText->Find( key.c_str() ) : -1;
		return ( at >= 0 ) ? static_cast<uint32>( atoi( gbufferText->c_str() + at + key.Length() ) ) : UINT32_MAX;
	};
	Check( idConstant( "GBUFFER_ID_RECORD_BITS", "" ) == gpuSceneDraw_t::ID_RECORD_BITS && 1u << idConstant( "GBUFFER_ID_FORWARD", "1u << " ) == GBUFFER_ID_FORWARD
			&& 1u << idConstant( "GBUFFER_ID_NO_REFLECT", "1u << " ) == GBUFFER_ID_NO_REFLECT && GBUFFER_ID_FORWARD == gpuSceneDraw_t::ID_FORWARD
			&& GBUFFER_ID_NO_REFLECT == 1u << gpuSceneDraw_t::ID_RECORD_BITS && idD3D12SceneTarget::GBUFFER_ID == 4
			&& d3d12TargetId_t::GBUFFER_FORMATS[idD3D12SceneTarget::GBUFFER_ID] == DXGI_FORMAT_R32_UINT,
		"gbuffer.hlsli's id: 24 bits of a record, then GBUFFER_ID_NO_REFLECT and gpuSceneDraw_t::ID_FORWARD, in GB4 of R32_UINT" );

	const std::optional<idStr> text = ReadDiskText( RepoPath( "base/shaders/include/sceneDraw.hlsli" ) );
	const auto constant = [&]( const char * name ) {
		const idStr key = va( "static const uint %s = ", name );
		const int at = text ? text->Find( key.c_str() ) : -1;
		return ( at >= 0 ) ? static_cast<size_t>( atoi( text->c_str() + at + key.Length() ) ) : SIZE_MAX;
	};
	Check( constant( "SCENE_SPACE_BYTES" ) == sizeof( gpuSceneSpace_t ) && offsetof( gpuSceneSpace_t, model ) == 64 && offsetof( gpuSceneSpace_t, prevMvp ) == 112
			&& offsetof( gpuSceneSpace_t, flags ) == 160,
		"sceneDraw.hlsli reads a gpuSceneSpace_t" );
	Check( constant( "SCENE_MATERIAL_BYTES" ) == sizeof( gpuSceneMaterial_t ) && constant( "SCENE_MATERIAL_BITS" ) == gpuSceneDraw_t::MATERIAL_BITS
			&& constant( "SCENE_MAT_TEXTURES" ) == offsetof( gpuSceneMaterial_t, textures ) && constant( "SCENE_MAT_SAMPLERS" ) == offsetof( gpuSceneMaterial_t, samplers )
			&& constant( "SCENE_MAT_COLORS" ) == offsetof( gpuSceneMaterial_t, colors ) && constant( "SCENE_MAT_MATRICES" ) == offsetof( gpuSceneMaterial_t, matrices )
			&& constant( "SCENE_MAT_ALPHA" ) == offsetof( gpuSceneMaterial_t, alphaTest ) && offsetof( gpuSceneMaterial_t, parallaxScale ) == 8,
		"and a gpuSceneMaterial_t" );
	Check( constant( "SCENE_TEX_DIFFUSE" ) == static_cast<size_t>( gpuSceneTexture_t::DIFFUSE ) && constant( "SCENE_TEX_BUMP" ) == static_cast<size_t>( gpuSceneTexture_t::BUMP )
			&& constant( "SCENE_TEX_SPECULAR" ) == static_cast<size_t>( gpuSceneTexture_t::SPECULAR ) && constant( "SCENE_TEX_ALPHA" ) == static_cast<size_t>( gpuSceneTexture_t::ALPHA )
			&& constant( "SCENE_TEX_ROUGHNESS" ) == GPU_SCENE_ROUGHNESS && constant( "SCENE_TEX_METALNESS" ) == GPU_SCENE_METALNESS
			&& constant( "SCENE_TEX_OCCLUSION" ) == GPU_SCENE_OCCLUSION && constant( "SCENE_TEX_HEIGHT" ) == GPU_SCENE_HEIGHT,
		"with its textures in their order" );

	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	idD3D12HlslCompiler compiler( *library, RepoReader(), false );
	struct row_t {
		const char * name;
		bool records;
		uint16 samplerMask;
	};
	for ( const row_t & row : { row_t{ "gbuffer_scene", true, 0 }, row_t{ "gbuffer_scene_skinned", true, 0 }, row_t{ "gbuffer", false, 0x07 },
			  row_t{ "gbuffer_pbr_skinned", false, 0x7F } } ) {
		const auto vertex = RepoStage( compiler, row.name, shaderStageType_t::VERTEX );
		const auto fragment = RepoStage( compiler, row.name, shaderStageType_t::FRAGMENT );
		if ( !Check( vertex && fragment, va( "%s builds", row.name ) ) ) {
			continue;
		}
		const auto program = D3D12_LinkProgram( *vertex, &*fragment );
		if ( !Check( program.has_value(), va( "%s links", row.name ) ) ) {
			continue;
		}
		Check( vertex->reflection.sceneRecords == row.records && fragment->reflection.sceneRecords == row.records && program->sceneRecords == row.records,
			va( "%s: the vertex stage %s the records, the pixel stage %s", row.name, vertex->reflection.sceneRecords ? "reads" : "does not read",
				fragment->reflection.sceneRecords ? "does" : "does not" ) );
		Check( program->info.samplerMask == row.samplerMask && program->info.cubeMask == 0 && !program->traces,
			va( "%s: samples %04x (not %04x)", row.name, program->info.samplerMask, row.samplerMask ) );
	}
}

[[nodiscard]] bool SameStageInfo( const shaderStageInfo_t & a, const shaderStageInfo_t & b ) {
	return a.numParms == b.numParms && memcmp( a.parms, b.parms, static_cast<size_t>( a.numParms ) ) == 0;
}

// BuildAll is Build one stage after another: every stage of base/shaders gives the same DXIL, parms and
// masks on all threads as on one; a text asked twice is one DXC run, and a broken stage fails alone.
void Test_HlslBuildAll() {
	const std::unique_ptr<idD3D12Library> library = LoadLibraries();
	if ( !library ) {
		return;
	}
	std::vector<d3d12HlslEntry_t> entries;
	for ( const std::filesystem::directory_entry & entry : std::filesystem::directory_iterator( RepoPath( "base/shaders" ).c_str() ) ) {
		if ( entry.is_regular_file() && entry.path().extension() == ".hlsl" ) {
			std::ranges::move( HlslStages( *library, entry.path().filename().string().c_str() ), std::back_inserter( entries ) );
		}
	}
	if ( !Check( entries.size() > 2, "the stages of base/shaders" ) ) {
		return;
	}
	d3d12HlslSource_t broken;
	broken.name = "test_broken";
	broken.path = "shaders/test_broken.hlsl";
	broken.text = "float4 PSMain() : SV_Target { return undefinedName; }\n";
	std::vector<d3d12HlslRequest_t> requests;
	for ( const d3d12HlslEntry_t & entry : entries ) {
		requests.push_back( { &entry.source, entry.stage, D3D12_ProgramParms( entry.source.name ) } );
	}
	const size_t brokenIndex = requests.size() / 2;
	requests.insert( requests.begin() + static_cast<std::ptrdiff_t>( brokenIndex ), { &broken, shaderStageType_t::FRAGMENT } );
	requests.push_back( requests.front() );

	idD3D12HlslCompiler parallel( *library, RepoReader(), false );
	const std::vector<d3d12HlslResult_t> all = parallel.BuildAll( requests );
	idD3D12HlslCompiler serial( *library, RepoReader(), false, 1 );
	Check( all.size() == requests.size(), "a result per request" );
	for ( size_t i = 0; i < requests.size() && i < all.size(); i++ ) {
		const char * name = requests[i].source->name.c_str();
		if ( i == brokenIndex ) {
			Check( !all[i] && all[i].error().Find( "undefinedName" ) >= 0, "the broken stage fails with DXC's error" );
			continue;
		}
		const d3d12HlslResult_t one = serial.Build( *requests[i].source, requests[i].stage, requests[i].parms );
		if ( !Check( all[i].has_value() && one.has_value(), va( "%s: %s", name, !all[i] ? all[i].error().c_str() : !one ? one.error().c_str()
																														: "" ) ) ) {
			continue;
		}
		Check( all[i]->code == one->code, va( "%s: the same DXIL", name ) );
		Check( SameStageInfo( all[i]->info, one->info ), va( "%s: the same parms", name ) );
		Check( all[i]->reflection.samplerMask == one->reflection.samplerMask && all[i]->reflection.attribMask == one->reflection.attribMask
				&& all[i]->reflection.outputs.size() == one->reflection.outputs.size(),
			va( "%s: the same reflection", name ) );
	}
	Check( parallel.Compiled() < serial.Compiled(), va( "one DXC run per distinct text: %d runs for %d stages", parallel.Compiled(), serial.Compiled() ) );
	printf( "  %zu stages: %d DXC runs in %.0f ms, one after another %d in %.0f ms\n", requests.size(), parallel.Compiled(), parallel.Milliseconds(),
		serial.Compiled(), serial.Milliseconds() );
}

// Prebuild compiles every stage of the program table; CreateStage then takes it without DXC, with the parms
// a library without Prebuild gets, and compiles a stage asked for again.
void PrebuiltStages( idTestGpu & gpu ) {
	idD3D12HlslCompiler prebuiltCompiler( gpu.library, RepoReader(), false );
	idD3D12HlslCompiler plainCompiler( gpu.library, RepoReader(), false );
	idD3D12ShaderLibrary prebuilt( prebuiltCompiler, gpu.graveyard );
	idD3D12ShaderLibrary plain( plainCompiler, gpu.graveyard );
	prebuilt.Prebuild();
	const int runs = prebuiltCompiler.Compiled();
	int numStages = 0;
	for ( const renderProgDef_t & program : R_RenderProgs() ) {
		for ( const bool skinned : { false, true } ) {
			if ( skinned && program.skinned == renderProgBuiltin_t::NONE ) {
				continue;
			}
			const idStr name = R_RenderProgStageName( program, skinned );
			for ( const shaderStageType_t type : { shaderStageType_t::VERTEX, shaderStageType_t::FRAGMENT } ) {
				numStages++;
				shaderStageInfo_t a = {}, b = {};
				const shaderHandle_t ha = prebuilt.CreateStage( type, name.c_str(), a );
				const shaderHandle_t hb = plain.CreateStage( type, name.c_str(), b );
				Check( ha != shaderHandle_t::NONE && hb != shaderHandle_t::NONE && SameStageInfo( a, b ), va( "%s %d: the parms", name.c_str(), static_cast<int>( type ) ) );
			}
		}
	}
	Check( prebuiltCompiler.Compiled() == runs, va( "%d stages without DXC after Prebuild: %d runs more", numStages, prebuiltCompiler.Compiled() - runs ) );
	Check( runs <= plainCompiler.Compiled(), va( "Prebuild: %d DXC runs, one stage at a time %d", runs, plainCompiler.Compiled() ) );
	shaderStageInfo_t again = {};
	Check( prebuilt.CreateStage( shaderStageType_t::VERTEX, "interaction.vfp", again ) != shaderHandle_t::NONE && again.numParms > 0
			&& prebuiltCompiler.Compiled() == runs + 1,
		"a stage asked for again is compiled" );
	printf( "  %d stages, %d DXC runs in %.0f ms; one at a time %d in %.0f ms\n", numStages, runs, prebuiltCompiler.Milliseconds(),
		plainCompiler.Compiled(), plainCompiler.Milliseconds() );
	prebuilt.Prebuild();
	prebuilt.DropPrebuilt();
	const int dropped = prebuiltCompiler.Compiled();
	shaderStageInfo_t late = {};
	Check( prebuilt.CreateStage( shaderStageType_t::VERTEX, "heatHaze.vfp", late ) != shaderHandle_t::NONE && prebuiltCompiler.Compiled() == dropped + 1,
		"after DropPrebuilt a stage is built again" );
	prebuilt.DestroyAll();
	plain.DestroyAll();
}

// A sampler slot lives while something holds it; the last Release buries it, and only the GPU passing the open
// list's fence lets another sampler have it. Many more samplers than slots, each held a while, fit.
void Test_WarpSamplerSlots() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	{
		idD3D12SamplerHeap heap( gpu->device, gpu->graveyard );
		const auto Packed = []( int i ) {
			return D3D12_PackSampler( { samplerFilter_t::LINEAR, samplerAddress_t::REPEAT, 1.0f, static_cast<float>( i ) / 256.0f } );
		};
		const uint32 slot = heap.Acquire( Packed( 1 ) );
		Check( heap.Acquire( Packed( 1 ) ) == slot && heap.Used() == 2, "the same sampler, the same slot" );
		heap.Release( slot );
		Check( heap.Used() == 2 && heap.Acquire( Packed( 1 ) ) == slot, "held once more, the slot stays" );
		heap.Release( slot );
		heap.Release( slot );
		Check( heap.Used() == 1 && heap.Acquire( Packed( 2 ) ) != slot, "released, it waits in the graveyard" );
		gpu->WaitIdle();
		gpu->graveyard.Collect();
		const uint32 reused = heap.Acquire( Packed( 3 ) );
		Check( reused == slot, va( "after the GPU, another sampler gets it: %u, not %u", reused, slot ) );

		// TAAU's LOD bias: a sampler with mips has a twin with the bias added, held while it is held
		const uint64 mipped = D3D12_PackSampler( { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::REPEAT, 4.0f, 0.5f } );
		const uint32 base = heap.Acquire( mipped );
		const int held = heap.Used();
		const uint32 biased = heap.Biased( base, -1.0f );
		samplerDesc_t wanted = D3D12_UnpackSampler( mipped );
		wanted.lodBias = -0.5f;
		Check( biased != base && heap.Biased( base, -1.0f ) == biased && heap.Used() == held + 1 && heap.Acquire( D3D12_PackSampler( wanted ) ) == biased,
			"a biased twin is made once, of the bias added" );
		heap.Release( biased );
		Check( heap.Biased( reused, -1.0f ) == reused && heap.Biased( base, 0.0f ) == base, "a sampler without mips, or no bias, is its own" );
		heap.Release( base );
		Check( heap.Used() == held - 1, "the twin goes with its sampler" );

		int most = 0;
		for ( int i = 0; i < 3 * static_cast<int>( idD3D12SamplerHeap::SIZE ); i++ ) {
			heap.Release( heap.Acquire( Packed( 100 + i ) ) );
			most = Max( most, heap.Used() );
			if ( i % 500 == 499 ) {
				gpu->WaitIdle();
			}
		}
		Check( most <= 4, va( "%d samplers, at most %d held at once", 3 * static_cast<int>( idD3D12SamplerHeap::SIZE ), most ) );
		gpu->WaitIdle();
		gpu->graveyard.Collect();
	}
	CheckNoLayerErrors( *gpu );
}

// ---- pipeline state: pipelineKey_t → the PSO description ---------------------------------------------------

constexpr uint16 GUI_ATTRIBS = ( 1 << PC_ATTRIB_INDEX_VERTEX ) | ( 1 << PC_ATTRIB_INDEX_ST ) | ( 1 << PC_ATTRIB_INDEX_COLOR );
constexpr d3d12DepthBias_t TEST_BIAS = { -100, -2.0f };

[[nodiscard]] pipelineKey_t Key( uint64 stateBits, int raster = 0, int layout = LAYOUT_DRAW_VERT ) {
	pipelineKey_t key = {};
	key.stateBits = stateBits;
	key.raster = static_cast<uint8>( raster );
	key.layout = static_cast<uint8>( layout );
	return key;
}

[[nodiscard]] pipelineKey_t TargetKey( d3d12TargetId_t target, uint64 stateBits = 0, int raster = 0 ) {
	pipelineKey_t key = Key( stateBits, raster );
	key.target = target.value;
	return key;
}

[[nodiscard]] d3d12PipelineDesc_t Desc( const pipelineKey_t & key, uint16 attribs = GUI_ATTRIBS, bool depthBounds = false ) {
	return D3D12_PipelineDescFor( D3D12_NormalizeKey( key ), attribs, TEST_BIAS, depthBounds );
}

// Every field of a description, so equal strings are equal PSOs.
[[nodiscard]] std::string DescBytes( const d3d12PipelineDesc_t & desc ) {
	std::string out;
	const auto put = [&out]( const auto value ) { out.append( reinterpret_cast<const char *>( &value ), sizeof( value ) ); };
	put( desc.blend.AlphaToCoverageEnable );
	put( desc.blend.IndependentBlendEnable );
	for ( const D3D12_RENDER_TARGET_BLEND_DESC & target : desc.blend.RenderTarget ) {
		put( target.BlendEnable );
		put( target.LogicOpEnable );
		put( target.SrcBlend );
		put( target.DestBlend );
		put( target.BlendOp );
		put( target.SrcBlendAlpha );
		put( target.DestBlendAlpha );
		put( target.BlendOpAlpha );
		put( target.LogicOp );
		put( target.RenderTargetWriteMask );
	}
	const D3D12_RASTERIZER_DESC & raster = desc.raster;
	put( raster.FillMode );
	put( raster.CullMode );
	put( raster.FrontCounterClockwise );
	put( raster.DepthBias );
	put( raster.DepthBiasClamp );
	put( raster.SlopeScaledDepthBias );
	put( raster.DepthClipEnable );
	put( raster.MultisampleEnable );
	put( raster.AntialiasedLineEnable );
	put( raster.ForcedSampleCount );
	put( raster.ConservativeRaster );
	const D3D12_DEPTH_STENCIL_DESC1 & depth = desc.depthStencil;
	put( depth.DepthEnable );
	put( depth.DepthWriteMask );
	put( depth.DepthFunc );
	put( depth.StencilEnable );
	put( depth.StencilReadMask );
	put( depth.StencilWriteMask );
	for ( const D3D12_DEPTH_STENCILOP_DESC & face : { depth.FrontFace, depth.BackFace } ) {
		put( face.StencilFailOp );
		put( face.StencilDepthFailOp );
		put( face.StencilPassOp );
		put( face.StencilFunc );
	}
	put( depth.DepthBoundsTestEnable );
	put( desc.topology );
	put( desc.numTargets );
	for ( uint32 i = 0; i < desc.numTargets; i++ ) {
		put( desc.colorFormats[i] );
	}
	put( desc.numInputs );
	put( desc.defaultAttribs );
	for ( uint32 i = 0; i < desc.numInputs; i++ ) {
		const D3D12_INPUT_ELEMENT_DESC & input = desc.inputs[i];
		out += input.SemanticName;
		put( input.SemanticIndex );
		put( input.Format );
		put( input.InputSlot );
		put( input.AlignedByteOffset );
		put( input.InputSlotClass );
		put( input.InstanceDataStepRate );
	}
	return out;
}

void Test_PipelineBlend() {
	for ( uint64 src = 0; src < 8; src++ ) {
		for ( uint64 dst = 0; dst < 8; dst++ ) {
			const D3D12_RENDER_TARGET_BLEND_DESC target = Desc( Key( src | ( dst << 3 ) ) ).blend.RenderTarget[0];
			const bool colorFactor = target.SrcBlendAlpha == D3D12_BLEND_SRC_COLOR || target.SrcBlendAlpha == D3D12_BLEND_INV_SRC_COLOR
				|| target.SrcBlendAlpha == D3D12_BLEND_DEST_COLOR || target.SrcBlendAlpha == D3D12_BLEND_INV_DEST_COLOR
				|| target.DestBlendAlpha == D3D12_BLEND_SRC_COLOR || target.DestBlendAlpha == D3D12_BLEND_INV_SRC_COLOR
				|| target.DestBlendAlpha == D3D12_BLEND_DEST_COLOR || target.DestBlendAlpha == D3D12_BLEND_INV_DEST_COLOR;
			Check( !colorFactor, va( "src %llu dst %llu: a *_COLOR alpha factor", src, dst ) );
			Check( ( target.BlendEnable != FALSE ) == ( src != 0 || dst != 0 ), va( "src %llu dst %llu: blending on unless ONE, ZERO", src, dst ) );
			Check( target.BlendOp == D3D12_BLEND_OP_ADD && target.BlendOpAlpha == D3D12_BLEND_OP_ADD && !target.LogicOpEnable, "ADD, no logic op" );
		}
	}
	const D3D12_RENDER_TARGET_BLEND_DESC modulate = Desc( Key( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO ) ).blend.RenderTarget[0];
	Check( modulate.SrcBlend == D3D12_BLEND_DEST_COLOR && modulate.SrcBlendAlpha == D3D12_BLEND_DEST_ALPHA && modulate.DestBlend == D3D12_BLEND_ZERO
			&& modulate.DestBlendAlpha == D3D12_BLEND_ZERO,
		"DST_COLOR, ZERO: DEST_ALPHA for alpha" );
	const D3D12_RENDER_TARGET_BLEND_DESC inverse = Desc( Key( GLS_SRCBLEND_ONE_MINUS_DST_COLOR | GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) ).blend.RenderTarget[0];
	Check( inverse.SrcBlend == D3D12_BLEND_INV_DEST_COLOR && inverse.SrcBlendAlpha == D3D12_BLEND_INV_DEST_ALPHA
			&& inverse.DestBlend == D3D12_BLEND_INV_SRC_COLOR && inverse.DestBlendAlpha == D3D12_BLEND_INV_SRC_ALPHA,
		"the inverse colour factors" );
	const D3D12_RENDER_TARGET_BLEND_DESC color = Desc( Key( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_SRC_COLOR ) ).blend.RenderTarget[0];
	Check( color.SrcBlend == D3D12_BLEND_ZERO && color.DestBlend == D3D12_BLEND_SRC_COLOR && color.DestBlendAlpha == D3D12_BLEND_SRC_ALPHA, "SRC_COLOR" );
	const D3D12_RENDER_TARGET_BLEND_DESC alpha = Desc( Key( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) ).blend.RenderTarget[0];
	Check( alpha.BlendEnable && alpha.SrcBlend == D3D12_BLEND_SRC_ALPHA && alpha.SrcBlendAlpha == D3D12_BLEND_SRC_ALPHA
			&& alpha.DestBlend == D3D12_BLEND_INV_SRC_ALPHA && alpha.DestBlendAlpha == D3D12_BLEND_INV_SRC_ALPHA,
		"the GUI's alpha blend" );
	const D3D12_RENDER_TARGET_BLEND_DESC opaque = Desc( Key( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO ) ).blend.RenderTarget[0];
	Check( !opaque.BlendEnable && opaque.SrcBlend == D3D12_BLEND_ONE && opaque.DestBlend == D3D12_BLEND_ZERO, "ONE, ZERO: off, as GL disables GL_BLEND" );

	struct mask_t {
		uint64 bits;
		UINT8 writeMask;
	};
	const mask_t masks[] = {
		{ 0, D3D12_COLOR_WRITE_ENABLE_ALL },
		{ GLS_COLORMASK, D3D12_COLOR_WRITE_ENABLE_ALPHA },
		{ GLS_ALPHAMASK, D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE },
		{ GLS_REDMASK | GLS_BLUEMASK, D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_ALPHA },
		{ GLS_COLORMASK | GLS_ALPHAMASK, 0 },
	};
	for ( const mask_t & mask : masks ) {
		const D3D12_BLEND_DESC blend = Desc( Key( mask.bits ) ).blend;
		Check( blend.RenderTarget[0].RenderTargetWriteMask == mask.writeMask, va( "mask bits 0x%llx: write mask 0x%x", mask.bits, blend.RenderTarget[0].RenderTargetWriteMask ) );
		Check( !blend.IndependentBlendEnable && !blend.AlphaToCoverageEnable, "one blend for every target, no alpha to coverage" );
	}
}

void Test_PipelineDepth() {
	struct row_t {
		uint64 bits;
		int raster;
		D3D12_COMPARISON_FUNC func;
	};
	const row_t rows[] = {
		{ GLS_DEPTHFUNC_LESS, 0, D3D12_COMPARISON_FUNC_LESS_EQUAL },
		{ GLS_DEPTHFUNC_ALWAYS, 0, D3D12_COMPARISON_FUNC_ALWAYS },
		{ GLS_DEPTHFUNC_GREATER, 0, D3D12_COMPARISON_FUNC_GREATER_EQUAL },
		{ GLS_DEPTHFUNC_EQUAL, 0, D3D12_COMPARISON_FUNC_EQUAL },
		{ GLS_DEPTHFUNC_LESS, D3D12_KEY_STRICT_DEPTH, D3D12_COMPARISON_FUNC_LESS },
		{ GLS_DEPTHFUNC_EQUAL, D3D12_KEY_STRICT_DEPTH, D3D12_COMPARISON_FUNC_LESS }, // GL_LESS from SetDefaultState until a State changes it
	};
	for ( const row_t & row : rows ) {
		for ( const uint64 depthMask : { uint64( 0 ), GLS_DEPTHMASK } ) {
			const D3D12_DEPTH_STENCIL_DESC1 depth = Desc( Key( row.bits | depthMask, row.raster ) ).depthStencil;
			Check( depth.DepthEnable && depth.DepthFunc == row.func, va( "depth bits 0x%llx, raster 0x%x: func %d", row.bits, row.raster, depth.DepthFunc ) );
			Check( depth.DepthWriteMask == ( depthMask != 0 ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL ), "GLS_DEPTHMASK stops writes only" );
		}
	}
	Check( D3D12_NormalizeKey( Key( GLS_DEPTHFUNC_EQUAL, D3D12_KEY_STRICT_DEPTH ) ) == D3D12_NormalizeKey( Key( 0, D3D12_KEY_STRICT_DEPTH ) ),
		"under the strict bit the depth function bits do not count" );
	Check( Desc( Key( 0 ), GUI_ATTRIBS, true ).depthStencil.DepthBoundsTestEnable && !Desc( Key( 0 ) ).depthStencil.DepthBoundsTestEnable,
		"depth bounds in every PSO when the device has them" );
}

void Test_PipelineStencil() {
	const D3D12_DEPTH_STENCIL_DESC1 off = Desc( Key( GLS_STENCIL_MAKE_MASK( 0x0F ) | GLS_STENCIL_MAKE_REF( 5 ) ) ).depthStencil;
	Check( !off.StencilEnable, "no function and no front ops: no stencil test" );
	Check( D3D12_NormalizeKey( Key( GLS_STENCIL_MAKE_MASK( 0x0F ) | GLS_SEPARATE_STENCIL ) ) == D3D12_NormalizeKey( Key( 0 ) ),
		"with the test off the mask and the back ops do not count" );
	// GL's backend read the front ops only: back ops alone left its test off
	const D3D12_DEPTH_STENCIL_DESC1 backOnly = Desc( Key( GLS_SEPARATE_STENCIL | GLS_BackStencilOps( GLS_STENCIL_OP_PASS_INCR ) ) ).depthStencil;
	Check( !backOnly.StencilEnable, "back ops alone: no stencil test, as in GL" );

	const D3D12_DEPTH_STENCIL_DESC1 swf = Desc( Key( GLS_STENCIL_FUNC_EQUAL | GLS_STENCIL_MAKE_REF( 129 ) | GLS_STENCIL_MAKE_MASK( 255 ) ) ).depthStencil;
	Check( swf.StencilEnable && swf.StencilReadMask == 255 && swf.StencilWriteMask == 255 && swf.FrontFace.StencilFunc == D3D12_COMPARISON_FUNC_EQUAL
			&& swf.FrontFace.StencilPassOp == D3D12_STENCIL_OP_KEEP && swf.BackFace.StencilFunc == D3D12_COMPARISON_FUNC_EQUAL,
		"a function alone turns the test on" );
	const D3D12_DEPTH_STENCIL_DESC1 incr = Desc( Key( GLS_STENCIL_OP_PASS_INCR ) ).depthStencil;
	Check( incr.StencilEnable && incr.FrontFace.StencilFunc == D3D12_COMPARISON_FUNC_ALWAYS && incr.FrontFace.StencilPassOp == D3D12_STENCIL_OP_INCR_SAT
			&& incr.BackFace.StencilPassOp == D3D12_STENCIL_OP_INCR_SAT,
		"front ops alone turn the test on; GL's INCR saturates" );
	const D3D12_DEPTH_STENCILOP_DESC wrap = Desc( Key( GLS_STENCIL_OP_FAIL_INCR_WRAP | GLS_STENCIL_OP_ZFAIL_DECR_WRAP | GLS_STENCIL_OP_PASS_DECR ) ).depthStencil.FrontFace;
	Check( wrap.StencilFailOp == D3D12_STENCIL_OP_INCR && wrap.StencilDepthFailOp == D3D12_STENCIL_OP_DECR && wrap.StencilPassOp == D3D12_STENCIL_OP_DECR_SAT,
		"INCR_WRAP, DECR_WRAP, DECR: INCR, DECR, DECR_SAT" );
	const D3D12_DEPTH_STENCILOP_DESC others = Desc( Key( GLS_STENCIL_OP_FAIL_ZERO | GLS_STENCIL_OP_ZFAIL_REPLACE | GLS_STENCIL_OP_PASS_INVERT ) ).depthStencil.FrontFace;
	Check( others.StencilFailOp == D3D12_STENCIL_OP_ZERO && others.StencilDepthFailOp == D3D12_STENCIL_OP_REPLACE && others.StencilPassOp == D3D12_STENCIL_OP_INVERT,
		"ZERO, REPLACE, INVERT" );
	const D3D12_COMPARISON_FUNC funcs[8] = { D3D12_COMPARISON_FUNC_ALWAYS, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_LESS_EQUAL,
		D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_EQUAL, D3D12_COMPARISON_FUNC_NOT_EQUAL,
		D3D12_COMPARISON_FUNC_NEVER };
	for ( uint64 func = 1; func < 8; func++ ) {
		const D3D12_DEPTH_STENCIL_DESC1 depth = Desc( Key( ( func << 36 ) | GLS_STENCIL_MAKE_MASK( 0x3C ) ) ).depthStencil;
		Check( depth.FrontFace.StencilFunc == funcs[func] && depth.BackFace.StencilFunc == funcs[func] && depth.StencilReadMask == 0x3C,
			va( "stencil func %llu", func ) );
	}

	struct separate_t {
		const char * name;
		uint64 bits;
		D3D12_STENCIL_OP front[3];
		D3D12_STENCIL_OP back[3];
	};
	const separate_t separates[] = {
		{ "pass", GLS_SEPARATE_STENCIL | GLS_STENCIL_OP_PASS_INCR | GLS_BackStencilOps( GLS_STENCIL_OP_PASS_DECR ),
			{ D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_INCR_SAT }, { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_DECR_SAT } },
		{ "depth fail", GLS_SEPARATE_STENCIL | GLS_STENCIL_OP_ZFAIL_DECR | GLS_STENCIL_OP_PASS_DECR | GLS_BackStencilOps( GLS_STENCIL_OP_ZFAIL_INCR | GLS_STENCIL_OP_PASS_INCR ),
			{ D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_DECR_SAT }, { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_INCR_SAT } },
		{ "replace", GLS_SEPARATE_STENCIL | GLS_STENCIL_OP_ZFAIL_REPLACE | GLS_STENCIL_OP_PASS_ZERO | GLS_BackStencilOps( GLS_STENCIL_OP_ZFAIL_ZERO | GLS_STENCIL_OP_PASS_REPLACE ),
			{ D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_ZERO }, { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE } },
	};
	for ( const separate_t & row : separates ) {
		const D3D12_DEPTH_STENCIL_DESC1 depth = Desc( Key( row.bits | GLS_STENCIL_FUNC_ALWAYS | GLS_STENCIL_MAKE_MASK( 255 ) ) ).depthStencil;
		const D3D12_DEPTH_STENCILOP_DESC & front = depth.FrontFace;
		const D3D12_DEPTH_STENCILOP_DESC & back = depth.BackFace;
		Check( depth.StencilEnable && front.StencilFailOp == row.front[0] && front.StencilDepthFailOp == row.front[1] && front.StencilPassOp == row.front[2],
			va( "%s: front", row.name ) );
		Check( back.StencilFailOp == row.back[0] && back.StencilDepthFailOp == row.back[1] && back.StencilPassOp == row.back[2], va( "%s: back", row.name ) );
	}
	const uint64 front = GLS_STENCIL_OP_ZFAIL_INCR | GLS_STENCIL_OP_PASS_ZERO;
	Check( D3D12_NormalizeKey( Key( front | GLS_BackStencilOps( GLS_STENCIL_OP_PASS_DECR ) ) ) == D3D12_NormalizeKey( Key( front ) ),
		"without SEPARATE_STENCIL the back ops do not count" );
	Check( D3D12_NormalizeKey( Key( front | GLS_SEPARATE_STENCIL | GLS_BackStencilOps( front ) ) ) == D3D12_NormalizeKey( Key( front ) ),
		"separate ops equal to the front ones are no separate ops" );
	Check( D3D12_NormalizeKey( Key( GLS_STENCIL_FUNC_LESS | GLS_STENCIL_MAKE_REF( 1 ) ) ) == D3D12_NormalizeKey( Key( GLS_STENCIL_FUNC_LESS | GLS_STENCIL_MAKE_REF( 200 ) ) ),
		"the reference is dynamic" );

	// R13: TAA's responsive mask changes no depth state; a stencil test of the draw's own wins
	const D3D12_DEPTH_STENCIL_DESC1 marked = Desc( Key( GLS_TAA_RESPONSIVE | GLS_DEPTHFUNC_LESS | GLS_DEPTHMASK ) ).depthStencil;
	const D3D12_DEPTH_STENCIL_DESC1 unmarked = Desc( Key( GLS_DEPTHFUNC_LESS | GLS_DEPTHMASK ) ).depthStencil;
	const auto marks = []( const D3D12_DEPTH_STENCILOP_DESC & face ) {
		return face.StencilFunc == D3D12_COMPARISON_FUNC_ALWAYS && face.StencilFailOp == D3D12_STENCIL_OP_KEEP
			&& face.StencilDepthFailOp == D3D12_STENCIL_OP_KEEP && face.StencilPassOp == D3D12_STENCIL_OP_REPLACE;
	};
	Check( marked.StencilEnable && marked.StencilWriteMask == D3D12_TAA_RESPONSIVE_STENCIL && marks( marked.FrontFace ) && marks( marked.BackFace ),
		"TAA_RESPONSIVE replaces its bit alone where the depth test passes" );
	Check( marked.DepthEnable == unmarked.DepthEnable && marked.DepthFunc == unmarked.DepthFunc && marked.DepthWriteMask == unmarked.DepthWriteMask
			&& !unmarked.StencilEnable,
		"TAA_RESPONSIVE keeps the depth state" );
	const uint64 own = GLS_STENCIL_FUNC_EQUAL | GLS_STENCIL_MAKE_REF( 128 ) | GLS_STENCIL_MAKE_MASK( 255 );
	Check( D3D12_NormalizeKey( Key( own | GLS_TAA_RESPONSIVE ) ) == D3D12_NormalizeKey( Key( own ) ), "under a stencil test of its own TAA_RESPONSIVE is nothing" );
}

void Test_PipelineRaster() {
	Check( R_PipelineCull( CT_FRONT_SIDED, true, false ) == 1 && R_PipelineCull( CT_BACK_SIDED, true, false ) == 2, "front-sided culls GL_FRONT, back-sided GL_BACK" );
	Check( R_PipelineCull( CT_FRONT_SIDED, true, true ) == 2 && R_PipelineCull( CT_BACK_SIDED, true, true ) == 1, "a mirror swaps them" );
	Check( R_PipelineCull( CT_TWO_SIDED, true, false ) == 0 && R_PipelineCull( CT_FRONT_SIDED, false, true ) == 0, "two-sided, or culling still off" );
	const D3D12_CULL_MODE modes[3] = { D3D12_CULL_MODE_NONE, D3D12_CULL_MODE_FRONT, D3D12_CULL_MODE_BACK };
	for ( int cull = 0; cull < 3; cull++ ) {
		const D3D12_RASTERIZER_DESC raster = Desc( Key( 0, cull ) ).raster;
		Check( raster.CullMode == modes[cull] && !raster.FrontCounterClockwise, va( "raster cull %d: CullMode %d, clockwise front faces", cull, raster.CullMode ) );
		Check( Desc( Key( 0, cull | D3D12_KEY_LINES ) ).raster.CullMode == D3D12_CULL_MODE_NONE, "lines are not culled" );
	}
	Check( D3D12_NormalizeKey( Key( 0, 1 | D3D12_KEY_LINES ) ) == D3D12_NormalizeKey( Key( 0, D3D12_KEY_LINES ) ), "a line key has no cull" );

	const d3d12PipelineDesc_t wire = Desc( Key( GLS_POLYMODE_LINE ) );
	Check( wire.raster.FillMode == D3D12_FILL_MODE_WIREFRAME && wire.topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, "POLYMODE_LINE: wireframe triangles" );
	const d3d12PipelineDesc_t lines = Desc( Key( GLS_POLYMODE_LINE, D3D12_KEY_LINES ) );
	Check( lines.raster.FillMode == D3D12_FILL_MODE_SOLID && lines.topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE, "lines: LINE topology" );

	pipelineKey_t biased = Key( GLS_POLYGON_OFFSET );
	biased.depthBias = 1;
	const D3D12_RASTERIZER_DESC offset = Desc( biased ).raster;
	Check( offset.DepthBias == TEST_BIAS.bias && offset.SlopeScaledDepthBias == TEST_BIAS.slope && offset.DepthBiasClamp == 0.0f, "the slot's bias" );
	Check( Desc( Key( GLS_POLYGON_OFFSET ) ).raster.DepthBias == 0, "slot 0: no bias, whatever the GLS bit" );
	biased.raster = D3D12_KEY_LINES;
	Check( D3D12_NormalizeKey( biased ).depthBias == 0 && Desc( biased ).raster.DepthBias == 0 && Desc( biased ).raster.SlopeScaledDepthBias == 0.0f,
		"no depth bias on lines: GL offsets polygons only" );
	Check( D3D12_DepthBiasFor( -2.0f, -100.4f ) == d3d12DepthBias_t{ -100, -2.0f } && D3D12_DepthBiasFor( 1.5f, 2.5f ).bias == 3, "units round to an INT" );

	const d3d12PipelineDesc_t plain = Desc( TargetKey( d3d12TargetId_t::Of( false ) ) );
	Check( plain.numTargets == 1 && plain.colorFormats[0] == DXGI_FORMAT_R8G8B8A8_UNORM, "target 0: UNORM" );
	const d3d12PipelineDesc_t srgb = Desc( TargetKey( d3d12TargetId_t::Of( true ) ) );
	Check( srgb.numTargets == 1 && srgb.colorFormats[0] == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "the target id: the sRGB view" );
	const d3d12PipelineDesc_t gbuffer = Desc( TargetKey( d3d12TargetId_t::GBuffer() ) );
	Check( gbuffer.numTargets == 6 && gbuffer.colorFormats[0] == DXGI_FORMAT_R16G16_SNORM && gbuffer.colorFormats[1] == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
			&& gbuffer.colorFormats[2] == DXGI_FORMAT_R16G16_FLOAT && gbuffer.colorFormats[3] == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
			&& gbuffer.colorFormats[4] == DXGI_FORMAT_R32_UINT && gbuffer.colorFormats[5] == DXGI_FORMAT_R16G16B16A16_FLOAT,
		"the G-buffer: five targets, then the HDR scene" );
	const d3d12PipelineDesc_t lights = Desc( TargetKey( d3d12TargetId_t::Lights(), GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) );
	const D3D12_RENDER_TARGET_BLEND_DESC & second = lights.blend.RenderTarget[1];
	Check( lights.numTargets == 2 && lights.colorFormats[0] == DXGI_FORMAT_R16G16B16A16_FLOAT && lights.colorFormats[1] == DXGI_FORMAT_R16G16B16A16_FLOAT,
		"the scene with the light target: two float targets" );
	Check( lights.blend.IndependentBlendEnable && second.BlendEnable && second.SrcBlend == D3D12_BLEND_ONE && second.DestBlend == D3D12_BLEND_ONE
			&& lights.blend.RenderTarget[0].BlendOpAlpha == D3D12_BLEND_OP_MAX && second.BlendOpAlpha == D3D12_BLEND_OP_ADD,
		"the light target takes the scene's blend, its alpha added where the scene's goes by MAX (R16)" );
	const uint64 ADD = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	const d3d12PipelineDesc_t floatOutput = Desc( TargetKey( d3d12TargetId_t::Output( false, true ), ADD ) );
	Check( floatOutput.numTargets == 1 && floatOutput.colorFormats[0] == DXGI_FORMAT_R16G16B16A16_FLOAT
			&& floatOutput.blend.RenderTarget[0].BlendOpAlpha == D3D12_BLEND_OP_MAX
			&& Desc( TargetKey( d3d12TargetId_t::Of( false ), ADD ) ).blend.RenderTarget[0].BlendOpAlpha == D3D12_BLEND_OP_ADD,
		"the float output: RGBA16F, an added alpha goes by MAX as in the HDR scene; the UNORM output adds and clamps" );
	Check( plain.raster.DepthClipEnable && !plain.raster.MultisampleEnable && !plain.raster.AntialiasedLineEnable, "depth clip, aliased lines" );
}

void Test_PipelineInputs() {
	const d3d12PipelineDesc_t gui = Desc( Key( 0 ) );
	Check( gui.numInputs == 3 && !gui.defaultAttribs, "gui: three inputs from the draw vert" );
	if ( gui.numInputs == 3 ) {
		const D3D12_INPUT_ELEMENT_DESC * inputs = gui.inputs.data();
		Check( idStr::Cmp( inputs[0].SemanticName, "POSITION" ) == 0 && inputs[0].Format == DXGI_FORMAT_R32G32B32_FLOAT && inputs[0].AlignedByteOffset == DRAWVERT_XYZ_OFFSET
				&& inputs[0].InputSlot == 0,
			"POSITION" );
		Check( idStr::Cmp( inputs[1].SemanticName, "TEXCOORD" ) == 0 && inputs[1].SemanticIndex == 0 && inputs[1].Format == DXGI_FORMAT_R16G16_FLOAT
				&& inputs[1].AlignedByteOffset == DRAWVERT_ST_OFFSET,
			"TEXCOORD0: two halves" );
		Check( idStr::Cmp( inputs[2].SemanticName, "COLOR" ) == 0 && inputs[2].SemanticIndex == 0 && inputs[2].Format == DXGI_FORMAT_R8G8B8A8_UNORM
				&& inputs[2].AlignedByteOffset == DRAWVERT_COLOR_OFFSET && inputs[2].InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
			"COLOR0" );
	}
	Check( Desc( Key( 0 ), static_cast<uint16>( vertexLayouts[LAYOUT_DRAW_VERT].attribMask ) ).numInputs == 6, "all six of a draw vert" );

	const uint16 positionPrevious = ( 1 << PC_ATTRIB_INDEX_VERTEX ) | ( 1 << PC_ATTRIB_INDEX_PREV );
	const d3d12PipelineDesc_t unskinned = Desc( Key( 0 ), positionPrevious );
	Check( unskinned.numInputs == 2 && unskinned.defaultAttribs, "a draw vert lacks the previous position" );
	if ( unskinned.numInputs == 2 ) {
		Check( unskinned.inputs[0].Format == DXGI_FORMAT_R32G32B32_FLOAT && unskinned.inputs[0].InputSlot == 0, "the draw vert's xyz" );
		Check( unskinned.inputs[1].InputSlot == 1 && unskinned.inputs[1].AlignedByteOffset == 0 && unskinned.inputs[1].Format == DXGI_FORMAT_R32G32B32A32_FLOAT,
			"the missing attribute reads (0, 0, 0, 1) from slot 1" );
	}
	const uint16 skinnedAttribs = ( 1 << PC_ATTRIB_INDEX_VERTEX ) | ( 1 << PC_ATTRIB_INDEX_COLOR ) | ( 1 << PC_ATTRIB_INDEX_COLOR2 );
	const d3d12PipelineDesc_t skinned = Desc( Key( 0, 0, LAYOUT_SKINNED_VERT ), skinnedAttribs );
	Check( skinned.numInputs == 3 && !skinned.defaultAttribs && skinned.inputs[2].SemanticIndex == 1
			&& skinned.inputs[2].AlignedByteOffset == SKINNEDVERT_COLOR2_OFFSET,
		"the skinned vert: COLOR1 at its offset" );
}

// What a PSO of the key is: its program, its layout (the IA's stride) and its description.
[[nodiscard]] std::string PipelineBytes( const pipelineKey_t & key ) {
	const uint16 program = key.program;
	const uint16 attribs = static_cast<uint16>( ( 1 << PC_ATTRIB_INDEX_VERTEX ) | ( ( program & 1 ) ? 1 << PC_ATTRIB_INDEX_ST : 0 )
		| ( ( program & 2 ) ? 1 << PC_ATTRIB_INDEX_COLOR : 0 ) | ( ( program & 4 ) ? 1 << PC_ATTRIB_INDEX_NORMAL : 0 )
		| ( ( program & 8 ) ? 1 << PC_ATTRIB_INDEX_COLOR2 : 0 ) | ( ( program & 16 ) ? 1 << PC_ATTRIB_INDEX_TANGENT : 0 ) );
	const d3d12DepthBias_t bias = ( key.depthBias == 0 ) ? d3d12DepthBias_t() : d3d12DepthBias_t{ key.depthBias, key.depthBias * 0.5f };
	const uint8 layout = ( key.layout < NUM_VERTEX_LAYOUTS ) ? key.layout : static_cast<uint8>( LAYOUT_UNKNOWN );
	std::string bytes( reinterpret_cast<const char *>( &program ), sizeof( program ) );
	bytes.push_back( static_cast<char>( layout ) );
	return bytes + DescBytes( D3D12_PipelineDescFor( key, attribs, bias, true ) );
}

class idTestRandom {
public:
	explicit idTestRandom( uint64 seed ) : state( seed ) {}
	uint32 Next() {
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		return static_cast<uint32>( state >> 33 );
	}
	uint64 Bits( int count ) { return ( ( static_cast<uint64>( Next() ) << 32 ) | Next() ) & ( ( count == 64 ) ? ~0ull : ( 1ull << count ) - 1 ); }
	bool OneIn( uint32 n ) { return Next() % n == 0; }

private:
	uint64 state;
};

// Mostly the values shared code sends, sometimes anything: the stencil test on and off, separate ops equal to the front ones.
[[nodiscard]] pipelineKey_t RandomKey( idTestRandom & random ) {
	uint64 bits = random.Bits( 15 );						// blend, masks, polygon mode and offset, depth function
	bits |= random.OneIn( 4 ) ? random.Bits( 5 ) << 15 : 0; // TAA_RESPONSIVE and undefined bits
	bits |= random.Bits( 8 ) << GLS_STENCIL_FUNC_REF_SHIFT;
	bits |= ( random.OneIn( 2 ) ? 0xFFull : random.Bits( 8 ) ) << GLS_STENCIL_FUNC_MASK_SHIFT;
	if ( !random.OneIn( 3 ) ) {
		bits |= ( random.OneIn( 3 ) ? 0 : random.Bits( 3 ) ) << 36;
		for ( int op = 0; op < 3; op++ ) {
			bits |= ( random.OneIn( 2 ) ? 0 : random.Bits( 3 ) ) << ( 39 + op * 3 );
		}
	}
	bits |= ( random.OneIn( 3 ) ? GLS_BackStencilOps( bits ) : random.Bits( 9 ) << 48 ) | ( random.OneIn( 2 ) ? GLS_SEPARATE_STENCIL : 0 );
	bits |= random.OneIn( 4 ) ? random.Bits( 6 ) << 58 : 0;
	pipelineKey_t key = {};
	key.stateBits = bits;
	key.program = static_cast<uint16>( random.Bits( 5 ) );
	key.layout = static_cast<uint8>( random.OneIn( 8 ) ? random.Bits( 8 ) : 1 + random.Next() % 3 );
	key.raster = static_cast<uint8>( random.Bits( random.OneIn( 4 ) ? 8 : 7 ) );
	key.depthBias = static_cast<uint8>( random.OneIn( 2 ) ? 0 : random.OneIn( 4 ) ? random.Bits( 8 )
																				  : 1 + random.Next() % 2 );
	key.target = static_cast<uint8>( random.Bits( random.OneIn( 4 ) ? 8 : 5 ) );
	if ( random.OneIn( 4 ) ) {
		key.pad[random.Next() % 2] = static_cast<uint8>( random.Bits( 8 ) );
	}
	return key;
}

// Equal PSO descriptions ⇔ equal normalized keys: every single-bit change of random keys, and field changes that
// make the back ops equal to the front ones or turn the stencil test off.
void Test_PipelineNormalize() {
	idTestRandom random( 0x5EED );
	int compared = 0;
	int samePipeline = 0;
	for ( int i = 0; i < 2000; i++ ) {
		const pipelineKey_t key = RandomKey( random );
		const pipelineKey_t normal = D3D12_NormalizeKey( key );
		const std::string bytes = PipelineBytes( key );
		Check( D3D12_NormalizeKey( normal ) == normal, "normalizing twice changes nothing" );
		Check( PipelineBytes( normal ) == bytes, va( "key %d: normalizing changed the PSO", i ) );
		std::vector<pipelineKey_t> variants;
		for ( int bit = 0; bit < 128; bit++ ) {
			pipelineKey_t flipped = key;
			reinterpret_cast<byte *>( &flipped )[bit / 8] ^= static_cast<byte>( 1 << ( bit % 8 ) );
			variants.push_back( flipped );
		}
		pipelineKey_t copied = key;
		copied.stateBits = ( copied.stateBits & ~GLS_STENCIL_BACK_OP_BITS ) | GLS_BackStencilOps( copied.stateBits );
		variants.push_back( copied );
		pipelineKey_t stencilOff = key;
		stencilOff.stateBits &= ~( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_FRONT_OP_BITS );
		variants.push_back( stencilOff );
		for ( const pipelineKey_t & variant : variants ) {
			const bool sameKey = ( D3D12_NormalizeKey( variant ) == normal );
			const bool sameBytes = ( PipelineBytes( variant ) == bytes );
			if ( !Check( sameKey == sameBytes, va( "key %d: equal normalized keys %d, equal PSOs %d (0x%016llx %04x %02x %02x %02x %02x vs 0x%016llx %02x %02x)", i, sameKey, sameBytes, key.stateBits, key.program, key.layout, key.raster, key.depthBias, key.target, variant.stateBits, variant.raster, variant.target ) ) ) {
				continue;
			}
			compared++;
			samePipeline += sameBytes ? 1 : 0;
		}
	}
	Check( samePipeline > compared / 10 && samePipeline < compared - compared / 10, va( "%d of %d variants the same PSO: both sides tested", samePipeline, compared ) );
}

void Test_DepthBiasTable() {
	idD3D12DepthBiasTable table;
	Check( table.Slot( 0.0f, 0.0f ) == 0 && table.Slot( 0.0f, 0.3f ) == 0 && table.Num() == 0, "no bias, no slot" );
	const uint8 first = table.Slot( -2.0f, -100.0f );
	Check( first == 1 && table[first] == d3d12DepthBias_t{ -100, -2.0f }, "the first bias takes slot 1" );
	Check( table.Slot( -2.0f, -100.4f ) == first, "units that round to the same INT share the slot" );
	const uint8 second = table.Slot( -1.0f, -100.0f );
	Check( second == 2 && table.Slot( -2.0f, -100.0f ) == first && table.Num() == 2, "another factor, another slot; the first is found again" );
	Check( table[0] == d3d12DepthBias_t(), "slot 0 is no bias" );
	Check( table.SlotOf( d3d12DepthBias_t{ -100, -1.0f } ) == second && table.SlotOf( d3d12DepthBias_t() ) == 0 && table.Num() == 2,
		"a journal's bias finds its slot by value" );
	Check( table.SlotOf( d3d12DepthBias_t{ -7, 0.5f } ) == 3 && table.Slot( 0.5f, -7.0f ) == 3 && table.Num() == 3,
		"a journal's new bias takes a slot, and the draw that sets it finds it" );
	for ( int i = 4; i <= 255; i++ ) {
		static_cast<void>( table.Slot( static_cast<float>( i ), 0.0f ) );
	}
	Check( table.Num() == 255 && table[255] == d3d12DepthBias_t{ 0, 255.0f }, "255 slots" );
	Check( table.NearestThisFrame() == 0, "nothing reused while the table has room" );

	Check( table.Slot( 1000.0f, 0.0f ) == 255 && table.Slot( 1000.0f, 0.0f ) == 255 && table.Num() == 255,
		"a full table gives the nearest bias, also to the cached pair" );
	Check( table.Slot( 2.4f, -99.0f ) == 2, "the nearest by factor and units: slot 2 (-1, -100)" );
	Check( table.Slot( 0.0f, -1.0f ) == 0, "no bias is a candidate too" );
	Check( table.Slot( -2.0f, -100.0f ) == first, "a bias the table has is still exact" );
	Check( table.SlotOf( d3d12DepthBias_t{ 0, 1000.0f } ) == 255, "a full table gives a journal's bias the nearest one too" );
	Check( table.NearestThisFrame() == 4, va( "each draw with a nearest bias counts, a journal's bias does not: %d of 4", table.NearestThisFrame() ) );
	table.ResetFrameCounters();
	Check( table.NearestThisFrame() == 0, "the count is per frame" );
}

void Test_PipelineJournal() {
	idD3D12PipelineJournal journal;
	Check( !journal.Dirty() && journal.NumEntries() == 0 && journal.EntriesFor( "gui|gui" ).empty(), "an empty journal" );
	d3d12JournalEntry_t a;
	a.key.stateBits = GLS_DEPTHFUNC_EQUAL | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	a.key.layout = LAYOUT_DRAW_VERT;
	a.key.raster = 2;
	d3d12JournalEntry_t b = a;
	b.bias = d3d12DepthBias_t{ -100, -2.0f };
	d3d12JournalEntry_t c = a;
	c.key.layout = LAYOUT_SKINNED_VERT;
	c.key.raster = D3D12_KEY_LINES;
	c.key.target = d3d12TargetId_t::Of( true ).value;
	journal.Record( "interaction|interaction", a );
	journal.Record( "interaction|interaction", b );
	journal.Record( "depth|-", c );
	journal.Record( "interaction|interaction", a );
	Check( journal.Dirty() && journal.NumPrograms() == 2 && journal.NumEntries() == 3, "a known key is ignored" );
	const std::span<const d3d12JournalEntry_t> entries = journal.EntriesFor( "interaction|interaction" );
	Check( entries.size() == 2 && entries[0] == a && entries[1] == b, "the keys of a program, in the order drawn" );
	journal.MarkSaved();
	journal.Record( "depth|-", c );
	Check( !journal.Dirty(), "a known key leaves a saved journal clean" );

	const std::vector<byte> file = journal.Write();
	idD3D12PipelineJournal read;
	Check( read.Read( file ) && !read.Dirty() && read.NumPrograms() == 2 && read.NumEntries() == 3 && read.Write() == file,
		"Write, Read and Write again: the same file" );
	Check( read.EntriesFor( "depth|-" ).size() == 1 && read.EntriesFor( "depth|-" )[0] == c, "the keys come back" );
	idD3D12PipelineJournal reordered;
	reordered.Record( "depth|-", c );
	reordered.Record( "interaction|interaction", a );
	reordered.Record( "interaction|interaction", b );
	Check( reordered.Write() == file, "sorted by program: the same keys write the same file" );

	std::vector<byte> stale = file;
	stale[4] ^= 0xFF;
	Check( !read.Read( stale ) && read.NumEntries() == 0 && read.EntriesFor( "depth|-" ).empty(), "another VERSION is not read" );
	Check( !read.Read( std::span( file ).first( file.size() - 1 ) ) && read.NumPrograms() == 0, "a file cut short is not read" );
	std::vector<byte> longer = file;
	longer.push_back( 0 );
	Check( !read.Read( longer ), "nor one with bytes after its end" );
	Check( !read.Read( {} ), "nor no file" );
	// a layout the backend has not, a raster bit that was the target's, a target byte that is no id
	std::array<d3d12JournalEntry_t, 3> bad = { a, a, a };
	bad[0].key.layout = NUM_VERTEX_LAYOUTS;
	bad[1].key.raster = 0x08;
	bad[2].key.target = d3d12TargetId_t::COUNT;
	for ( size_t i = 0; i < bad.size(); i++ ) {
		idD3D12PipelineJournal foreign;
		foreign.Record( "gui|gui", bad[i] );
		Check( !read.Read( foreign.Write() ), va( "bad entry %d: not a journal this code wrote", static_cast<int>( i ) ) );
	}

	const d3d12Program_t program;
	std::vector<d3d12PipelineName_t> names;
	idD3D12PipelineJournal targets;
	for ( int value = 0; value < d3d12TargetId_t::COUNT; value++ ) {
		d3d12JournalEntry_t entry = a;
		entry.key.raster = D3D12_KEY_STRICT_DEPTH;
		entry.key.target = static_cast<uint8>( value );
		if ( d3d12TargetId_t{ entry.key.target }.Normalized().value != value ) {
			continue;
		}
		targets.Record( "interaction|interaction", entry );
		names.push_back( D3D12_PipelineLibraryName( program, entry, false ) );
	}
	const bool readBack = read.Read( targets.Write() );
	Check( readBack && targets.NumEntries() == d3d12TargetId_t::COUNT && std::ranges::equal( read.EntriesFor( "interaction|interaction" ), targets.EntriesFor( "interaction|interaction" ) ), "every target id is read back" );
	std::ranges::sort( names );
	Check( std::ranges::adjacent_find( names ) == names.end(), "and has a name of its own in the pipeline library" );
}

// pipelineKey_t::target: any byte reads as one of 5 ids, a byte past them as the output's UNORM one. The HDR scene
// has no sRGB view.
void Test_PipelineTargetIds() {
	int ids = 0;
	for ( int value = 0; value < 256; value++ ) {
		const d3d12TargetId_t id = { static_cast<uint8>( value ) };
		const d3d12TargetId_t normal = id.Normalized();
		const pipelineKey_t key = TargetKey( id );
		Check( normal.value < d3d12TargetId_t::COUNT && normal.Normalized() == normal && D3D12_KeyTarget( key ) == normal
				&& D3D12_NormalizeKey( key ).target == normal.value,
			va( "target byte %d: its id is %u", value, normal.value ) );
		Check( normal.NumTargets() == id.NumTargets() && normal.ColorView() == id.ColorView() && normal.Hdr() == id.Hdr() && normal.Srgb() == id.Srgb()
				&& normal.IsGBuffer() == id.IsGBuffer() && normal.IsLights() == id.IsLights(),
			va( "target byte %d reads as its id", value ) );
		ids += ( normal == id ) ? 1 : 0;
	}
	Check( ids == d3d12TargetId_t::COUNT,
		va( "%d ids: not the output's two, the HDR scene, the G-buffer, the scene with the light target and the float output", ids ) );
	const d3d12TargetId_t unorm = d3d12TargetId_t::Of( false );
	const d3d12TargetId_t hdr = d3d12TargetId_t::Of( true, true );
	Check( hdr.Hdr() && !hdr.Srgb() && hdr.ColorView() == DXGI_FORMAT_R16G16B16A16_FLOAT, "the HDR scene: RGBA16F, no sRGB view" );
	const d3d12TargetId_t ldr = d3d12TargetId_t::Of( true );
	Check( !ldr.Hdr() && ldr.Srgb() && ldr.ColorView() == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && !unorm.Srgb() && unorm.ColorView() == DXGI_FORMAT_R8G8B8A8_UNORM,
		"the output: its sRGB and its UNORM view" );
	const d3d12TargetId_t gbuffer = d3d12TargetId_t::GBuffer();
	Check( gbuffer.IsGBuffer() && !gbuffer.Hdr() && !gbuffer.Srgb() && gbuffer.NumTargets() == 6 && gbuffer.Format( 4 ) == DXGI_FORMAT_R32_UINT && !hdr.IsGBuffer() && !ldr.IsGBuffer()
			&& ldr.NumTargets() == 1,
		"the G-buffer is an id of its own" );
	const d3d12TargetId_t lights = d3d12TargetId_t::Lights();
	Check( lights.IsLights() && lights.Hdr() && !lights.IsGBuffer() && !lights.Srgb() && lights.NumTargets() == 2
			&& lights.Format( 0 ) == DXGI_FORMAT_R16G16B16A16_FLOAT && lights.Format( 1 ) == DXGI_FORMAT_R16G16B16A16_FLOAT && lights.Normalized() == lights
			&& !hdr.IsLights() && hdr.NumTargets() == 1 && !gbuffer.IsLights() && !ldr.IsLights(),
		"the scene with the light target: two float targets" );
	const d3d12TargetId_t floatOutput = d3d12TargetId_t::Output( true, true );
	Check( floatOutput.value == d3d12TargetId_t::OUTPUT_FLOAT && floatOutput == d3d12TargetId_t::Output( false, true ) && floatOutput.Float()
			&& !floatOutput.Hdr() && !floatOutput.Srgb() && floatOutput.NumTargets() == 1 && floatOutput.ColorView() == DXGI_FORMAT_R16G16B16A16_FLOAT
			&& floatOutput.Normalized() == floatOutput && d3d12TargetId_t::Output( true, false ) == ldr && d3d12TargetId_t::Output( false, false ) == unorm
			&& hdr.Float() && lights.Float() && !unorm.Float() && !ldr.Float() && !gbuffer.Float(),
		"the float output: RGBA16F with one view, an id of its own, no HDR scene" );
	Check( d3d12TargetId_t{ 200 }.Normalized() == unorm, "a byte past the ids is the output's UNORM" );
	pipelineKey_t key = TargetKey( d3d12TargetId_t::GBuffer(), 0, 0xFF );
	const pipelineKey_t normal = D3D12_NormalizeKey( key );
	Check( normal.target == key.target && normal.raster == ( D3D12_KEY_LINES | D3D12_KEY_STRICT_DEPTH ), "the raster byte holds no target" );
}

// R14: the G-buffer's five targets are written whole whatever the state says; the colour masks and the blend are the
// scene's, the sixth.
void Test_PipelineGBufferTargets() {
	constexpr uint64 ADD = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	constexpr UINT8 RGB = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
	struct row_t {
		const char * what;
		uint64 bits;
		UINT8 mask;
		bool blend;
	};
	for ( const row_t & row : { row_t{ "no mask", 0, D3D12_COLOR_WRITE_ENABLE_ALL, false }, row_t{ "all masked", GLS_COLORMASK | GLS_ALPHAMASK, 0, false },
			  row_t{ "added without alpha", GLS_ALPHAMASK | ADD, RGB, true },
			  row_t{ "green and alpha", GLS_REDMASK | GLS_BLUEMASK, D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_ALPHA, false } } ) {
		const d3d12PipelineDesc_t desc = Desc( TargetKey( d3d12TargetId_t::GBuffer(), row.bits ) );
		if ( !Check( desc.numTargets == d3d12TargetId_t::GBUFFER_FORMATS.size() + 1 && desc.numTargets == 6, va( "%s: %u targets", row.what, desc.numTargets ) ) ) {
			continue;
		}
		int whole = 0;
		for ( size_t i = 0; i < d3d12TargetId_t::GBUFFER_FORMATS.size(); i++ ) {
			const D3D12_RENDER_TARGET_BLEND_DESC & target = desc.blend.RenderTarget[i];
			whole += ( desc.colorFormats[i] == d3d12TargetId_t::GBUFFER_FORMATS[i] && !target.BlendEnable && !target.LogicOpEnable
						 && target.RenderTargetWriteMask == D3D12_COLOR_WRITE_ENABLE_ALL )
				? 1
				: 0;
		}
		Check( desc.blend.IndependentBlendEnable && whole == 5, va( "%s: %d of the G-buffer's five targets are written whole", row.what, whole ) );
		const D3D12_RENDER_TARGET_BLEND_DESC & scene = desc.blend.RenderTarget[5];
		Check( desc.colorFormats[5] == DXGI_FORMAT_R16G16B16A16_FLOAT && scene.RenderTargetWriteMask == row.mask && ( scene.BlendEnable != FALSE ) == row.blend
				&& ( !row.blend || ( scene.SrcBlend == D3D12_BLEND_ONE && scene.DestBlend == D3D12_BLEND_ONE ) ),
			va( "%s: the scene's mask is %x, not %x, its blend %d", row.what, scene.RenderTargetWriteMask, row.mask, scene.BlendEnable ) );
	}
	// the state's bits stay in the key: a masked draw and a whole one are two pipelines
	Check( DescBytes( Desc( TargetKey( d3d12TargetId_t::GBuffer(), GLS_COLORMASK | GLS_ALPHAMASK ) ) ) != DescBytes( Desc( TargetKey( d3d12TargetId_t::GBuffer() ) ) ),
		"the scene's mask makes another pipeline" );
	const d3d12PipelineDesc_t hdr = Desc( TargetKey( d3d12TargetId_t::Of( true, true ), GLS_COLORMASK ) );
	Check( hdr.numTargets == 1 && !hdr.blend.IndependentBlendEnable && hdr.blend.RenderTarget[0].RenderTargetWriteMask == D3D12_COLOR_WRITE_ENABLE_ALPHA,
		"the scene alone: one target, masked as ever" );
}

// gui and depth.vertex alone (no PS), from the repo's base/shaders.
struct testPrograms_t {
	d3d12Program_t gui;
	d3d12Program_t depth;
};

[[nodiscard]] std::optional<testPrograms_t> LinkTestPrograms( idD3D12HlslCompiler & compiler ) {
	const auto guiVertex = RepoStage( compiler, "gui.vertex", shaderStageType_t::VERTEX );
	const auto guiPixel = RepoStage( compiler, "gui.pixel", shaderStageType_t::FRAGMENT );
	const auto depthVertex = RepoStage( compiler, "depth.vertex", shaderStageType_t::VERTEX );
	if ( !Check( guiVertex && guiPixel && depthVertex, "the stages compile" ) ) {
		return std::nullopt;
	}
	auto gui = D3D12_LinkProgram( *guiVertex, &*guiPixel );
	auto depth = D3D12_LinkProgram( *depthVertex, nullptr );
	if ( !Check( gui && depth, "the programs link" ) ) {
		return std::nullopt;
	}
	return testPrograms_t{ std::move( *gui ), std::move( *depth ) };
}

// Every family of keys, the line key with the bias of slot, a key of the output and one of the scene with the light target.
[[nodiscard]] std::vector<pipelineKey_t> TestKeys( uint8 slot ) {
	std::vector<pipelineKey_t> keys = {
		Key( 0, D3D12_KEY_STRICT_DEPTH ),
		Key( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS, 0 ),
		Key( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ONE_MINUS_SRC_COLOR | GLS_COLORMASK, 1 ),
		Key( GLS_SRCBLEND_ONE_MINUS_DST_COLOR | GLS_DSTBLEND_SRC_COLOR | GLS_ALPHAMASK | GLS_DEPTHFUNC_EQUAL, 2 ),
		Key( GLS_STENCIL_FUNC_EQUAL | GLS_STENCIL_MAKE_MASK( 255 ) | GLS_DEPTHFUNC_GREATER, 2 ),
		Key( GLS_STENCIL_OP_PASS_INCR_WRAP | GLS_STENCIL_OP_FAIL_DECR_WRAP | GLS_STENCIL_OP_ZFAIL_INVERT, 1 ),
		Key( GLS_SEPARATE_STENCIL | GLS_STENCIL_OP_PASS_INCR | GLS_BackStencilOps( GLS_STENCIL_OP_PASS_DECR ) | GLS_STENCIL_FUNC_ALWAYS | GLS_COLORMASK
				| GLS_ALPHAMASK | GLS_DEPTHMASK,
			0 ),
		Key( GLS_POLYMODE_LINE | GLS_POLYGON_OFFSET, 2 ),
		Key( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE, D3D12_KEY_LINES ),
	};
	keys[7].depthBias = slot;
	keys.push_back( TargetKey( d3d12TargetId_t::Of( true ) ) );
	keys.push_back( TargetKey( d3d12TargetId_t::Lights(), GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) );
	return keys;
}

// Each key with gui and, on the skinned layout, with depth; the PSOs drawn with.
int DrawTestKeys( idD3D12PipelineFactory & factory, testPrograms_t & programs, std::span<const pipelineKey_t> keys ) {
	int pipelines = 0;
	for ( pipelineKey_t key : keys ) {
		key.program = programs.gui.dense;
		Check( factory.Get( programs.gui, D3D12_NormalizeKey( key ) ) != nullptr, va( "gui: key 0x%016llx raster 0x%02x target %u", key.stateBits, key.raster, key.target ) );
		pipelines++;
		pipelineKey_t depthKey = key;
		depthKey.layout = LAYOUT_SKINNED_VERT;
		Check( factory.Get( programs.depth, D3D12_NormalizeKey( depthKey ) ) != nullptr, va( "depth: key 0x%016llx", key.stateBits ) );
		pipelines++;
	}
	return pipelines;
}

// Against WARP's runtime and debug layer: every family of keys.
void Test_WarpPipelines() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	idD3D12HlslCompiler compiler( gpu->library, RepoReader(), false );
	std::optional<testPrograms_t> programs = LinkTestPrograms( compiler );
	if ( !programs ) {
		return;
	}
	idD3D12RootSignature root( gpu->device, gpu->library );
	idD3D12PipelineFactory factory( gpu->device, root, nullptr, nullptr );
	const std::vector<pipelineKey_t> keys = TestKeys( factory.Bias().Slot( -2.0f, -100.0f ) );
	const int pipelines = DrawTestKeys( factory, *programs, keys );
	Check( factory.CreatedThisFrame() == pipelines && static_cast<int>( programs->gui.pipelines.size() + programs->depth.pipelines.size() ) == pipelines,
		"one PSO per key" );
	const pipelineKey_t again = D3D12_NormalizeKey( keys[1] );
	Check( factory.Get( programs->gui, again ) == programs->gui.pipelines[1].pso.Get() && factory.CreatedThisFrame() == pipelines,
		"a kept key is not created again" );
	Check( factory.TotalStats().drawn == pipelines && factory.TotalStats().warmed == 0 && factory.TotalStats().loaded == 0, "no journal, no library" );
	CheckNoLayerErrors( *gpu );
}

// A run draws and records; the next one reads the journal and the library back, its bias slots in another
// order, and warms every key from the library, so its draws create none of them.
void PipelineWarm( idTestGpu & gpu ) {
	idD3D12HlslCompiler compiler( gpu.library, RepoReader(), false );
	idD3D12RootSignature root( gpu.device, gpu.library );
	std::optional<idD3D12PipelineLibrary> firstLibrary = idD3D12PipelineLibrary::Open( gpu.device, {} );
	if ( !firstLibrary ) {
		printf( "  the adapter keeps no pipeline library: the journal alone\n" );
	}
	Check( !firstLibrary || ( !firstLibrary->FromFile() && !firstLibrary->Dirty() ), "no file: a new, clean library" );
	std::vector<byte> journalFile;
	std::vector<byte> libraryFile;
	int pipelines = 0;
	{
		std::optional<testPrograms_t> programs = LinkTestPrograms( compiler );
		if ( !programs ) {
			return;
		}
		idD3D12PipelineJournal journal;
		idD3D12PipelineFactory factory( gpu.device, root, &journal, firstLibrary ? &*firstLibrary : nullptr );
		const std::vector<pipelineKey_t> keys = TestKeys( factory.Bias().Slot( -2.0f, -100.0f ) );
		pipelines = DrawTestKeys( factory, *programs, keys );
		Check( journal.Dirty() && journal.NumPrograms() == 2 && journal.NumEntries() == pipelines, "every key drawn is in the journal" );
		Check( !firstLibrary || firstLibrary->Dirty(), "and every PSO in the library" );
		journalFile = journal.Write();
		if ( firstLibrary ) {
			libraryFile = firstLibrary->Write();
			Check( !libraryFile.empty(), "the library serializes" );
		}
	}

	std::optional<testPrograms_t> programs = LinkTestPrograms( compiler );
	if ( !programs ) {
		return;
	}
	idD3D12PipelineJournal journal;
	Check( journal.Read( journalFile ) && !journal.Dirty(), "the next run reads the journal" );
	std::optional<idD3D12PipelineLibrary> library = firstLibrary ? idD3D12PipelineLibrary::Open( gpu.device, libraryFile ) : std::nullopt;
	Check( !firstLibrary || ( library && library->FromFile() && !library->Dirty() ), "and opens the library over its file" );
	idD3D12PipelineFactory factory( gpu.device, root, &journal, library ? &*library : nullptr );
	Check( factory.Bias().Slot( 3.0f, 30.0f ) == 1, "another bias takes slot 1 first" );
	factory.Warm( programs->gui );
	factory.Warm( programs->depth );
	const idD3D12PipelineFactory::stats_t warm = factory.TotalStats();
	Check( warm.warmed == pipelines && warm.drawn == 0 && warm.loaded == ( library ? pipelines : 0 ) && factory.CreatedThisFrame() == 0,
		va( "the journal's %d keys warmed (%d), %d from the library", pipelines, warm.warmed, warm.loaded ) );
	Check( factory.Bias().Num() == 2 && factory.Bias().SlotOf( d3d12DepthBias_t{ -100, -2.0f } ) == 2, "the journal's bias took slot 2" );
	factory.Warm( programs->gui );
	Check( factory.TotalStats().warmed == pipelines, "a warmed key is not made again" );

	const std::vector<pipelineKey_t> keys = TestKeys( factory.Bias().Slot( -2.0f, -100.0f ) );
	Check( DrawTestKeys( factory, *programs, keys ) == pipelines, "the same draws" );
	Check( factory.CreatedThisFrame() == 0, va( "the draws make none of the keys: %d made", factory.CreatedThisFrame() ) );
	Check( factory.TotalStats().loaded == ( library ? pipelines : 0 ), "the library gave each one" );
	Check( !journal.Dirty() && ( !library || !library->Dirty() ), "nothing new for the journal or the library" );

	if ( library ) {
		std::vector<byte> stale = libraryFile;
		stale[8] ^= 1; // the driver version
		const std::optional<idD3D12PipelineLibrary> other = idD3D12PipelineLibrary::Open( gpu.device, stale );
		Check( other && !other->FromFile() && other->Dirty(), "another driver's file: an empty library, written again" );
		const std::optional<idD3D12PipelineLibrary> cut = idD3D12PipelineLibrary::Open( gpu.device,
			std::vector<byte>( libraryFile.begin(), libraryFile.begin() + static_cast<ptrdiff_t>( libraryFile.size() / 2 ) ) );
		Check( cut && !cut->FromFile() && cut->Dirty(), "a file cut short: the same" );
	}
	CheckNoLayerErrors( gpu );
}

// r_pix 2: nested groups outlive a submit (ended in the list it closes, begun again in the next one);
// pushes past MAX_DEPTH and their pops are ignored, so the stack stays balanced.
void Test_WarpDebugGroups() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	idD3D12DebugGroups groups;
	groups.Push( gpu->List(), "frame" );
	groups.Push( gpu->List(), "MRB_DRAW_INTERACTIONS" );
	Check( groups.Depth() == 2 && groups.PushedThisFrame() == 2, "two nested groups" );
	groups.CloseAll( gpu->List() );
	gpu->SubmitChunk();
	groups.Reopen( gpu->List() );
	groups.Pop( &gpu->List() );
	Check( groups.Depth() == 1, "the inner group ends in the next list" );

	constexpr int PUSHES = idD3D12DebugGroups::MAX_DEPTH + 2;
	const std::string longName( idD3D12DebugGroups::MAX_NAME * 2, 'x' );
	for ( int i = 0; i < PUSHES; i++ ) {
		groups.Push( gpu->List(), longName.c_str() );
	}
	Check( groups.Depth() == idD3D12DebugGroups::MAX_DEPTH, "the stack stops at MAX_DEPTH" );
	for ( int i = 0; i < PUSHES; i++ ) {
		groups.Pop( &gpu->List() );
	}
	Check( groups.Depth() == 1, "the pops of the ignored pushes are ignored" );
	groups.Pop( &gpu->List() );
	groups.Pop( &gpu->List() );
	Check( groups.Depth() == 0, "a pop of an empty stack does nothing" );
	groups.ResetFrameCounters();
	Check( groups.PushedThisFrame() == 0, "the frame counter restarts" );
	gpu->WaitIdle();
	CheckNoLayerErrors( *gpu );
}

// r_pix 1 and the frame timer: a frame across two lists, a gap in the written slots. Ready reads Waited()
// only, so a finished GPU is not enough, and a slot not written in the set's last frame is never ready.
void Timestamps( idTestGpu & gpu ) {
	idD3D12GpuTimers timers( gpu.device, gpu.queue );
	if ( !Check( timers.Available() && timers.Frequency() > 0, "a direct queue has timestamps" ) ) {
		return;
	}
	constexpr int SET = 2;
	timers.BeginFrame( gpu.List() );
	timers.Write( gpu.List(), SET, 0 );
	gpu.SubmitChunk();
	timers.Write( gpu.List(), SET, 1 );
	timers.Write( gpu.List(), SET, 3 );
	timers.EndFrame( gpu.List() );
	Check( timers.WrittenThisFrame() == 3, "three slots written" );
	Check( !timers.Ready( SET, 0 ) && timers.FrameMicroseconds() == 0, "nothing is ready before its list is submitted" );
	const uint64 fence = gpu.SubmitChunk();
	gpu.FinishUnwaited();
	Check( !timers.Ready( SET, 1 ) && timers.FrameMicroseconds() == 0, "a finished GPU is not enough: Ready reads Waited() only" );
	std::array<uint64, 4> nanoseconds = {};
	timers.Read( SET, nanoseconds );
	Check( nanoseconds == std::array<uint64, 4>{}, "a set not ready reads zeros" );

	gpu.WaitFor( fence );
	Check( timers.Ready( SET, 0 ) && timers.Ready( SET, 1 ) && timers.Ready( SET, 3 ), "ready once the list is waited for" );
	Check( !timers.Ready( SET, 2 ) && !timers.Ready( SET - 1, 0 ) && !timers.Ready( SET, idD3D12GpuTimers::SLOTS_PER_SET ),
		"a slot not written is never ready" );
	timers.Read( SET, nanoseconds );
	Check( nanoseconds[0] > 0 && nanoseconds[0] <= nanoseconds[1] && nanoseconds[1] <= nanoseconds[3] && nanoseconds[2] == 0,
		"GPU order across the two lists; the unwritten slot reads 0" );
	const uint64 frameMicroseconds = timers.FrameMicroseconds();
	Check( frameMicroseconds * 1000 + 2000 >= nanoseconds[3] - nanoseconds[0], "the frame timer spans the stamps inside it, to its rounding" );

	timers.ResetFrameCounters();
	timers.Free();
	Check( !timers.Ready( SET, 0 ) && timers.WrittenThisFrame() == 0, "Free forgets the r_pix slots" );
	Check( timers.FrameMicroseconds() == frameMicroseconds, "the frame timer stays" );

	// two frames in flight, as Present waits: the frame before the last one is timed, over more frames than timers;
	// two lists a frame, so that it lasts a microsecond
	std::array<uint64, 5> fences = {};
	int timed = 0;
	for ( size_t f = 0; f < fences.size(); f++ ) {
		timers.BeginFrame( gpu.List() );
		gpu.SubmitChunk();
		timers.EndFrame( gpu.List() );
		fences[f] = gpu.SubmitChunk();
		if ( f > 0 ) {
			gpu.WaitFor( fences[f - 1] );
			timed += ( timers.FrameMicroseconds() > 0 ) ? 1 : 0;
		}
	}
	Check( timed == static_cast<int>( fences.size() - 1 ), va( "the waited frame is timed while the next is in flight: %d of %zu", timed, fences.size() - 1 ) );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// r_pix 4: two named passes and one inside another, over two lists. A frame is read only once its list is
// waited for; the frame after it, while its slots are free, is timed again; off forgets the period.
void PassTimes( idTestGpu & gpu ) {
	idD3D12PassTimer timer( gpu.device, gpu.queue );
	timer.Enable( true );
	if ( !Check( timer.Enabled(), "a direct queue has pass timestamps" ) ) {
		return;
	}
	timer.BeginFrame( 0 );
	timer.Begin( gpu.List(), "nrd SIGMA: Blur" );
	timer.Begin( gpu.List(), "inner" );
	timer.End( gpu.List() );
	timer.End( gpu.List() );
	gpu.SubmitChunk();
	timer.Begin( gpu.List(), "rt reflect" );
	timer.End( gpu.List() );
	timer.Begin( gpu.List(), "nrd SIGMA: Blur" );
	timer.End( gpu.List() );
	timer.EndFrame( gpu.List() );
	const uint64 fence = gpu.SubmitChunk();
	gpu.FinishUnwaited();
	timer.BeginFrame( 1 );
	Check( timer.PeriodFrames() == 0, "a frame not waited for is not read" );
	timer.EndFrame( gpu.List() );
	gpu.WaitFor( fence );
	timer.BeginFrame( 2 );
	const std::vector<idD3D12PassTimer::passTime_t> times = timer.PeriodTimes();
	Check( timer.PeriodFrames() == 1 && times.size() == 2, "one frame of two names: the inner pass is part of the outer one" );
	const auto find = [&times]( const char * name ) {
		return std::ranges::find_if( times, [name]( const idD3D12PassTimer::passTime_t & t ) { return idStr::Cmp( t.name, name ) == 0; } );
	};
	const auto blur = find( "nrd SIGMA: Blur" );
	const auto reflect = find( "rt reflect" );
	Check( blur != times.end() && reflect != times.end() && blur->count == 2.0 && reflect->count == 1.0, "the instances per frame" );
	Check( blur != times.end() && blur->gpuMilliseconds >= 0.0 && blur->maxMilliseconds >= blur->gpuMilliseconds, "a frame's sum is its max" );
	timer.EndFrame( gpu.List() );
	timer.Enable( false );
	timer.Enable( true );
	Check( timer.PeriodFrames() == 0 && timer.PeriodTimes().empty(), "off forgets the period" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// ---- GL's rasterization rules through the real root signature, programs and PSOs -----------------------------

// A SIZE x SIZE RGBA8 + D24S8 target drawn as the recorder draws: base/shaders programs, GL clip space through
// idGLClipToD3D, so memory row r is GL row r (glReadPixels' order). Vertices, indexes and parms share one UPLOAD buffer.
class idTestRaster {
public:
	static constexpr int SIZE = 64;
	struct draw_t {
		uint64 stateBits = 0;
		int raster = 0; // the cull, lines and strict depth bits of pipelineKey_t
		uint8 stencilRef = 0;
		uint8 depthBias = 0; // a slot of Bias()
		std::pair<float, float> depthBounds = { 0.0f, 1.0f };
		int times = 1;
	};
	struct pixels_t {
		std::vector<uint32> color; // R | G << 8 | B << 16 | A << 24
		std::vector<uint32> depth; // the 24 bits
		std::vector<byte> stencil;
		[[nodiscard]] static int At( int column, int row ) { return row * SIZE + column; }
	};

	explicit idTestRaster( idTestGpu & gpu );
	~idTestRaster();
	idTestRaster( const idTestRaster & ) = delete;
	idTestRaster & operator=( const idTestRaster & ) = delete;
	[[nodiscard]] bool Ready() const { return mapped != nullptr && readback && viewHeap && samplerHeap; }
	// Stages of base/shaders by GL's names ("depth.vertex"); nullptr when they do not build.
	[[nodiscard]] d3d12Program_t * Program( const char * vertex, const char * fragment );
	void Clear( const idVec4 & rgba, float depthValue, uint8 stencil );
	void ClearDepth( float depthValue, const D3D12_RECT & rect );
	void Draw( d3d12Program_t & program, const draw_t & draw, std::span<const idDrawVert> verts, std::span<const triIndex_t> indexes );
	[[nodiscard]] pixels_t Read(); // waits for the GPU
	[[nodiscard]] idD3D12DepthBiasTable & Bias() { return factory.Bias(); }

	std::array<idVec4, MAX_RENDER_PARMS> parms = {}; // the MVP starts as the identity: positions are GL clip space

private:
	static constexpr uint64 UPLOAD_BYTES = 4 << 20;
	static constexpr uint64 ZERO_BYTES = 8192; // the parms of a stage without any
	[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS Put( const void * data, uint64 bytes );
	void Target( D3D12_RESOURCE_STATES colorAfter, D3D12_RESOURCE_STATES depthAfter );

	idTestGpu & gpu;
	idD3D12HlslCompiler compiler;
	idD3D12RootSignature root;
	idD3D12PipelineFactory factory;
	idD3D12DescriptorPool dsvPool;
	std::vector<std::unique_ptr<d3d12Program_t>> programs;
	idComPtr<ID3D12Resource> color, depth, upload, readback;
	d3d12ResourceState_t colorState, depthState;
	d3d12Descriptor_t rtv, dsv;
	idComPtr<ID3D12DescriptorHeap> viewHeap, samplerHeap;
	std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 3> footprints = {}; // colour, depth plane, stencil plane
	byte * mapped = nullptr;
	uint64 used = ZERO_BYTES;
};

idTestRaster::idTestRaster( idTestGpu & owner ) : gpu( owner ),
												  compiler( owner.library, RepoReader(), false ),
												  root( owner.device, owner.library ),
												  factory( owner.device, root, nullptr, nullptr ),
												  dsvPool( owner.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV ) {
	ID3D12Device5 & device = gpu.device.Get();
	D3D12_HEAP_PROPERTIES defaultHeap = {};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC colorDesc = {};
	colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	colorDesc.Width = SIZE;
	colorDesc.Height = SIZE;
	colorDesc.DepthOrArraySize = 1;
	colorDesc.MipLevels = 1;
	colorDesc.Format = d3d12TargetId_t::Of( false ).ColorView();
	colorDesc.SampleDesc.Count = 1;
	colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_RESOURCE_DESC depthDesc = colorDesc;
	depthDesc.Format = d3d12TargetId_t::DEPTH;
	depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_CLEAR_VALUE colorClear = {};
	colorClear.Format = colorDesc.Format;
	D3D12_CLEAR_VALUE depthClear = {};
	depthClear.Format = depthDesc.Format;
	depthClear.DepthStencil = { 1.0f, 0 };
	colorState.current = D3D12_CreatedTextureState( gpu.device, D3D12_RESOURCE_STATE_RENDER_TARGET );
	depthState.current = D3D12_CreatedTextureState( gpu.device, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	if ( !root.Get()
		|| !gpu.device.Check( device.CreateCommittedResource( &defaultHeap, D3D12_HEAP_FLAG_NONE, &colorDesc, colorState.current, &colorClear,
								  IID_PPV_ARGS( &color ) ),
			"CreateCommittedResource (test colour)" )
		|| !gpu.device.Check( device.CreateCommittedResource( &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc, depthState.current, &depthClear,
								  IID_PPV_ARGS( &depth ) ),
			"CreateCommittedResource (test depth)" ) ) {
		Check( false, "the test target" );
		return;
	}
	rtv = gpu.rtvPool.Allocate();
	dsv = dsvPool.Allocate();
	device.CreateRenderTargetView( color.Get(), nullptr, gpu.rtvPool.Cpu( rtv ) );
	device.CreateDepthStencilView( depth.Get(), nullptr, dsvPool.Cpu( dsv ) );

	UINT rows[2] = {};
	UINT64 rowBytes[2] = {};
	UINT64 colorBytes = 0;
	device.GetCopyableFootprints( &colorDesc, 0, 1, 0, &footprints[0], rows, rowBytes, &colorBytes );
	const UINT64 depthBase = ( colorBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1 ) & ~UINT64( D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1 );
	device.GetCopyableFootprints( &depthDesc, 0, 2, depthBase, &footprints[1], rows, rowBytes, nullptr );
	const uint64 readbackBytes = footprints[2].Offset + static_cast<uint64>( footprints[2].Footprint.RowPitch ) * SIZE;
	readback = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_READBACK, readbackBytes, D3D12_RESOURCE_STATE_COPY_DEST, L"test raster readback" );
	upload = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_UPLOAD, UPLOAD_BYTES, D3D12_RESOURCE_STATE_GENERIC_READ, L"test raster upload" );

	// what every index of b3 reads here, 0: a null view and a point sampler
	const auto heap = [&]( D3D12_DESCRIPTOR_HEAP_TYPE type ) {
		const D3D12_DESCRIPTOR_HEAP_DESC heapDesc = { type, MAX_TEXTURE_SLOTS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		idComPtr<ID3D12DescriptorHeap> created;
		gpu.device.Check( device.CreateDescriptorHeap( &heapDesc, IID_PPV_ARGS( &created ) ), "CreateDescriptorHeap (test raster)" );
		return created;
	};
	viewHeap = heap( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	samplerHeap = heap( D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER );
	if ( !viewHeap || !samplerHeap || !upload ) {
		return;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
	none.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	none.Texture2D.MipLevels = 1;
	const D3D12_SAMPLER_DESC sampler = D3D12_SamplerFor( D3D12_PackSampler( POINT_CLAMP ), false );
	D3D12_CPU_DESCRIPTOR_HANDLE view = viewHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE samplerSlot = samplerHeap->GetCPUDescriptorHandleForHeapStart();
	for ( int slot = 0; slot < MAX_TEXTURE_SLOTS; slot++ ) {
		device.CreateShaderResourceView( nullptr, &none, view );
		device.CreateSampler( &sampler, samplerSlot );
		view.ptr += device.GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
		samplerSlot.ptr += device.GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER );
	}
	const D3D12_RANGE nothingRead = { 0, 0 };
	void * cpu = nullptr;
	if ( gpu.device.Check( upload->Map( 0, &nothingRead, &cpu ), "Map (test raster upload)" ) ) {
		mapped = static_cast<byte *>( cpu );
		memset( mapped, 0, ZERO_BYTES );
	}
	for ( int row = 0; row < 4; row++ ) {
		idVec4 & mvp = parms[RENDERPARM_MVPMATRIX_X + row];
		mvp.Zero();
		mvp[row] = 1.0f;
	}
}

idTestRaster::~idTestRaster() {
	if ( !gpu.device.IsLost() ) {
		gpu.WaitIdle();
	}
	if ( rtv.IsValid() ) {
		gpu.rtvPool.Free( rtv );
	}
}

d3d12Program_t * idTestRaster::Program( const char * vertexName, const char * fragmentName ) {
	const auto vertex = RepoStage( compiler, vertexName, shaderStageType_t::VERTEX );
	const auto fragment = RepoStage( compiler, fragmentName, shaderStageType_t::FRAGMENT );
	if ( !Check( vertex && fragment, va( "%s and %s build", vertexName, fragmentName ) ) ) {
		return nullptr;
	}
	auto program = D3D12_LinkProgram( *vertex, &*fragment );
	if ( !Check( program.has_value(), va( "%s and %s link", vertexName, fragmentName ) ) ) {
		return nullptr;
	}
	programs.push_back( std::make_unique<d3d12Program_t>( std::move( *program ) ) );
	programs.back()->dense = static_cast<uint16>( programs.size() );
	return programs.back().get();
}

D3D12_GPU_VIRTUAL_ADDRESS idTestRaster::Put( const void * data, uint64 bytes ) {
	const uint64 offset = ( used + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1 ) & ~uint64( D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1 );
	if ( !Check( offset + bytes <= UPLOAD_BYTES, "the test upload buffer is full" ) ) {
		return upload->GetGPUVirtualAddress();
	}
	memcpy( mapped + offset, data, static_cast<size_t>( bytes ) );
	used = offset + bytes;
	return upload->GetGPUVirtualAddress() + offset;
}

void idTestRaster::Target( D3D12_RESOURCE_STATES colorAfter, D3D12_RESOURCE_STATES depthAfter ) {
	gpu.barriers.Transition( *color.Get(), colorState, colorAfter );
	gpu.barriers.Transition( *depth.Get(), depthState, depthAfter );
	gpu.barriers.Flush();
}

void idTestRaster::Clear( const idVec4 & rgba, float depthValue, uint8 stencil ) {
	Target( D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	gpu.List().ClearRenderTargetView( gpu.rtvPool.Cpu( rtv ), rgba.ToFloatPtr(), 0, nullptr );
	gpu.List().ClearDepthStencilView( dsvPool.Cpu( dsv ), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, depthValue, stencil, 0, nullptr );
}

void idTestRaster::ClearDepth( float depthValue, const D3D12_RECT & rect ) {
	Target( D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	gpu.List().ClearDepthStencilView( dsvPool.Cpu( dsv ), D3D12_CLEAR_FLAG_DEPTH, depthValue, 0, 1, &rect );
}

void idTestRaster::Draw( d3d12Program_t & program, const draw_t & draw, std::span<const idDrawVert> verts, std::span<const triIndex_t> indexes ) {
	pipelineKey_t key = {};
	key.stateBits = draw.stateBits & GLS_PIPELINE_BITS;
	key.layout = LAYOUT_DRAW_VERT;
	key.raster = draw.raster;
	key.target = d3d12TargetId_t::Of( false ).value;
	key.depthBias = draw.depthBias;
	key.program = program.dense;
	ID3D12PipelineState * pso = factory.Get( program, D3D12_NormalizeKey( key ) );
	if ( !Check( pso != nullptr, va( "a PSO for 0x%016llx", key.stateBits ) ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> packed;
	const auto stageParms = [&]( const shaderStageInfo_t & info ) {
		if ( info.numParms == 0 ) {
			return upload->GetGPUVirtualAddress();
		}
		R_PackRenderParms( packed.data(), parms.data(), info );
		return Put( packed.data(), static_cast<uint64>( info.numParms ) * sizeof( idVec4 ) );
	};
	const D3D12_GPU_VIRTUAL_ADDRESS vertexParms = stageParms( program.vertexInfo );
	const D3D12_GPU_VIRTUAL_ADDRESS fragmentParms = stageParms( program.fragmentInfo );
	const D3D12_VERTEX_BUFFER_VIEW vertexView = { Put( verts.data(), verts.size_bytes() ), static_cast<UINT>( verts.size_bytes() ), sizeof( idDrawVert ) };
	const D3D12_INDEX_BUFFER_VIEW indexView = { Put( indexes.data(), indexes.size_bytes() ), static_cast<UINT>( indexes.size_bytes() ), DXGI_FORMAT_R32_UINT };

	Target( D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	ID3D12GraphicsCommandList4 & list = gpu.List();
	ID3D12DescriptorHeap * heaps[] = { viewHeap.Get(), samplerHeap.Get() };
	list.SetDescriptorHeaps( 2, heaps );
	list.SetGraphicsRootSignature( root.Get() );
	list.SetPipelineState( pso );
	const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = gpu.rtvPool.Cpu( rtv );
	const D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = dsvPool.Cpu( dsv );
	list.OMSetRenderTargets( 1, &rtvHandle, FALSE, &dsvHandle );
	const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>( SIZE ), static_cast<float>( SIZE ), 0.0f, 1.0f };
	const D3D12_RECT scissor = { 0, 0, SIZE, SIZE };
	list.RSSetViewports( 1, &viewport );
	list.RSSetScissorRects( 1, &scissor );
	list.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	list.OMSetStencilRef( draw.stencilRef );
	if ( gpu.device.Features().depthBounds ) {
		list.OMSetDepthBounds( draw.depthBounds.first, draw.depthBounds.second );
	}
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::VERTEX_PARMS ), vertexParms );
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::FRAGMENT_PARMS ), fragmentParms );
	const d3d12DrawResources_t resources;
	list.SetGraphicsRoot32BitConstants( D3D12_Root( d3d12RootSlot_t::DRAW_RESOURCES ), d3d12DrawResources_t::COUNT, resources.indices.data(), 0 );
	list.IASetVertexBuffers( 0, 1, &vertexView );
	list.IASetIndexBuffer( &indexView );
	for ( int i = 0; i < draw.times; i++ ) {
		list.DrawIndexedInstanced( static_cast<UINT>( indexes.size() ), 1, 0, 0, 0 );
	}
}

idTestRaster::pixels_t idTestRaster::Read() {
	pixels_t pixels;
	Target( D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE );
	for ( size_t i = 0; i < footprints.size(); i++ ) {
		D3D12_TEXTURE_COPY_LOCATION destination = {};
		destination.pResource = readback.Get();
		destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		destination.PlacedFootprint = footprints[i];
		D3D12_TEXTURE_COPY_LOCATION source = {};
		source.pResource = ( i == 0 ) ? color.Get() : depth.Get();
		source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		source.SubresourceIndex = ( i == 2 ) ? 1 : 0;
		gpu.List().CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
	}
	gpu.WaitIdle();
	used = ZERO_BYTES;
	const D3D12_RANGE everything = { 0, static_cast<SIZE_T>( footprints[2].Offset + static_cast<uint64>( footprints[2].Footprint.RowPitch ) * SIZE ) };
	void * cpu = nullptr;
	if ( !gpu.device.Check( readback->Map( 0, &everything, &cpu ), "Map (test raster readback)" ) ) {
		return pixels;
	}
	const byte * bytes = static_cast<const byte *>( cpu );
	const auto texel = [&]( size_t plane, int column, int row, int texelBytes ) {
		return bytes + footprints[plane].Offset + static_cast<size_t>( row ) * footprints[plane].Footprint.RowPitch + static_cast<size_t>( column * texelBytes );
	};
	pixels.color.resize( SIZE * SIZE );
	pixels.depth.resize( SIZE * SIZE );
	pixels.stencil.resize( SIZE * SIZE );
	for ( int row = 0; row < SIZE; row++ ) {
		for ( int column = 0; column < SIZE; column++ ) {
			const int at = pixels_t::At( column, row );
			memcpy( &pixels.color[at], texel( 0, column, row, 4 ), 4 );
			memcpy( &pixels.depth[at], texel( 1, column, row, 4 ), 4 );
			pixels.depth[at] &= 0xFFFFFFu;
			pixels.stencil[at] = *texel( 2, column, row, 1 );
		}
	}
	const D3D12_RANGE nothingWritten = { 0, 0 };
	readback->Unmap( 0, &nothingWritten );
	return pixels;
}

[[nodiscard]] idDrawVert ClipVertex( float x, float y, float z ) {
	idDrawVert vertex;
	vertex.Clear();
	vertex.xyz.Set( x, y, z );
	return vertex;
}

// Counter-clockwise in GL's window (y up): a GL front face. QUAD_CW winds it the other way.
[[nodiscard]] std::array<idDrawVert, 4> Quad( float x0, float y0, float x1, float y1, float z0, float z1 ) {
	return { ClipVertex( x0, y0, z0 ), ClipVertex( x1, y0, z1 ), ClipVertex( x1, y1, z1 ), ClipVertex( x0, y1, z0 ) };
}
[[nodiscard]] std::array<idDrawVert, 4> Quad( float x0, float y0, float x1, float y1, float z = 0.0f ) {
	return Quad( x0, y0, x1, y1, z, z );
}
constexpr std::array<triIndex_t, 6> QUAD_CCW = { 0, 1, 2, 0, 2, 3 };
constexpr std::array<triIndex_t, 6> QUAD_CW = { 0, 2, 1, 0, 3, 2 };
constexpr uint32 RGBA_RED = 0xFF0000FFu;
constexpr uint32 RGBA_GREEN = 0xFF00FF00u;

// The GL clip coordinates of the centre of a target pixel, its memory row taken as GL's row.
[[nodiscard]] idVec2 GlCentre( int column, int row ) {
	constexpr float HALF = idTestRaster::SIZE * 0.5f;
	return idVec2( ( column + 0.5f ) / HALF - 1.0f, ( row + 0.5f ) / HALF - 1.0f );
}

// The distance of p from the edge a → b, positive on its left (inside a counter-clockwise triangle).
[[nodiscard]] float EdgeDistance( const idVec2 & a, const idVec2 & b, const idVec2 & p ) {
	const idVec2 edge = b - a;
	return ( edge.x * ( p.y - a.y ) - edge.y * ( p.x - a.x ) ) / edge.Length();
}

// A quad and a triangle in GL clip space land where glReadPixels finds them in GL's frame.
void RasterGlRows( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0 );
	raster.parms[RENDERPARM_COLOR] = idVec4( 1.0f, 0.0f, 0.0f, 1.0f );
	raster.Draw( *program, { .stateBits = GLS_DEPTHFUNC_ALWAYS }, Quad( -1.0f, 0.0f, 0.0f, 1.0f ), QUAD_CCW );
	const idVec2 corners[3] = { idVec2( 0.1f, -0.9f ), idVec2( 0.9f, -0.9f ), idVec2( 0.9f, -0.15f ) };
	const std::array<idDrawVert, 3> triangle = { ClipVertex( corners[0].x, corners[0].y, 0.0f ), ClipVertex( corners[1].x, corners[1].y, 0.0f ),
		ClipVertex( corners[2].x, corners[2].y, 0.0f ) };
	constexpr std::array<triIndex_t, 3> TRIANGLE = { 0, 1, 2 };
	raster.parms[RENDERPARM_COLOR] = idVec4( 0.0f, 1.0f, 0.0f, 1.0f );
	raster.Draw( *program, { .stateBits = GLS_DEPTHFUNC_ALWAYS }, triangle, TRIANGLE );
	const idTestRaster::pixels_t pixels = raster.Read();
	if ( !Check( !pixels.color.empty(), "the read back" ) ) {
		return;
	}
	int wrong = 0;
	for ( int row = 0; row < idTestRaster::SIZE; row++ ) {
		for ( int column = 0; column < idTestRaster::SIZE; column++ ) {
			const idVec2 p = GlCentre( column, row );
			const float inside = Min( Min( EdgeDistance( corners[0], corners[1], p ), EdgeDistance( corners[1], corners[2], p ) ),
				EdgeDistance( corners[2], corners[0], p ) );
			if ( idMath::Fabs( inside ) < 0.01f ) {
				continue; // on an edge: the fill rule decides
			}
			const uint32 expected = ( inside > 0.0f ) ? RGBA_GREEN : ( p.x < 0.0f && p.y > 0.0f ) ? RGBA_RED
																								  : 0u;
			const uint32 drawn = pixels.color[idTestRaster::pixels_t::At( column, row )];
			wrong += ( drawn != expected ) ? 1 : 0;
			Check( drawn == expected, va( "memory row %d column %d: 0x%08x, GL 0x%08x", row, column, drawn, expected ) );
		}
	}
	printf( "  %d pixels off GL's rows\n", wrong );
	CheckNoLayerErrors( gpu );
}

// R_PipelineCull and FrontCounterClockwise FALSE against GL's API_Cull: its front faces wind counter-clockwise in its window,
// a mirror swaps the culled face, and separate stencil ops go to GL's faces.
void RasterCull( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	const std::array<idDrawVert, 4> left = Quad( -0.9f, -0.5f, -0.1f, 0.5f ); // drawn counter-clockwise
	const std::array<idDrawVert, 4> right = Quad( 0.1f, -0.5f, 0.9f, 0.5f );  // drawn clockwise
	const int leftPixel = idTestRaster::pixels_t::At( idTestRaster::SIZE / 4, idTestRaster::SIZE / 2 );
	const int rightPixel = idTestRaster::pixels_t::At( idTestRaster::SIZE * 3 / 4, idTestRaster::SIZE / 2 );
	raster.parms[RENDERPARM_COLOR] = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
	for ( const cullType_t cullType : { CT_FRONT_SIDED, CT_BACK_SIDED, CT_TWO_SIDED } ) {
		for ( const bool mirror : { false, true } ) {
			for ( const bool enabled : { true, false } ) {
				// API_Cull: glCullFace( GL_FRONT ) for FRONT_SIDED, GL_BACK for BACK_SIDED, swapped in a mirror; GL_CULL_FACE off for
				// TWO_SIDED, and while a two-sided pass left it off
				const bool culling = enabled && cullType != CT_TWO_SIDED;
				const bool cullsGlFront = culling && ( ( cullType == CT_FRONT_SIDED ) != mirror );
				const bool cullsGlBack = culling && !cullsGlFront;
				raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0 );
				const idTestRaster::draw_t draw = { .stateBits = GLS_DEPTHFUNC_ALWAYS, .raster = R_PipelineCull( cullType, enabled, mirror ) };
				raster.Draw( *program, draw, left, QUAD_CCW );
				raster.Draw( *program, draw, right, QUAD_CW );
				const idTestRaster::pixels_t pixels = raster.Read();
				if ( pixels.color.empty() ) {
					return;
				}
				const bool leftDrawn = pixels.color[leftPixel] != 0;
				const bool rightDrawn = pixels.color[rightPixel] != 0;
				Check( leftDrawn == !cullsGlFront && rightDrawn == !cullsGlBack, va( "cull type %d, mirror %d, culling %d: counter-clockwise %s, "
																					 "clockwise %s",
																					 cullType, mirror ? 1 : 0, enabled ? 1 : 0, leftDrawn ? "drawn" : "culled", rightDrawn ? "drawn" : "culled" ) );
			}
		}
	}

	raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 128 );
	const idTestRaster::draw_t volume = { .stateBits = GLS_SEPARATE_STENCIL | GLS_STENCIL_OP_PASS_INCR | GLS_BackStencilOps( GLS_STENCIL_OP_PASS_DECR )
			| GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | GLS_COLORMASK | GLS_ALPHAMASK };
	raster.Draw( *program, volume, left, QUAD_CCW );
	raster.Draw( *program, volume, right, QUAD_CW );
	const idTestRaster::pixels_t pixels = raster.Read();
	if ( !pixels.stencil.empty() ) {
		Check( pixels.stencil[leftPixel] == 129 && pixels.stencil[rightPixel] == 127, va( "separate ops: front face %d (GL 129), back face %d (GL 127)", pixels.stencil[leftPixel], pixels.stencil[rightPixel] ) );
	}
	CheckNoLayerErrors( gpu );
}

// E17: the interaction pass with depth EQUAL hits every pixel the depth pass wrote, though interaction.vertex is another
// program than depth.vertex: precise keeps the arithmetic of the position the same in both.
void RasterDepthEqual( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * depthPass = raster.Ready() ? raster.Program( "depth.vertex", "depth.pixel" ) : nullptr;
	d3d12Program_t * interaction = raster.Ready() ? raster.Program( "interaction.vertex", "interaction.pixel" ) : nullptr;
	if ( depthPass == nullptr || interaction == nullptr ) {
		return;
	}
	uint32 seed = 7;
	const auto random = [&seed]( float low, float high ) {
		seed = seed * 1664525u + 1013904223u;
		return low + ( high - low ) * static_cast<float>( seed >> 8 ) / static_cast<float>( 1 << 24 );
	};
	for ( idVec4 & parm : raster.parms ) {
		parm.Set( random( -1.0f, 1.0f ), random( -1.0f, 1.0f ), random( -1.0f, 1.0f ), random( -1.0f, 1.0f ) );
	}
	raster.parms[RENDERPARM_MVPMATRIX_X].Set( 0.93f, 0.071f, -0.013f, 0.0123f );
	raster.parms[RENDERPARM_MVPMATRIX_Y].Set( -0.061f, 0.97f, 0.027f, -0.0071f );
	raster.parms[RENDERPARM_MVPMATRIX_Z].Set( 0.031f, -0.043f, 0.89f, 0.0137f );
	raster.parms[RENDERPARM_MVPMATRIX_W].Set( 0.011f, -0.023f, 0.037f, 1.0f );

	constexpr int CELLS = 16;
	std::vector<idDrawVert> grid;
	for ( int y = 0; y <= CELLS; y++ ) {
		for ( int x = 0; x <= CELLS; x++ ) {
			idDrawVert vertex = ClipVertex( -1.2f + 2.4f * x / CELLS, -1.2f + 2.4f * y / CELLS, random( -0.6f, 0.6f ) );
			vertex.SetTexCoord( random( 0.0f, 4.0f ), random( 0.0f, 4.0f ) );
			idVec3 normal( random( -1.0f, 1.0f ), random( -1.0f, 1.0f ), 1.0f );
			idVec3 tangent( 1.0f, random( -1.0f, 1.0f ), random( -1.0f, 1.0f ) );
			normal.Normalize();
			tangent.Normalize();
			vertex.SetNormal( normal );
			vertex.SetTangent( tangent );
			vertex.SetColor( 0xFF8040C0u );
			grid.push_back( vertex );
		}
	}
	std::vector<triIndex_t> indexes;
	for ( int y = 0; y < CELLS; y++ ) {
		for ( int x = 0; x < CELLS; x++ ) {
			const int corner = y * ( CELLS + 1 ) + x;
			for ( const int offset : { 0, 1, CELLS + 2, 0, CELLS + 2, CELLS + 1 } ) {
				indexes.push_back( static_cast<triIndex_t>( corner + offset ) );
			}
		}
	}
	raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0 );
	raster.Draw( *depthPass, { .stateBits = GLS_DEPTHFUNC_LESS | GLS_COLORMASK | GLS_ALPHAMASK }, grid, indexes );
	raster.Draw( *interaction, { .stateBits = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL | GLS_STENCIL_OP_PASS_INCR },
		grid, indexes );
	const idTestRaster::pixels_t pixels = raster.Read();
	int covered = 0;
	int missed = 0;
	for ( size_t i = 0; i < pixels.depth.size(); i++ ) {
		if ( pixels.depth[i] != 0xFFFFFFu ) {
			covered++;
			missed += ( pixels.stencil[i] != 1 ) ? 1 : 0;
		}
	}
	printf( "  %d of %d covered pixels fail EQUAL\n", missed, covered );
	Check( covered == idTestRaster::SIZE * idTestRaster::SIZE, va( "the grid covers %d pixels", covered ) );
	Check( missed == 0, va( "%d pixels fail EQUAL", missed ) );
	CheckNoLayerErrors( gpu );
}

// The depth test rejects the farther of two quads in either order, with BFG's LESS (GL_LEQUAL) and the strict GL_LESS
// of GL's initial state; EQUAL lets only the stored depth through.
void RasterDepthOrder( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	const int centre = idTestRaster::pixels_t::At( idTestRaster::SIZE / 2, idTestRaster::SIZE / 2 );
	const idVec4 red( 1.0f, 0.0f, 0.0f, 1.0f );
	const idVec4 green( 0.0f, 1.0f, 0.0f, 1.0f );
	for ( const int strict : { 0, static_cast<int>( D3D12_KEY_STRICT_DEPTH ) } ) {
		for ( const bool nearFirst : { true, false } ) {
			raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0 );
			const idTestRaster::draw_t draw = { .stateBits = GLS_DEPTHFUNC_LESS, .raster = strict };
			raster.parms[RENDERPARM_COLOR] = nearFirst ? red : green;
			raster.Draw( *program, draw, Quad( -1.0f, -1.0f, 1.0f, 1.0f, nearFirst ? -0.5f : 0.5f ), QUAD_CCW );
			raster.parms[RENDERPARM_COLOR] = nearFirst ? green : red;
			raster.Draw( *program, draw, Quad( -1.0f, -1.0f, 1.0f, 1.0f, nearFirst ? 0.5f : -0.5f ), QUAD_CCW );
			raster.parms[RENDERPARM_COLOR] = idVec4( 0.0f, 0.0f, 1.0f, 1.0f );
			raster.Draw( *program, { .stateBits = GLS_DEPTHFUNC_EQUAL | GLS_DEPTHMASK | GLS_COLORMASK | GLS_ALPHAMASK | GLS_STENCIL_OP_PASS_INCR },
				Quad( -1.0f, -1.0f, 1.0f, 1.0f, 0.5f ), QUAD_CCW );
			const idTestRaster::pixels_t pixels = raster.Read();
			if ( !Check( !pixels.color.empty(), "the read back" ) ) {
				return;
			}
			Check( pixels.color[centre] == RGBA_RED && pixels.stencil[centre] == 0, va( "strict %d, near quad %s: 0x%08x, stencil %d (GL red, 0)", strict != 0 ? 1 : 0, nearFirst ? "first" : "second", pixels.color[centre], pixels.stencil[centre] ) );
		}
	}
	CheckNoLayerErrors( gpu );
}

// R13's mask: TAA_RESPONSIVE sets the mask bit where the depth test passes and keeps the stencil's other bits, even
// with a reference of all ones; where the depth test fails it writes nothing.
void RasterTaaResponsive( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	constexpr int SIZE = idTestRaster::SIZE;
	raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0x80 );
	raster.ClearDepth( 0.0f, { SIZE / 2, 0, SIZE, SIZE } );
	raster.parms[RENDERPARM_COLOR] = idVec4( 0.0f, 1.0f, 0.0f, 1.0f );
	raster.Draw( *program, { .stateBits = GLS_TAA_RESPONSIVE | GLS_DEPTHFUNC_LESS | GLS_DEPTHMASK, .stencilRef = 0xFF }, Quad( -1.0f, -1.0f, 1.0f, 1.0f ),
		QUAD_CCW );
	const idTestRaster::pixels_t pixels = raster.Read();
	if ( !Check( !pixels.stencil.empty(), "the read back" ) ) {
		return;
	}
	int wrong = 0;
	for ( int row = 0; row < SIZE; row++ ) {
		for ( int column = 0; column < SIZE; column++ ) {
			const bool passes = ( column < SIZE / 2 );
			const int i = idTestRaster::pixels_t::At( column, row );
			wrong += ( pixels.stencil[i] != ( passes ? 0x81 : 0x80 ) || pixels.color[i] != ( passes ? RGBA_GREEN : 0u ) ) ? 1 : 0;
		}
	}
	Check( wrong == 0, va( "%d pixels unlike 0x81 and green where the depth test passes, 0x80 and nothing elsewhere", wrong ) );
	CheckNoLayerErrors( gpu );
}

// GL's INCR and DECR saturate (D3D12's INCR_SAT, DECR_SAT); INCR_WRAP and DECR_WRAP wrap (D3D12's INCR, DECR).
void RasterStencilOps( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	struct row_t {
		const char * name;
		uint64 op;
		uint8 start;
		int times;
		byte gl;
	};
	const row_t rows[] = {
		{ "INCR", GLS_STENCIL_OP_PASS_INCR, 0, 300, 255 },
		{ "INCR_WRAP", GLS_STENCIL_OP_PASS_INCR_WRAP, 0, 300, 300 - 256 },
		{ "DECR", GLS_STENCIL_OP_PASS_DECR, 2, 5, 0 },
		{ "DECR_WRAP", GLS_STENCIL_OP_PASS_DECR_WRAP, 2, 5, 253 },
	};
	for ( const row_t & row : rows ) {
		raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, row.start );
		raster.Draw( *program, { .stateBits = row.op | GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | GLS_COLORMASK | GLS_ALPHAMASK, .times = row.times },
			Quad( -1.0f, -1.0f, 1.0f, 1.0f ), QUAD_CCW );
		const idTestRaster::pixels_t pixels = raster.Read();
		const auto wrong = std::ranges::count_if( pixels.stencil, [&row]( byte s ) { return s != row.gl; } );
		Check( !pixels.stencil.empty() && wrong == 0, va( "%s %d times from %d: %d, GL %d (%d pixels off)", row.name, row.times, row.start, pixels.stencil.empty() ? -1 : pixels.stencil[0], row.gl, static_cast<int>( wrong ) ) );
	}
	CheckNoLayerErrors( gpu );
}

// The depth bounds test reads the stored depth, as EXT_depth_bounds_test does, inclusive; (0, 1) lets everything through.
void RasterDepthBounds( idTestGpu & gpu ) {
	if ( !gpu.device.Features().depthBounds ) {
		printf( "  skipped: no depth bounds test (OPTIONS2; WARP's turns the depth test off)\n" );
		return;
	}
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	struct row_t {
		float min, max;
		bool left, right; // stored 0.25 and 0.75
	};
	const row_t rows[] = {
		{ 0.5f, 1.0f, false, true },
		{ 0.0f, 0.5f, true, false },
		{ 0.0f, 1.0f, true, true },
		{ 0.3f, 0.7f, false, false },
		{ 0.2f, 0.8f, true, true },
	};
	constexpr int HALF = idTestRaster::SIZE / 2;
	raster.parms[RENDERPARM_COLOR] = idVec4( 1.0f, 0.0f, 0.0f, 1.0f );
	for ( const row_t & row : rows ) {
		raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0 );
		raster.ClearDepth( 0.25f, { 0, 0, HALF, idTestRaster::SIZE } );
		raster.ClearDepth( 0.75f, { HALF, 0, idTestRaster::SIZE, idTestRaster::SIZE } );
		// the fragments' own depth, 0.05, is outside every bound but the first rows': a test of it would fail them
		raster.Draw( *program, { .stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK, .depthBounds = { row.min, row.max } },
			Quad( -1.0f, -1.0f, 1.0f, 1.0f, -0.9f ), QUAD_CCW );
		const idTestRaster::pixels_t pixels = raster.Read();
		int wrong = 0;
		for ( int y = 0; y < idTestRaster::SIZE && !pixels.color.empty(); y++ ) {
			for ( int x = 0; x < idTestRaster::SIZE; x++ ) {
				const bool expected = ( x < HALF ) ? row.left : row.right;
				wrong += ( ( pixels.color[idTestRaster::pixels_t::At( x, y )] == RGBA_RED ) != expected ) ? 1 : 0;
			}
		}
		Check( !pixels.color.empty() && wrong == 0, va( "bounds %.2f .. %.2f: %d pixels off", row.min, row.max, wrong ) );
	}
	CheckNoLayerErrors( gpu );
}

// glPolygonOffset( factor, units ) with r = 2^-24 on D24: the slot's DepthBias moves the stored depth by units steps, and its
// slope bias by factor times the depth slope per pixel.
void RasterDepthBias( idTestGpu & gpu ) {
	idTestRaster raster( gpu );
	d3d12Program_t * program = raster.Ready() ? raster.Program( "color.vertex", "color.pixel" ) : nullptr;
	if ( program == nullptr ) {
		return;
	}
	const int centre = idTestRaster::pixels_t::At( idTestRaster::SIZE / 2, idTestRaster::SIZE / 2 );
	const auto depthAt = [&]( float factor, float units, float z0, float z1 ) -> int64 {
		const uint8 slot = ( factor != 0.0f || units != 0.0f ) ? raster.Bias().Slot( factor, units ) : 0;
		raster.Clear( idVec4( 0.0f, 0.0f, 0.0f, 0.0f ), 1.0f, 0 );
		raster.Draw( *program, { .stateBits = GLS_DEPTHFUNC_ALWAYS | ( slot != 0 ? GLS_POLYGON_OFFSET : 0 ), .depthBias = slot },
			Quad( -1.0f, -1.0f, 1.0f, 1.0f, z0, z1 ), QUAD_CCW );
		const idTestRaster::pixels_t pixels = raster.Read();
		return pixels.depth.empty() ? -1 : static_cast<int64>( pixels.depth[centre] );
	};
	const int64 flat = depthAt( 0.0f, 0.0f, 0.0f, 0.0f );
	const int64 up = depthAt( 0.0f, 64.0f, 0.0f, 0.0f ) - flat;
	const int64 down = depthAt( 0.0f, -64.0f, 0.0f, 0.0f ) - flat;
	printf( "  units 64: %+lld steps, units -64: %+lld steps\n", up, down );
	Check( flat > 0 && std::abs( up - 64 ) <= 1 && std::abs( down + 64 ) <= 1, va( "units 64 move the depth %lld and %lld steps", up, down ) );

	// z from -0.5 to 0.5 across the target: a depth slope of 0.5 / SIZE per pixel
	const int64 sloped = depthAt( 0.0f, 0.0f, -0.5f, 0.5f );
	const int64 slopeBias = depthAt( 2.0f, 0.0f, -0.5f, 0.5f ) - sloped;
	const double gl = 2.0 * 0.5 / idTestRaster::SIZE * 16777215.0;
	printf( "  factor 2: %+lld steps, GL %+.0f\n", slopeBias, gl );
	Check( std::abs( static_cast<double>( slopeBias ) - gl ) <= gl * 0.02, va( "factor 2 moves the depth %lld steps, GL %.0f", slopeBias, gl ) );
	CheckNoLayerErrors( gpu );
}

// ---- screen copies -----------------------------------------------------------------------------------------

// P1 and T6 without a draw: the two surfaces of a copy target, the sampler GL's colour copy sets, and the
// incomplete texture a mipmap filter makes of a copy at another size.
void Test_WarpCopyTargets() {
	const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 );
	if ( !gpu ) {
		return;
	}
	idD3D12TextureStore & store = gpu->textures;
	store.CreateDefaults();
	const uint64 bytesBefore = store.Bytes();
	const samplerDesc_t trilinear = { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::REPEAT, 4.0f, -0.5f };
	const textureHandle_t color = store.Create( Opts( FMT_RGBA8, 16, 16, 5 ), textureRole_t::COLOR_COPY, trilinear, "_currentRender" );
	const textureHandle_t depth = store.Create( Opts( FMT_DEPTH, 16, 16, 1 ), textureRole_t::DEPTH_COPY, POINT_CLAMP, "_currentDepth" );
	if ( !Check( color != textureHandle_t::NONE && depth != textureHandle_t::NONE, "Create" ) ) {
		return;
	}
	const d3d12Texture_t & texture = store.Get( color );
	const ID3D12Resource * created = texture.surface.resource.Get();

	store.RecordUploads( true );
	const std::vector<byte> pixels = Pattern( 16 * 16 * 4, 7 );
	store.Upload( color, 0, 0, 16, 16, pixels.data(), 16 );
	Check( !texture.uploads.empty(), "the upload is recorded" );
	Check( store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 16, 16 ) == &store.Get( color ).surface, "a copy target" );
	Check( texture.surface.resource.Get() == created && texture.surface.levels == 5 && !texture.copiedResized,
		"a copy of the creation size goes into the created surface, its mips kept" );
	Check( texture.uploads.empty(), "a copy forgets the recorded uploads: level 0 is no upload now" );
	Check( texture.sampler == D3D12_PackSampler( { samplerFilter_t::LINEAR, samplerAddress_t::CLAMP, 4.0f, -0.5f } ),
		"a colour copy sets LINEAR and CLAMP and keeps the anisotropy and the LOD bias, as GL's copy" );

	const d3d12TextureSurface_t * big = store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 1280, 720 );
	Check( big != nullptr && big->width == 1280 && big->height == 720 && big->levels == 1, "another size: a new one-level surface" );
	Check( texture.spare.resource.Get() == created && store.CopySurfacesThisFrame() == 1, "the created surface is the spare" );
	Check( texture.copiedResized && !texture.IncompleteCopy() && store.SampledView( color, textureKind_t::TEX_2D ) == texture.surface.srv,
		"a resized copy under LINEAR is complete: it samples its surface" );
	store.SetSampler( color, trilinear );
	Check( texture.IncompleteCopy() && store.SampledView( color, textureKind_t::TEX_2D ) == store.Fallback( textureKind_t::TEX_2D ),
		"a mipmap filter on a resized copy: GL's incomplete texture reads black (T6)" );
	store.SetSampler( color, { samplerFilter_t::LINEAR_MIP_NEAREST, samplerAddress_t::CLAMP, 1.0f, 0.0f } );
	Check( texture.IncompleteCopy(), "LINEAR_MIP_NEAREST reads the mips too" );
	store.SetSampler( color, POINT_CLAMP );
	Check( !texture.IncompleteCopy(), "NEAREST reads level 0 only" );

	const ID3D12Resource * bigResource = texture.surface.resource.Get();
	Check( store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 960, 540 ) != nullptr && texture.spare.resource.Get() == bigResource
			&& store.CopySurfacesThisFrame() == 2,
		"a third size: a new surface, the last one is the spare and the created one is buried" );
	const ID3D12Resource * smallResource = texture.surface.resource.Get();
	for ( int i = 0; i < 3; i++ ) {
		static_cast<void>( store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 1280, 720 ) );
		Check( texture.surface.resource.Get() == bigResource && texture.spare.resource.Get() == smallResource, "the spare swaps in" );
		static_cast<void>( store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 960, 540 ) );
		Check( texture.surface.resource.Get() == smallResource && texture.spare.resource.Get() == bigResource, "and back" );
	}
	Check( store.CopySurfacesThisFrame() == 2, "resolution scaling between two sizes creates nothing (P1)" );
	Check( store.Bytes() == bytesBefore + texture.surface.bytes + texture.spare.bytes + store.Get( depth ).surface.bytes,
		"the bytes count both surfaces, not the buried one" );
	static_cast<void>( store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 16, 16 ) );
	Check( texture.surface.levels == 1 && !texture.copiedResized, "the creation size again, after a third size: a one-level surface, complete" );
	store.ResetFrameCounters();
	Check( store.CopySurfacesThisFrame() == 0, "the frame counter restarts" );

	const d3d12TextureSurface_t * depthTarget = store.PrepareCopyTarget( depth, d3d12CopyKind_t::DEPTH, 32, 24 );
	Check( depthTarget != nullptr && depthTarget->rtv.IsValid() && depthTarget->width == 32 && depthTarget->height == 24,
		"a depth copy target has an RTV for the depth-copy pass" );
	Check( store.Get( depth ).sampler == D3D12_PackSampler( POINT_CLAMP ), "a depth copy keeps the sampler, as GL's copy" );
	printf( "  three warnings follow: copies into the wrong kind of texture\n" );
	Check( store.PrepareCopyTarget( depth, d3d12CopyKind_t::COLOR, 8, 8 ) == nullptr, "a depth texture is no colour copy target" );
	Check( store.PrepareCopyTarget( color, d3d12CopyKind_t::DEPTH, 8, 8 ) == nullptr, "a colour texture is no depth copy target" );
	const textureHandle_t cube = store.Create( Opts( FMT_RGBA8, 4, 4, 1, TT_CUBIC ), textureRole_t::COLOR_COPY, POINT_CLAMP, "cube" );
	Check( store.PrepareCopyTarget( cube, d3d12CopyKind_t::COLOR, 4, 4 ) == nullptr, "a cube is no copy target" );
	Check( store.PrepareCopyTarget( textureHandle_t::NONE, d3d12CopyKind_t::COLOR, 8, 8 ) == nullptr, "NONE" );
	Check( store.PrepareCopyTarget( color, d3d12CopyKind_t::COLOR, 0, 8 ) == nullptr, "an empty box" );

	store.Destroy( color );
	store.Destroy( depth );
	store.Destroy( cube );
	Check( store.Bytes() == bytesBefore, "Destroy buries both surfaces" );
	gpu->WaitIdle();
	CheckNoLayerErrors( *gpu );
}

// The context's copy path over a test GPU: a SIZE x SIZE scene target, the internal passes and the screen
// copies. The context's List() gives a new list the heaps and the root signature; here Bind() does, before a pass.
class idTestCopies {
public:
	static constexpr int SIZE = 64;
	struct box_t {
		int x, y, width, height;
	};
	// inside, the whole scene, past the right and top, past the left and bottom (GL's coordinates)
	static constexpr std::array<box_t, 4> BOXES = { { { 5, 3, 20, 11 }, { 0, 0, SIZE, SIZE }, { 50, 40, 30, 30 }, { -6, -2, 16, 12 } } };

	explicit idTestCopies( idTestGpu & gpu );
	~idTestCopies();
	idTestCopies( const idTestCopies & ) = delete;
	idTestCopies & operator=( const idTestCopies & ) = delete;
	[[nodiscard]] bool Ready() const { return ready; }
	void Bind();
	// The scene colour: a different RGBA per pixel (an upload).
	void FillColor();
	[[nodiscard]] uint32 ColorAt( int column, int row ) const; // what FillColor wrote, R | G << 8 | B << 16 | A << 24
	// The scene depth: a different value per 4 x 4 block (clears).
	void FillDepth();
	[[nodiscard]] static float DepthAt( int column, int row );
	// Level 0 of a single-sample texture as 32-bit texels, rows in memory order.
	[[nodiscard]] std::vector<uint32> Read( ID3D12Resource & resource, d3d12ResourceState_t & state );
	[[nodiscard]] static bool InScene( int column, int row ) { return column >= 0 && row >= 0 && column < SIZE && row < SIZE; }

	idTestGpu & gpu;
	idD3D12HlslCompiler hlslCompiler;
	idD3D12RootSignature root;
	idD3D12DescriptorPool dsvPool;
	idD3D12UploadPages constants;
	idD3D12SceneTarget scene;
	idD3D12InternalPasses passes;
	idD3D12ScreenCopies copies;
	idD3D12Readback readback;

private:
	bool ready = false;
};

idTestCopies::idTestCopies( idTestGpu & owner ) : gpu( owner ),
												  hlslCompiler( owner.library, RepoReader(), false ),
												  root( owner.device, owner.library ),
												  dsvPool( owner.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV ),
												  constants( owner.device, 1 << 20, L"test constants page" ),
												  scene( owner.device, owner.graveyard, owner.srvPool, owner.rtvPool, dsvPool ),
												  passes( owner.device, root, hlslCompiler, owner, owner.barriers, owner.uploader, constants, owner.samplers, owner.srvPool ),
												  copies( owner, owner.barriers, scene, owner.textures, passes, owner.rtvPool ),
												  readback( owner.device, owner, owner.barriers, owner.graveyard ) {
	if ( !gpu.textures.Fallback( textureKind_t::TEX_2D ).IsValid() ) {
		gpu.textures.CreateDefaults();
	}
	if ( !root.Get() ) {
		Check( false, "the root signature" );
		return;
	}
	scene.Create( SIZE, SIZE );
	passes.CreateDefaults();
	ready = Check( scene.Color().resource && scene.Depth().resource, "the scene target" );
}

idTestCopies::~idTestCopies() {
	if ( !gpu.device.IsLost() ) {
		gpu.WaitIdle();
	}
}

void idTestCopies::Bind() {
	ID3D12GraphicsCommandList4 & list = gpu.List();
	ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
	list.SetDescriptorHeaps( 2, heaps );
	list.SetGraphicsRootSignature( root.Get() );
}

[[nodiscard]] uint32 ScenePattern( int column, int row ) {
	const uint32 r = static_cast<uint32>( column * 4 );
	const uint32 g = static_cast<uint32>( row * 4 );
	const uint32 b = static_cast<uint32>( ( column * 7 + row * 3 ) & 0xFF );
	const uint32 a = static_cast<uint32>( ( 255 - column - row * 2 ) & 0xFF );
	return r | ( g << 8 ) | ( b << 16 ) | ( a << 24 );
}

uint32 idTestCopies::ColorAt( int column, int row ) const {
	return ScenePattern( column, row );
}

float idTestCopies::DepthAt( int column, int row ) {
	return static_cast<float>( ( row / 4 ) * ( SIZE / 4 ) + column / 4 + 1 ) / 257.0f;
}

// ScenePattern into the RGBA8 scene colour, rows in GL order.
void FillScenePattern( idTestGpu & gpu, idD3D12SceneTarget & scene ) {
	idD3D12SceneTarget::surface_t & color = scene.Color();
	const D3D12_RESOURCE_DESC desc = color.resource->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed = {};
	UINT rows = 0;
	UINT64 total = 0;
	gpu.device.Get().GetCopyableFootprints( &desc, 0, 1, 0, &placed, &rows, nullptr, &total );
	const std::optional<d3d12UploadSpan_t> span = gpu.uploader.Stage( total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT );
	if ( !Check( span.has_value(), "staging for the scene pattern" ) ) {
		return;
	}
	for ( int row = 0; row < static_cast<int>( rows ); row++ ) {
		for ( int column = 0; column < static_cast<int>( desc.Width ); column++ ) {
			const uint32 texel = ScenePattern( column, row );
			memcpy( span->cpu + static_cast<size_t>( row ) * placed.Footprint.RowPitch + column * 4, &texel, 4 );
		}
	}
	gpu.uploader.TextureRegion( *color.resource.Get(), color.state, 0, *span, placed.Footprint, rows );
}

void idTestCopies::FillColor() {
	FillScenePattern( gpu, scene );
}

void idTestCopies::FillDepth() {
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	gpu.barriers.Flush();
	for ( int row = 0; row < SIZE; row += 4 ) {
		for ( int column = 0; column < SIZE; column += 4 ) {
			const D3D12_RECT rect = { column, row, column + 4, row + 4 };
			gpu.List().ClearDepthStencilView( scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, DepthAt( column, row ), 0, 1, &rect );
		}
	}
}

// Level 0 of a single-sample texture as 32-bit texels, rows in memory order; waits for the GPU.
// Level 0 as texels of sizeof( T ) bytes, rows in memory order.
template<typename T = uint32>
[[nodiscard]] std::vector<T> ReadTexels( idTestGpu & gpu, ID3D12Resource & resource, d3d12ResourceState_t & state ) {
	const D3D12_RESOURCE_DESC desc = resource.GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT rows = 0;
	UINT64 total = 0;
	gpu.device.Get().GetCopyableFootprints( &desc, 0, 1, 0, &footprint, &rows, nullptr, &total );
	const idComPtr<ID3D12Resource> buffer = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST,
		L"test copy readback" );
	if ( !Check( buffer != nullptr, "the readback buffer" ) ) {
		return {};
	}
	gpu.barriers.Transition( resource, state, D3D12_RESOURCE_STATE_COPY_SOURCE );
	gpu.barriers.Flush();
	D3D12_TEXTURE_COPY_LOCATION destination = {};
	destination.pResource = buffer.Get();
	destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	destination.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION source = {};
	source.pResource = &resource;
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	gpu.List().CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
	gpu.WaitIdle();

	const size_t width = static_cast<size_t>( desc.Width );
	std::vector<T> texels( width * rows );
	const D3D12_RANGE everything = { 0, static_cast<SIZE_T>( total ) };
	void * mapped = nullptr;
	if ( gpu.device.Check( buffer->Map( 0, &everything, &mapped ), "Map (test copy readback)" ) ) {
		for ( UINT row = 0; row < rows; row++ ) {
			memcpy( &texels[row * width], static_cast<const byte *>( mapped ) + static_cast<size_t>( row ) * footprint.Footprint.RowPitch, width * sizeof( T ) );
		}
		const D3D12_RANGE nothingWritten = { 0, 0 };
		buffer->Unmap( 0, &nothingWritten );
	}
	return texels;
}

std::vector<uint32> idTestCopies::Read( ID3D12Resource & resource, d3d12ResourceState_t & state ) {
	return ReadTexels( gpu, resource, state );
}

// Every box into one texture, which takes the box's size: texel (c, r) is the scene pixel (x + c, y + r),
// GL's row order, and the same as idD3D12Readback reads from the scene. Texels off the scene are undefined.
void CopyColorBoxes( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 16, 16, 5 ), textureRole_t::COLOR_COPY,
		{ samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::REPEAT, 1.0f, 0.0f }, "_currentRender" );
	if ( !Check( handle != textureHandle_t::NONE, "Create" ) ) {
		return;
	}
	fixture.FillColor();
	for ( const idTestCopies::box_t & box : idTestCopies::BOXES ) {
		fixture.copies.Color( handle, box.x, box.y, box.width, box.height );
		d3d12TextureSurface_t & surface = gpu.textures.Get( handle ).surface;
		const std::vector<uint32> texels = fixture.Read( *surface.resource.Get(), surface.state );
		std::vector<byte> rgb( static_cast<size_t>( box.width ) * box.height * 3 );
		idD3D12SceneTarget::surface_t & color = fixture.scene.Color();
		fixture.readback.Read( *color.resource.Get(), color.state, box.x, box.y, box.width, box.height, rgb.data(), false );
		if ( !Check( surface.width == box.width && surface.height == box.height && texels.size() == rgb.size() / 3,
				 va( "the texture is the box's %d x %d", box.width, box.height ) ) ) {
			continue;
		}
		int wrong = 0;
		int unlikeReadback = 0;
		int compared = 0;
		for ( int row = 0; row < box.height; row++ ) {
			for ( int column = 0; column < box.width; column++ ) {
				if ( !idTestCopies::InScene( box.x + column, box.y + row ) ) {
					continue;
				}
				const size_t at = static_cast<size_t>( row ) * box.width + column;
				const uint32 texel = texels[at];
				wrong += ( texel != fixture.ColorAt( box.x + column, box.y + row ) ) ? 1 : 0;
				const uint32 read = rgb[at * 3] | ( rgb[at * 3 + 1] << 8 ) | ( rgb[at * 3 + 2] << 16 );
				unlikeReadback += ( ( texel & 0xFFFFFF ) != read ) ? 1 : 0;
				compared++;
			}
		}
		Check( compared > 0 && wrong == 0, va( "box %d %d %d x %d: %d of %d texels are not the scene pixel of their GL row", box.x, box.y, box.width, box.height, wrong, compared ) );
		Check( unlikeReadback == 0, va( "box %d %d %d x %d: %d texels unlike the readback", box.x, box.y, box.width, box.height, unlikeReadback ) );
	}
	const idD3D12ScreenCopies::stats_t stats = fixture.copies.TakeStats();
	Check( stats.color == static_cast<int>( idTestCopies::BOXES.size() ) && stats.depth == 0, "the copies are counted" );
	gpu.textures.Destroy( handle );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// r_d3d12UncompressedTargets: every colour surface allows simultaneous access and begins each list in COMMON; the
// copies above and the clears of the HDR scene, the G-buffer and the light target keep the layer silent.
void UncompressedTargets( idTestGpu & gpu ) {
	gpu.device.SetUncompressedTargets( true );
	CopyColorBoxes( gpu );
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	idD3D12SceneTarget & scene = fixture.scene;
	scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( scene.EnsureGBuffer() && scene.EnsureLights(), "the G-buffer and the light target" ) ) {
		return;
	}
	const D3D12_RECT rect = { 0, 0, scene.Width(), scene.Height() };
	scene.ClearGBuffer( gpu.barriers, gpu.List(), rect );
	scene.ClearLights( gpu.barriers, gpu.List(), rect );
	gpu.SubmitChunk();
	std::vector<idD3D12SceneTarget::surface_t *> surfaces = { &scene.Color(), &scene.Color( true ), &scene.Lights() };
	for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
		surfaces.push_back( &scene.GBuffer( i ) );
	}
	size_t shared = 0;
	for ( const idD3D12SceneTarget::surface_t * surface : surfaces ) {
		const bool simultaneous = ( surface->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS ) != 0;
		shared += ( simultaneous && surface->state.decays ) ? 1 : 0;
	}
	Check( shared == surfaces.size(), va( "%zu of %zu colour surfaces allow simultaneous access and decay", shared, surfaces.size() ) );
	idD3D12SceneTarget::surface_t & albedo = scene.GBuffer( 3 );
	const std::vector<uint32> texels = fixture.Read( *albedo.resource.Get(), albedo.state );
	size_t lit = 0;
	for ( const uint32 texel : texels ) {
		lit += ( texel != 0 ) ? 1 : 0;
	}
	Check( !texels.empty() && lit == 0, va( "the albedo keeps its clear into the next list: %zu texels not zero", lit ) );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The depth-copy pass: texel (c, r) holds the depth of scene pixel (x + c, y + r) as the float of its 24 bits,
// 0 off the scene; the 24 bits are read back as well.
void CopyDepthBoxes( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const textureHandle_t handle = gpu.textures.Create( Opts( FMT_DEPTH, 16, 16, 1 ), textureRole_t::DEPTH_COPY, POINT_CLAMP, "_currentDepth" );
	if ( !Check( handle != textureHandle_t::NONE, "Create" ) ) {
		return;
	}
	fixture.FillDepth();
	idD3D12SceneTarget::surface_t & depth = fixture.scene.Depth();
	std::vector<uint32> written = fixture.Read( *depth.resource.Get(), depth.state );
	for ( uint32 & value : written ) {
		value &= 0xFFFFFFu;
	}
	constexpr double STEPS = 16777215.0;
	double maxSteps = 0.0;
	for ( const idTestCopies::box_t & box : idTestCopies::BOXES ) {
		fixture.Bind();
		fixture.copies.Depth( handle, box.x, box.y, box.width, box.height );
		d3d12TextureSurface_t & surface = gpu.textures.Get( handle ).surface;
		const std::vector<uint32> texels = fixture.Read( *surface.resource.Get(), surface.state );
		if ( !Check( surface.width == box.width && surface.height == box.height && texels.size() == static_cast<size_t>( box.width ) * box.height,
				 va( "the texture is the box's %d x %d", box.width, box.height ) ) ) {
			continue;
		}
		int wrong = 0;
		int unlikeWritten = 0;
		int offScene = 0;
		for ( int row = 0; row < box.height; row++ ) {
			for ( int column = 0; column < box.width; column++ ) {
				const int px = box.x + column;
				const int py = box.y + row;
				const float value = std::bit_cast<float>( texels[static_cast<size_t>( row ) * box.width + column] );
				if ( !idTestCopies::InScene( px, py ) ) {
					offScene += ( value != 0.0f ) ? 1 : 0;
					continue;
				}
				wrong += ( std::fabs( static_cast<double>( value ) - idTestCopies::DepthAt( px, py ) ) > 1.0 / STEPS ) ? 1 : 0;
				if ( !written.empty() ) {
					// a float holds 24 bits near 1 only to half a step, and AMD converts R24 to float within one ulp
					const double steps = std::fabs( value * STEPS - written[static_cast<size_t>( py ) * idTestCopies::SIZE + px] );
					maxSteps = Max( maxSteps, steps );
					unlikeWritten += ( steps > 1.0 ) ? 1 : 0;
				}
			}
		}
		Check( wrong == 0, va( "box %d %d %d x %d: %d texels are not the depth of their GL row", box.x, box.y, box.width, box.height, wrong ) );
		Check( unlikeWritten == 0, va( "box %d %d %d x %d: %d texels are not the 24 bits read back", box.x, box.y, box.width, box.height, unlikeWritten ) );
		Check( offScene == 0, va( "box %d %d %d x %d: %d texels off the scene are not 0", box.x, box.y, box.width, box.height, offScene ) );
	}
	if ( !written.empty() ) {
		printf( "  the copy is at most %.3f D24 steps from the 24 bits read back\n", maxSteps );
	}

	// shaders read the copy as R R R 1, like GL's depth texture
	idTestSampler sampler( gpu );
	if ( sampler.Ready() ) {
		gpu.textures.MakeReadable( handle );
		const idTestCopies::box_t & last = idTestCopies::BOXES.back();
		const std::array<idVec4, 1> centre = { idVec4( ( 8 + 0.5f ) / last.width, ( 5 + 0.5f ) / last.height, 0.0f, 0.0f ) };
		const std::vector<idVec4> sampled = sampler.Sample( gpu.textures.SampledView( handle, textureKind_t::TEX_2D ), textureKind_t::TEX_2D,
			SamplerOf( samplerFilter_t::NEAREST, samplerAddress_t::CLAMP ), centre );
		const float expected = idTestCopies::DepthAt( last.x + 8, last.y + 5 );
		Check( !sampled.empty() && Near( sampled[0], idVec4( expected, expected, expected, 1.0f ), 1.5f / 16777215.0f ),
			va( "sampled %s, depth %.7f", sampled.empty() ? "nothing" : Text( sampled[0] ), expected ) );
	}
	gpu.textures.Destroy( handle );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The path of d3d12_removeDevice on WARP with DRED (debug level 3): work in flight, RemoveDevice, every wait
// returns, the next failing call reports the loss, and the device stays lost. The runtime completes the lists of
// a device the application removes, so DRED has no unfinished one here; only a real GPU fault leaves one.
void Test_DeviceLoss() {
	auto library = idD3D12Library::Load();
	if ( !Check( library.has_value(), "idD3D12Library::Load" ) ) {
		return;
	}
	auto created = idD3D12Device::Create( *library, "warp", 3 );
	if ( !Check( created.has_value(), "idD3D12Device::Create( warp, 3 )" ) ) {
		return;
	}
	idTestGpu gpu( std::move( *library ), std::move( *created ), 4 << 20, d3d12BufferPlacement_t::UPLOAD );
	constexpr uint64 BYTES = 16 << 20;
	idComPtr<ID3D12Resource> from = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_STATE_COMMON, L"test loss from" );
	idComPtr<ID3D12Resource> to = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_STATE_COMMON, L"test loss to" );
	if ( !Check( from && to, "the buffers" ) ) {
		return;
	}
	for ( int i = 0; i < 16; i++ ) {
		gpu.List().CopyBufferRegion( to.Get(), 0, from.Get(), 0, BYTES );
	}
	const uint64 fence = gpu.SubmitChunk();
	Check( !gpu.device.IsLost(), "the device works before the removal" );
	gpu.device.RemoveDevice();
	gpu.WaitFor( fence ); // returns: a removed device completes every fence
	Check( gpu.queue.Waited() >= fence, "the wait for the work in flight returned" );
	Check( !gpu.device.Check( gpu.device.Get().GetDeviceRemovedReason(), "GetDeviceRemovedReason (test)" ), "the removed reason is a failure" );
	Check( gpu.device.IsLost(), "the device is lost" );
	gpu.WaitFor( gpu.SubmitChunk() );
	Check( gpu.device.IsLost(), "a submit and a wait after the loss return, the device stays lost" );
}

// The line ReportDred prints for a list: the names, the progress and the operation the GPU stopped before.
void Test_BreadcrumbText() {
	const D3D12_AUTO_BREADCRUMB_OP history[] = { D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT, D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED,
		D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER, D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED, D3D12_AUTO_BREADCRUMB_OP_ENDEVENT };
	UINT done = 2;
	D3D12_AUTO_BREADCRUMB_NODE node = {};
	node.pCommandListDebugNameA = "doom3 frame list";
	node.pCommandQueueDebugNameA = "doom3 direct queue";
	node.pLastBreadcrumbValue = &done;
	node.pCommandHistory = history;
	node.BreadcrumbCount = static_cast<UINT>( std::size( history ) );
	const idStr stopped = D3D12_BreadcrumbText( node );
	Check( stopped == "list doom3 frame list on doom3 direct queue: 2 of 5 operations done, stopped before ResourceBarrier", stopped.c_str() );
	done = node.BreadcrumbCount;
	node.pCommandListDebugNameA = nullptr;
	const idStr finished = D3D12_BreadcrumbText( node );
	Check( finished == "list (unnamed) on doom3 direct queue: 5 of 5 operations done, the last EndEvent", finished.c_str() );
	const D3D12_AUTO_BREADCRUMB_OP later[] = { static_cast<D3D12_AUTO_BREADCRUMB_OP>( 48 ) };
	node.pCommandHistory = later;
	node.BreadcrumbCount = 1;
	done = 0;
	const idStr unknown = D3D12_BreadcrumbText( node );
	Check( unknown == "list (unnamed) on doom3 direct queue: 0 of 1 operations done, stopped before operation 48", unknown.c_str() );
}

// R_SetColorMappings' ramp, in its float arithmetic.
[[nodiscard]] d3d12GammaRamp_t ColorMappings( float gamma, float brightness ) {
	d3d12GammaRamp_t ramp;
	const float invGamma = 1.0f / gamma;
	float j = 0.0f;
	for ( int i = 0; i < 256; i++, j += brightness ) {
		const int value = idMath::ClampInt( 0, 0xFFFF, idMath::Ftoi( 0xffff * pow( j / 255.0f, invGamma ) + 0.5f ) );
		ramp.red[i] = ramp.green[i] = ramp.blue[i] = static_cast<uint16>( value );
	}
	return ramp;
}

void Test_GammaIdentity() {
	Check( D3D12_GammaIsIdentity( D3D12_IdentityGamma() ), "i * 257 is the identity" );
	Check( D3D12_GammaIsIdentity( ColorMappings( 1.0f, 1.0f ) ), "r_gamma 1, r_brightness 1 (the defaults) build the identity" );
	Check( !D3D12_GammaIsIdentity( ColorMappings( 1.5f, 1.0f ) ), "r_gamma 1.5 is no identity" );
	Check( !D3D12_GammaIsIdentity( ColorMappings( 1.0f, 1.2f ) ), "r_brightness 1.2 is no identity" );
	d3d12GammaRamp_t ramp = D3D12_IdentityGamma();
	ramp.green[100] = static_cast<uint16>( 100 * 257 + 128 );
	Check( D3D12_GammaIsIdentity( ramp ), "a value that still rounds to its byte keeps the identity" );
	ramp.green[100] = static_cast<uint16>( 100 * 257 + 129 );
	Check( !D3D12_GammaIsIdentity( ramp ), "one value that rounds to the next byte, in one channel, is no identity" );
}

// The present blit into a stand-in back buffer: rows flipped, the bytes exact under an identity ramp, each colour
// channel through its LUT under r_gamma 1.5 and alpha kept.
void PresentBlitRamps( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	constexpr int SIZE = idTestCopies::SIZE;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = SIZE;
	desc.Height = SIZE;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = idD3D12SwapChain::FORMAT;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	idComPtr<ID3D12Resource> back;
	if ( !Check( SUCCEEDED( gpu.device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
					 IID_PPV_ARGS( &back ) ) ),
			 "the stand-in back buffer" ) ) {
		return;
	}
	d3d12ResourceState_t backState;
	backState.current = D3D12_RESOURCE_STATE_RENDER_TARGET;
	const d3d12Descriptor_t rtv = gpu.rtvPool.Allocate();
	gpu.device.Get().CreateRenderTargetView( back.Get(), nullptr, gpu.rtvPool.Cpu( rtv ) );
	fixture.FillColor();

	const d3d12GammaRamp_t identity = ColorMappings( 1.0f, 1.0f );
	const d3d12GammaRamp_t gamma = ColorMappings( 1.5f, 1.0f );
	const struct {
		const char * name;
		const d3d12GammaRamp_t * ramp;
	} RAMPS[] = { { "identity", &identity }, { "r_gamma 1.5", &gamma }, { "identity again", &identity } };
	for ( const auto & step : RAMPS ) {
		fixture.passes.SetGamma( *step.ramp );
		Check( fixture.passes.GammaIsIdentity() == ( step.ramp == &identity ), va( "%s: GammaIsIdentity", step.name ) );
		idD3D12SceneTarget::surface_t & source = fixture.scene.Color();
		gpu.barriers.Transition( *source.resource.Get(), source.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
		gpu.barriers.Transition( *back.Get(), backState, D3D12_RESOURCE_STATE_RENDER_TARGET );
		fixture.Bind();
		fixture.passes.PresentBlit( source.srv, gpu.rtvPool.Cpu( rtv ), SIZE, SIZE );
		const std::vector<uint32> texels = fixture.Read( *back.Get(), backState );
		if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, va( "%s: the back buffer is read", step.name ) ) ) {
			continue;
		}
		int wrong = 0;
		int offByOne = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const uint32 scene = fixture.ColorAt( column, SIZE - 1 - row ); // back buffer row 0 is the top of the screen
				const uint32 shown = texels[static_cast<size_t>( row ) * SIZE + column];
				for ( int channel = 0; channel < 4; channel++ ) {
					const uint32 in = ( scene >> ( channel * 8 ) ) & 0xFF;
					const std::array<uint16, 256> & lut = ( channel == 0 ) ? step.ramp->red : ( ( channel == 1 ) ? step.ramp->green : step.ramp->blue );
					const uint32 expected = ( channel == 3 ) ? in : ( lut[in] * 255u + 32767u ) / 65535u;
					const int delta = std::abs( static_cast<int>( ( shown >> ( channel * 8 ) ) & 0xFF ) - static_cast<int>( expected ) );
					wrong += ( delta > 1 || ( delta == 1 && step.ramp == &identity ) ) ? 1 : 0;
					offByOne += ( delta == 1 ) ? 1 : 0;
				}
			}
		}
		Check( wrong == 0, va( "%s: %d channels unlike the scene through the ramp (%d off by one)", step.name, wrong, offByOne ) );
	}
	gpu.WaitIdle();
	gpu.rtvPool.Free( rtv );
	CheckNoLayerErrors( gpu );
}

// The present blit of a float output into a stand-in HDR10 back buffer: the nits of each texel, cut at the peak,
// as ST 2084 over Rec.2020 in 10 bits, rows flipped.
void PresentBlitHdr10( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	constexpr int SIZE = idTestCopies::SIZE;
	idD3D12SceneTarget & scene = fixture.scene;
	scene.Create( SIZE, SIZE, true );
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = SIZE;
	desc.Height = SIZE;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = idD3D12SwapChain::HDR10_FORMAT;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	idComPtr<ID3D12Resource> back;
	if ( !Check( SUCCEEDED( gpu.device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
					 IID_PPV_ARGS( &back ) ) ),
			 "the stand-in HDR10 back buffer" ) ) {
		return;
	}
	d3d12ResourceState_t backState;
	backState.current = D3D12_RESOURCE_STATE_RENDER_TARGET;
	const d3d12Descriptor_t rtv = gpu.rtvPool.Allocate();
	gpu.device.Get().CreateRenderTargetView( back.Get(), nullptr, gpu.rtvPool.Cpu( rtv ) );

	// memory rows: an overbright colour that the peak cuts below, UI white above
	const float colors[2][4] = { { 2.5f, 0.5f, 0.25f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
	idD3D12SceneTarget::surface_t & source = scene.Color();
	gpu.barriers.Transition( *source.resource.Get(), source.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
	gpu.barriers.Flush();
	fixture.Bind();
	fixture.passes.MaskedClear( scene.Rtv( false ), scene.OutputId( false ), { 0, 0, SIZE, SIZE / 2 }, colors[0], 0xF );
	fixture.passes.MaskedClear( scene.Rtv( false ), scene.OutputId( false ), { 0, SIZE / 2, SIZE, SIZE / 2 }, colors[1], 0xF );
	gpu.barriers.Transition( *source.resource.Get(), source.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
	gpu.barriers.Transition( *back.Get(), backState, D3D12_RESOURCE_STATE_RENDER_TARGET );
	const d3d12Hdr10_t hdr10 = { 200.0f, 1000.0f };
	fixture.passes.PresentBlit( source.srv, gpu.rtvPool.Cpu( rtv ), SIZE, SIZE, &hdr10 );
	const std::vector<uint32> texels = ReadTexels<uint32>( gpu, *back.Get(), backState );
	if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the HDR10 back buffer is read" ) ) {
		return;
	}
	float expected[2][3];
	for ( int i = 0; i < 2; i++ ) {
		float nits[3];
		for ( int channel = 0; channel < 3; channel++ ) {
			nits[channel] = Min( R_SRGBToLinear( colors[i][channel] ) * hdr10.uiWhiteNits, hdr10.peakNits );
		}
		for ( int channel = 0; channel < 3; channel++ ) {
			const float * row = R_REC709_TO_REC2020[channel];
			expected[i][channel] = R_NitsToPQ( row[0] * nits[0] + row[1] * nits[1] + row[2] * nits[2] ) * 1023.0f;
		}
	}
	int wrong = 0;
	float worst = 0.0f;
	for ( int row = 0; row < SIZE; row++ ) {
		const float * want = expected[( row < SIZE / 2 ) ? 1 : 0]; // back buffer row 0 is the top of the screen
		for ( int column = 0; column < SIZE; column++ ) {
			const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column];
			for ( int channel = 0; channel < 3; channel++ ) {
				const float delta = idMath::Fabs( static_cast<float>( ( texel >> ( channel * 10 ) ) & 0x3FF ) - want[channel] );
				worst = Max( worst, delta );
				wrong += ( delta > 1.5f ) ? 1 : 0; // the dither's half step and the GPU's pow
			}
		}
	}
	Check( wrong == 0, va( "%d channels are not ST 2084 of the texel's nits in Rec.2020 (worst %.2f of 1023; white wants %.1f, the cut red %.1f)", wrong, worst, expected[1][0], expected[0][0] ) );
	Check( expected[1][0] > 590.0f && expected[1][0] < 600.0f, "200 nits is ST 2084 code 594 of 1023" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The output as RGBA16F: a masked clear under its id writes values above 1, a colour copy of it is a float
// surface in the output's encoding, and the readback cuts at white.
void OutputFloatTarget( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	constexpr int SIZE = idTestCopies::SIZE;
	idD3D12SceneTarget & scene = fixture.scene;
	scene.Create( SIZE, SIZE, true );
	const d3d12TargetId_t id = scene.OutputId( true );
	idD3D12SceneTarget::surface_t & color = scene.Color();
	if ( !Check( scene.OutputFloat() && color.resource && color.resource->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT
				 && id.value == d3d12TargetId_t::OUTPUT_FLOAT && id == scene.OutputId( false ),
			 "the float output: an RGBA16F colour with one id for both views" ) ) {
		return;
	}
	gpu.barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
	gpu.barriers.Flush();
	const float black[4] = {};
	gpu.List().ClearRenderTargetView( scene.Rtv( false ), black, 0, nullptr );
	fixture.Bind();
	const float bright[4] = { 2.5f, 0.5f, 0.25f, 1.0f };
	constexpr uint8 RGB = 0x7;
	fixture.passes.MaskedClear( scene.Rtv( true ), id, { 0, 0, SIZE, SIZE / 2 }, bright, RGB );

	const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, SIZE, SIZE, 1 ), textureRole_t::COLOR_COPY,
		{ samplerFilter_t::LINEAR, samplerAddress_t::CLAMP, 1.0f, 0.0f }, "_currentRender" );
	if ( !Check( handle != textureHandle_t::NONE, "Create" ) ) {
		return;
	}
	fixture.copies.Color( handle, 0, 0, SIZE, SIZE );
	d3d12TextureSurface_t & surface = gpu.textures.Get( handle ).surface;
	Check( surface.Float() && !surface.Linear() && !gpu.textures.IsLinear( handle ) && surface.copy == d3d12CopyColor_t::FLOAT_GAMMA,
		"a copy of the float output: a float surface, not linear" );
	using half4_t = std::array<uint16, 4>;
	const std::vector<half4_t> texels = ReadTexels<half4_t>( gpu, *surface.resource.Get(), surface.state );
	std::vector<byte> rgb( static_cast<size_t>( SIZE ) * SIZE * 3 );
	fixture.readback.Read( *color.resource.Get(), color.state, 0, 0, SIZE, SIZE, rgb.data(), false );
	if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the copy is read" ) ) {
		return;
	}
	const half4_t cleared = { F32toF16( bright[0] ), F32toF16( bright[1] ), F32toF16( bright[2] ), 0 };
	const byte clearedBytes[3] = { 255, 128, 64 };
	int wrong = 0;
	int wrongBytes = 0;
	for ( int row = 0; row < SIZE; row++ ) {
		for ( int column = 0; column < SIZE; column++ ) {
			const size_t at = static_cast<size_t>( row ) * SIZE + column;
			const bool inside = row < SIZE / 2;
			wrong += ( texels[at] != ( inside ? cleared : half4_t{} ) ) ? 1 : 0;
			for ( int channel = 0; channel < 3; channel++ ) {
				wrongBytes += ( rgb[at * 3 + channel] != ( inside ? clearedBytes[channel] : 0 ) ) ? 1 : 0;
			}
		}
	}
	Check( wrong == 0, va( "%d texels of the copy are not the clear's values, 2.5 among them, with the masked alpha kept", wrong ) );
	Check( wrongBytes == 0, va( "%d bytes of the readback are not the output cut at white", wrongBytes ) );

	ID3D12Resource * const copied = surface.resource.Get();
	const d3d12TextureSurface_t * linear = gpu.textures.PrepareCopyTarget( handle, d3d12CopyKind_t::COLOR, SIZE, SIZE, d3d12CopyColor_t::FLOAT_LINEAR );
	Check( linear != nullptr && linear->resource.Get() == copied && gpu.textures.IsLinear( handle ),
		"a copy of the HDR scene takes the same float surface, as a linear one" );
	gpu.textures.Destroy( handle );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// ---- the draw recorder --------------------------------------------------------------------------------------

// The recorder over a test GPU, on a SIZE x SIZE scene target, with a buffer store of its own in the FRAME placement
// under test. The context's List() gives a new list the heaps, the root signature and an empty bound state; here NewList() does.
class idTestRecorder {
public:
	static constexpr int SIZE = 64;

	idTestRecorder( idTestGpu & gpu, d3d12BufferPlacement_t framePlacement );
	~idTestRecorder();
	idTestRecorder( const idTestRecorder & ) = delete;
	idTestRecorder & operator=( const idTestRecorder & ) = delete;
	[[nodiscard]] bool Ready() const { return ready; }
	// Both stages of base/shaders/<name>.hlsl (or its SKINNED variant), linked into the library; NONE when they do not build.
	[[nodiscard]] programHandle_t Program( const char * name );
	void NewList();
	void NextList() {
		gpu.SubmitChunk();
		NewList();
	} // a chunk boundary, as r_d3d12SubmitDraws makes one
	[[nodiscard]] std::vector<uint32> ReadColor(); // ends the pass and waits; rows in GL order

	idTestGpu & gpu;
	idD3D12HlslCompiler hlslCompiler;
	idD3D12RootSignature root;
	idD3D12DescriptorPool dsvPool;
	idD3D12UploadPages constants;
	idD3D12BufferStore buffers;
	idD3D12ShaderLibrary shaders;
	idD3D12PipelineFactory factory;
	idD3D12SceneTarget scene;
	idD3D12InternalPasses passes;
	idD3D12DrawRecorder recorder;

private:
	bool ready = false;
};

idTestRecorder::idTestRecorder( idTestGpu & owner, d3d12BufferPlacement_t framePlacement ) : gpu( owner ),
																							 hlslCompiler( owner.library, RepoReader(), false ),
																							 root( owner.device, owner.library ),
																							 dsvPool( owner.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV ),
																							 constants( owner.device, 1 << 20, L"test constants page" ),
																							 buffers( owner.device, owner.graveyard, owner.uploader, owner.barriers, framePlacement ),
																							 shaders( hlslCompiler, owner.graveyard ),
																							 factory( owner.device, root, nullptr, nullptr ),
																							 scene( owner.device, owner.graveyard, owner.srvPool, owner.rtvPool, dsvPool ),
																							 passes( owner.device, root, hlslCompiler, owner, owner.barriers, owner.uploader, constants, owner.samplers, owner.srvPool ),
																							 recorder( owner.device, owner, owner.barriers, scene, passes, factory, shaders, buffers, owner.textures, constants, owner.samplers ) {
	if ( !gpu.textures.Fallback( textureKind_t::TEX_2D ).IsValid() ) {
		gpu.textures.CreateDefaults();
	}
	if ( !root.Get() ) {
		Check( false, "the root signature" );
		return;
	}
	buffers.CreateDefaults();
	scene.Create( SIZE, SIZE );
	passes.CreateDefaults();
	ready = Check( scene.Color().resource && scene.Depth().resource && buffers.ZeroParms() != 0, "the scene target and the zero parms" );
}

idTestRecorder::~idTestRecorder() {
	if ( !gpu.device.IsLost() ) {
		gpu.WaitIdle();
	}
	buffers.DestroyAll();
	shaders.DestroyAll();
}

programHandle_t idTestRecorder::Program( const char * name ) {
	const auto vertex = RepoStage( hlslCompiler, name, shaderStageType_t::VERTEX );
	const auto fragment = RepoStage( hlslCompiler, name, shaderStageType_t::FRAGMENT );
	if ( !Check( vertex && fragment, va( "%s builds", name ) ) ) {
		return programHandle_t::NONE;
	}
	auto program = D3D12_LinkProgram( *vertex, &*fragment );
	if ( !Check( program.has_value(), va( "%s links", name ) ) ) {
		return programHandle_t::NONE;
	}
	return shaders.AddProgram( std::move( *program ) );
}

void idTestRecorder::NewList() {
	ID3D12GraphicsCommandList4 & list = gpu.List();
	ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
	list.SetDescriptorHeaps( 2, heaps );
	list.SetGraphicsRootSignature( root.Get() );
	recorder.NewList();
}

std::vector<uint32> idTestRecorder::ReadColor() {
	recorder.EndPass();
	idD3D12SceneTarget::surface_t & color = scene.Color();
	return ReadTexels( gpu, *color.resource.Get(), color.state );
}

// A quad per list from a FRAME set (vertices, indexes) in one placement, by color in black. A STAGED buffer decays
// to COMMON with every list, so it transitions again in the next one before the draw reads it.
void DrawFrameBuffers( idTestGpu & gpu, d3d12BufferPlacement_t placement ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr float HALF_WIDTH = 0.45f;
	constexpr float HALF_HEIGHT = 0.9f;
	constexpr std::array<float, 2> SHIFT = { -0.5f, 0.5f };

	idTestRecorder fixture( gpu, placement );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t program = fixture.Program( "color" );
	if ( !Check( fixture.shaders.FindProgram( program ) != nullptr, "color links" ) ) {
		return;
	}

	std::array<idDrawVert, 8> verts;
	constexpr float CORNERS[4][2] = { { -HALF_WIDTH, -HALF_HEIGHT }, { HALF_WIDTH, -HALF_HEIGHT }, { HALF_WIDTH, HALF_HEIGHT }, { -HALF_WIDTH, HALF_HEIGHT } };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz.Set( SHIFT[i / 4] + CORNERS[i % 4][0], CORNERS[i % 4][1], 0.0f );
	}
	constexpr std::array<triIndex_t, 12> INDEXES = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };

	fixture.NewList();
	const auto create = [&]( bufferType_t type, std::span<const std::byte> data ) {
		return fixture.buffers.Create( type, bufferUsage_t::FRAME, static_cast<int>( data.size() ), data.data() );
	};
	const bufferHandle_t vertexBuffer = create( bufferType_t::VERTEX, std::as_bytes( std::span( verts ) ) );
	const bufferHandle_t indexBuffer = create( bufferType_t::INDEX, std::as_bytes( std::span( INDEXES ) ) );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE, "the FRAME set" ) ) {
		return;
	}
	Check( fixture.buffers.Get( vertexBuffer ).placement == placement, va( "the vertices in %s", D3D12_PlacementName( placement ) ) );

	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f; // the identity: the positions are GL clip space
	}
	parms[RENDERPARM_COLOR].Set( 0.0f, 0.0f, 0.0f, 1.0f );
	renderLatch_t latch;
	latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	latch.program = program;
	renderLatch_t clearLatch = latch; // glClear obeys glDepthMask: this one writes depth
	clearLatch.stateBits = 0;
	clearDesc_t clear = {};
	clear.rect = latch.viewport;
	clear.color = clear.depth = clear.stencil = true;
	clear.colorWriteMask = 0xF;
	std::fill( std::begin( clear.rgba ), std::end( clear.rgba ), 1.0f );
	fixture.recorder.Clear( clearLatch, clear );

	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = LAYOUT_DRAW_VERT;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	fixture.recorder.Draw( latch, key, dc );
	fixture.NextList();
	dc.indexOffset = 6 * static_cast<int>( sizeof( triIndex_t ) );
	fixture.recorder.Draw( latch, key, dc );
	const d3d12DrawStats_t stats = fixture.recorder.TakeStats();
	Check( stats.draws == 2 && stats.skipped == 0, va( "two draws recorded (%d, %d skipped)", stats.draws, stats.skipped ) );

	const std::vector<uint32> texels = fixture.ReadColor();
	if ( Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the scene is read" ) ) {
		int wrong = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const float x = ( static_cast<float>( column ) + 0.5f ) * 2.0f / SIZE - 1.0f;
				const float y = ( static_cast<float>( row ) + 0.5f ) * 2.0f / SIZE - 1.0f;
				const bool covered = std::ranges::any_of( SHIFT, [&]( float shift ) { return idMath::Fabs( x - shift ) < HALF_WIDTH; } )
					&& idMath::Fabs( y ) < HALF_HEIGHT;
				wrong += ( texels[static_cast<size_t>( row ) * SIZE + column] != ( covered ? 0xFF000000u : 0xFFFFFFFFu ) ) ? 1 : 0;
			}
		}
		Check( wrong == 0, va( "%s: %d pixels unlike both quads, black over white", D3D12_PlacementName( placement ), wrong ) );
	}
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	CheckNoLayerErrors( gpu );
}

// texture.vfp over three stripes: a red, a green and no texture (the black fallback, R11), the last in a new list.
// The views and samplers come out of the heaps by the b3 indices of each draw.
void DrawBindless( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t program = fixture.Program( "texture" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( program );
	if ( !Check( linked != nullptr && linked->info.samplerMask == 1 && linked->info.cubeMask == 0, "texture samples slot 0, 2D" ) ) {
		return;
	}
	const auto texture = [&]( byte r, byte g, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		const byte texel[4] = { r, g, 0, 255 };
		gpu.textures.Upload( handle, 0, 0, 1, 1, texel, 0 );
		return handle;
	};
	const textureHandle_t red = texture( 255, 0, "test red" );
	const textureHandle_t green = texture( 0, 255, "test green" );

	constexpr int STRIPES = 3;
	std::array<idDrawVert, 4 * STRIPES> verts;
	std::array<triIndex_t, 6 * STRIPES> indexes;
	for ( int stripe = 0; stripe < STRIPES; stripe++ ) {
		const float left = -1.0f + 2.0f * stripe / STRIPES;
		const float right = left + 2.0f / STRIPES;
		const float corners[4][2] = { { left, -1.0f }, { right, -1.0f }, { right, 1.0f }, { left, 1.0f } };
		for ( int i = 0; i < 4; i++ ) {
			idDrawVert & vert = verts[stripe * 4 + i];
			vert.Clear();
			vert.xyz.Set( corners[i][0], corners[i][1], 0.0f );
			vert.SetTexCoord( 0.5f, 0.5f );
		}
		constexpr triIndex_t QUAD[6] = { 0, 1, 2, 0, 2, 3 };
		for ( int i = 0; i < 6; i++ ) {
			indexes[stripe * 6 + i] = static_cast<triIndex_t>( stripe * 4 + QUAD[i] );
		}
	}
	fixture.NewList();
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( indexes ) ), indexes.data() );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && red != textureHandle_t::NONE
				 && green != textureHandle_t::NONE,
			 "the buffers and the textures" ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	parms[RENDERPARM_TEXTUREMATRIX_S].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_TEXTUREMATRIX_T].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	parms[RENDERPARM_COLOR].Set( 1.0f, 1.0f, 1.0f, 1.0f );
	renderLatch_t latch;
	latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	latch.program = program;
	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = LAYOUT_DRAW_VERT;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const std::array<textureHandle_t, STRIPES> stripes = { red, green, textureHandle_t::NONE };
	for ( int stripe = 0; stripe < STRIPES; stripe++ ) {
		if ( stripe == STRIPES - 1 ) {
			fixture.NextList();
		}
		latch.textures[0][static_cast<size_t>( textureKind_t::TEX_2D )] = stripes[stripe];
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		fixture.recorder.Draw( latch, key, dc );
	}
	const d3d12DrawStats_t stats = fixture.recorder.TakeStats();
	Check( stats.draws == STRIPES && stats.resourceBinds == STRIPES && stats.unboundSlots == 1,
		va( "%d draws, %d resource binds, %d unbound", stats.draws, stats.resourceBinds, stats.unboundSlots ) );

	const std::vector<uint32> texels = fixture.ReadColor();
	if ( Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the scene is read" ) ) {
		constexpr std::array<uint32, STRIPES> EXPECTED = { 0xFF0000FFu, 0xFF00FF00u, 0xFF000000u };
		int wrong = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				wrong += ( texels[static_cast<size_t>( row ) * SIZE + column] != EXPECTED[static_cast<size_t>( ( column + 0.5f ) * STRIPES / SIZE )] ) ? 1 : 0;
			}
		}
		Check( wrong == 0, va( "%d pixels unlike red, green, black", wrong ) );
	}
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	gpu.textures.Destroy( red );
	gpu.textures.Destroy( green );
	CheckNoLayerErrors( gpu );
}

// The heat haze programs read the view's box of the scene, copied into _currentRender as RB_DrawViewInternal copies
// it, where their pixel lies (RB_WindowCoordParm): in the whole window, in the resolution scale's crop, which keeps
// the window's top (GL's y up), and in a crop off both edges. Without a deform each pixel takes its own back.
void HeatHazeViewports( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr uint32 CLEARED = 0xFF00FF00u; // green: no texel of ScenePattern
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	constexpr std::array<const char *, 3> NAMES = { "heatHaze", "heatHazeWithMask", "heatHazeWithMaskAndVertex" };
	std::array<programHandle_t, NAMES.size()> programs;
	for ( size_t i = 0; i < NAMES.size(); i++ ) {
		programs[i] = fixture.Program( NAMES[i] );
		if ( programs[i] == programHandle_t::NONE ) {
			return;
		}
	}
	const auto rect = []( int x1, int y1, int x2, int y2 ) {
		idScreenRect r;
		r.x1 = static_cast<short>( x1 );
		r.y1 = static_cast<short>( y1 );
		r.x2 = static_cast<short>( x2 );
		r.y2 = static_cast<short>( y2 );
		return r;
	};
	// CropRenderSize( 32, 40 ) of the window: x1 kept, y1 = y2 - 40 + 1
	const std::array<std::pair<idScreenRect, const char *>, 3> views = { { { rect( 0, 0, SIZE - 1, SIZE - 1 ), "the window" },
		{ rect( 0, SIZE - 40, 31, SIZE - 1 ), "the resolution scale's crop" },
		{ rect( 8, 4, 47, 39 ), "a crop off both edges" } } };

	const textureHandle_t copy = gpu.textures.Create( Opts( FMT_RGBA8, 16, 16, 1 ), textureRole_t::COLOR_COPY, POINT_CLAMP, "_currentRender" );
	const textureHandle_t flat = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test flat bump and mask" );
	const byte flatTexel[4] = { 255, 128, 255, 128 }; // mask xy 1, bump wy 0
	gpu.textures.Upload( flat, 0, 0, 1, 1, flatTexel, 0 );
	std::array<idDrawVert, 4> verts;
	const float corners[4][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
	for ( int i = 0; i < 4; i++ ) {
		verts[i].Clear();
		verts[i].xyz.Set( corners[i][0], corners[i][1], 0.0f );
		verts[i].SetTexCoord( 0.5f, 0.5f );
		verts[i].color[0] = verts[i].color[1] = verts[i].color[2] = verts[i].color[3] = 255; // the vertex mask
	}
	constexpr std::array<triIndex_t, 6> QUAD = { 0, 1, 2, 0, 2, 3 };
	fixture.NewList();
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( QUAD ) ), QUAD.data() );
	if ( !Check( copy != textureHandle_t::NONE && flat != textureHandle_t::NONE && vertexBuffer != bufferHandle_t::NONE
				 && indexBuffer != bufferHandle_t::NONE,
			 "the textures and the buffers" ) ) {
		return;
	}
	idD3D12ScreenCopies copies( gpu, gpu.barriers, fixture.scene, gpu.textures, fixture.passes, gpu.rtvPool );
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero ); // no scroll, no deform
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	for ( size_t p = 0; p < programs.size(); p++ ) {
		for ( const auto & [viewport, what] : views ) {
			const renderRect_t box = { viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() };
			fixture.recorder.EndPass();
			FillScenePattern( gpu, fixture.scene );
			copies.Color( copy, box.x, box.y, box.width, box.height );
			renderLatch_t latch;
			latch.viewport = { 0, 0, SIZE, SIZE };
			latch.scissor = latch.viewport;
			clearDesc_t clear = {};
			clear.rect = latch.viewport;
			clear.color = true;
			clear.colorWriteMask = 0xF;
			clear.rgba[1] = clear.rgba[3] = 1.0f;
			fixture.recorder.Clear( latch, clear );

			latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
			latch.viewport = box;
			latch.scissor = box;
			latch.program = programs[p];
			for ( int slot = 0; slot < 3; slot++ ) {
				latch.textures[slot][static_cast<size_t>( textureKind_t::TEX_2D )] = ( slot == 0 ) ? copy : flat;
			}
			parms[RENDERPARM_WINDOWCOORD] = RB_WindowCoordParm( viewport );
			pipelineKey_t key = {};
			key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
			key.layout = LAYOUT_DRAW_VERT;
			fixture.recorder.Draw( latch, key, dc );

			const std::vector<uint32> texels = fixture.ReadColor();
			fixture.NewList();
			if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the scene is read" ) ) {
				continue;
			}
			int wrong = 0;
			idStr first;
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const bool inside = column >= viewport.x1 && column <= viewport.x2 && row >= viewport.y1 && row <= viewport.y2;
					const uint32 expected = inside ? ScenePattern( column, row ) : CLEARED;
					const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column];
					if ( texel != expected && wrong++ == 0 ) {
						first = va( "(%d, %d) %08X, not %08X", column, row, texel, expected );
					}
				}
			}
			Check( wrong == 0, va( "%s, %s: %d pixels unlike their own scene pixel inside the viewport, cleared outside; first %s", NAMES[p], what, wrong, first.c_str() ) );
		}
	}
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	gpu.textures.Destroy( copy );
	gpu.textures.Destroy( flat );
	CheckNoLayerErrors( gpu );
}

static_assert( GLS_SoftParticleMode( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) == softParticleMode_t::COLOR
	&& GLS_SoftParticleMode( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE ) == softParticleMode_t::COLOR
	&& GLS_SoftParticleMode( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) == softParticleMode_t::COLOR
	&& GLS_SoftParticleMode( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) == softParticleMode_t::ALPHA
	&& GLS_SoftParticleMode( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA ) == softParticleMode_t::PREMULTIPLIED
	&& GLS_SoftParticleMode( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO ) == softParticleMode_t::FILTER
	&& GLS_SoftParticleMode( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_SRC_COLOR ) == softParticleMode_t::FILTER
	&& GLS_SoftParticleMode( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO ) == softParticleMode_t::NONE );

// texture_color_soft at window z 0.8 over a depth copy of eight row bands: the particle's own depth (fade 0), a quarter,
// half and three quarters of the fade depth behind it, twice, the far clear (past the plane of GL's infinite projection)
// and two z of the weapon's squeezed range (both fade 1); a column per GLS_SoftParticleMode. The bands are rows of the
// copy in GL's order, as the depth-copy pass writes them.
void SoftParticle( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int BANDS = 8;
	constexpr float PARTICLE_Z = 0.6f; // clip z: window z 0.8
	constexpr int MODES = 4;
	constexpr double NEAR_Z = 3.0;
	constexpr double FADE = 8.0; // the fade depth in view units
	constexpr double PROJECTION_Z = -0.999;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t program = fixture.Program( "texture_color_soft" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( program );
	if ( !Check( linked != nullptr && linked->info.samplerMask == 3 && linked->info.cubeMask == 0 && !linked->info.usesJoints,
			 "texture_color_soft reads 2D slots 0 and 1, no joints" ) ) {
		return;
	}
	const auto viewDepth = [&]( double windowZ ) {
		const double denominator = -PROJECTION_Z - ( windowZ * 2.0 - 1.0 );
		const bool weapon = windowZ * 2.0 - 1.0 <= 0.25 * -PROJECTION_Z;
		return ( denominator > 0.0 && !weapon ) ? 2.0 * NEAR_Z / denominator : 1e30;
	};
	const double particleDepth = 2.0 * NEAR_Z / ( -PROJECTION_Z - PARTICLE_Z );
	const auto windowZ = [&]( double depth ) {
		return static_cast<float>( ( -PROJECTION_Z - 2.0 * NEAR_Z / depth + 1.0 ) * 0.5 );
	};
	const std::array<float, BANDS> bandZ = { ( PARTICLE_Z + 1.0f ) * 0.5f, windowZ( particleDepth + 0.25 * FADE ), windowZ( particleDepth + 0.5 * FADE ),
		windowZ( particleDepth + 0.75 * FADE ), windowZ( particleDepth + 2.0 * FADE ), 1.0f, 0.5f, 0.6f };

	const textureHandle_t texel = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test particle" );
	constexpr byte TEXEL[4] = { 200, 100, 50, 204 };
	gpu.textures.Upload( texel, 0, 0, 1, 1, TEXEL, 0 );
	const textureHandle_t depth = gpu.textures.Create( Opts( FMT_DEPTH, SIZE, SIZE, 1 ), textureRole_t::DEPTH_COPY, POINT_CLAMP, "test soft depth" );

	std::array<idDrawVert, 4 * MODES> verts;
	std::array<triIndex_t, 6 * MODES> indexes;
	for ( int mode = 0; mode < MODES; mode++ ) {
		const float left = -1.0f + 2.0f * mode / MODES;
		const float right = left + 2.0f / MODES;
		const float corners[4][2] = { { left, -1.0f }, { right, -1.0f }, { right, 1.0f }, { left, 1.0f } };
		for ( int i = 0; i < 4; i++ ) {
			idDrawVert & vert = verts[mode * 4 + i];
			vert.Clear();
			vert.xyz.Set( corners[i][0], corners[i][1], PARTICLE_Z );
			vert.SetTexCoord( 0.5f, 0.5f );
		}
		constexpr triIndex_t QUAD[6] = { 0, 1, 2, 0, 2, 3 };
		for ( int i = 0; i < 6; i++ ) {
			indexes[mode * 6 + i] = static_cast<triIndex_t>( mode * 4 + QUAD[i] );
		}
	}
	fixture.NewList();
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( indexes ) ), indexes.data() );
	d3d12TextureSurface_t * copy = ( depth != textureHandle_t::NONE ) ? gpu.textures.PrepareCopyTarget( depth, d3d12CopyKind_t::DEPTH, SIZE, SIZE ) : nullptr;
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && texel != textureHandle_t::NONE && copy != nullptr,
			 "the buffers and the textures" ) ) {
		return;
	}
	gpu.barriers.Transition( *copy->resource.Get(), copy->state, D3D12_RESOURCE_STATE_RENDER_TARGET );
	gpu.barriers.Flush();
	for ( int band = 0; band < BANDS; band++ ) {
		const float clear[4] = { bandZ[band], 0.0f, 0.0f, 0.0f };
		const D3D12_RECT rows = { 0, band * SIZE / BANDS, SIZE, ( band + 1 ) * SIZE / BANDS };
		gpu.List().ClearRenderTargetView( gpu.rtvPool.Cpu( copy->rtv ), clear, 1, &rows );
	}

	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	parms[RENDERPARM_TEXTUREMATRIX_S].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_TEXTUREMATRIX_T].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	parms[RENDERPARM_VERTEXCOLOR_ADD].Set( 1.0f, 1.0f, 1.0f, 1.0f ); // modulate 0: a white vertex colour
	parms[RENDERPARM_COLOR].Set( 1.0f, 1.0f, 1.0f, 1.0f );
	parms[RENDERPARM_PROJMATRIX_Z].Set( 0.0f, 0.0f, static_cast<float>( PROJECTION_Z ), static_cast<float>( -2.0 * NEAR_Z ) );
	renderLatch_t latch;
	latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK; // no blend: the shader's result as it is
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	latch.program = program;
	latch.textures[0][static_cast<size_t>( textureKind_t::TEX_2D )] = texel;
	latch.textures[1][static_cast<size_t>( textureKind_t::TEX_2D )] = depth;
	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = LAYOUT_DRAW_VERT;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	for ( int mode = 0; mode < MODES; mode++ ) {
		parms[RENDERPARM_SOFTPARTICLE].Set( static_cast<float>( 1.0 / FADE ), static_cast<float>( mode ), 0.0f, 0.0f );
		dc.indexOffset = mode * 6 * static_cast<int>( sizeof( triIndex_t ) );
		fixture.recorder.Draw( latch, key, dc );
	}

	const std::vector<uint32> texels = fixture.ReadColor();
	if ( Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the scene is read" ) ) {
		int wrong = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			const int band = row * BANDS / SIZE;
			const double fade = idMath::ClampFloat( 0.0f, 1.0f, static_cast<float>( ( viewDepth( bandZ[band] ) - particleDepth ) / FADE ) );
			for ( int column = 0; column < SIZE; column++ ) {
				const int mode = column * MODES / SIZE;
				std::array<double, 4> want;
				for ( int c = 0; c < 4; c++ ) {
					const double value = TEXEL[c] / 255.0;
					const bool rgb = c < 3;
					want[c] = ( mode == 0 && rgb ) || ( mode == 1 && !rgb ) || mode == 2 ? value * fade : ( mode == 3 && rgb ) ? 1.0 + ( value - 1.0 ) * fade
																															   : value;
				}
				const uint32 got = texels[static_cast<size_t>( row ) * SIZE + column];
				bool matches = true;
				for ( int c = 0; c < 4; c++ ) {
					matches = matches && std::abs( static_cast<int>( ( got >> ( 8 * c ) ) & 0xFF ) - static_cast<int>( want[c] * 255.0 + 0.5 ) ) <= 1;
				}
				if ( !matches && wrong++ == 0 ) {
					first = va( "row %d column %d (fade %.3f, mode %d): 0x%08x", row, column, fade, mode, got );
				}
			}
		}
		Check( wrong == 0, va( "%d pixels unlike their mode's fade, first %s", wrong, first.c_str() ) );
	}
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	gpu.textures.Destroy( texel );
	gpu.textures.Destroy( depth );
	CheckNoLayerErrors( gpu );
}

// Every value of r_d3d12FrameBuffers the adapter has.
void DrawFrameBufferPlacements( idTestGpu & gpu ) {
	for ( const d3d12BufferPlacement_t placement : { d3d12BufferPlacement_t::UPLOAD, d3d12BufferPlacement_t::STAGED, d3d12BufferPlacement_t::GPU_UPLOAD } ) {
		if ( placement == d3d12BufferPlacement_t::GPU_UPLOAD && !gpu.device.Features().gpuUploadHeap ) {
			printf( "  %s skipped: the adapter has no GPU upload heap\n", D3D12_PlacementName( placement ) );
			continue;
		}
		DrawFrameBuffers( gpu, placement );
	}
}

// ---- DXC and shader model 6.6 ------------------------------------------------------------------------------

// One pixel per value; the pixel shader finds the values through the heap index alone (bindless, SM 6.6).
constexpr std::string_view BINDLESS_HLSL = R"(
cbuffer drawIndices : register( b0 ) {
	uint valuesIndex;
};
float4 VSMain( uint vertexId : SV_VertexID ) : SV_Position {
	float2 corner = float2( ( vertexId << 1 ) & 2, vertexId & 2 );
	return float4( corner.x * 2.0 - 1.0, 1.0 - corner.y * 2.0, 0.0, 1.0 );
}
float4 PSMain( float4 position : SV_Position ) : SV_Target {
	StructuredBuffer<float4> values = ResourceDescriptorHeap[valuesIndex];
	return values[uint( position.x )];
}
)";

// Without a device: DXC loads from the exe's folder, signs, passes defines and names the source in an error.
void Test_DxcCompile() {
	auto library = idD3D12Library::Load();
	if ( !Check( library.has_value(), library ? "" : va( "idD3D12Library::Load: %s", library.error().c_str() ) ) ) {
		return;
	}
	Check( library->dxcVersion >= ( ( uint64( 1 ) << 48 ) | ( uint64( 9 ) << 32 ) ), "dxcompiler.dll is DXC 1.9 or newer" );
	const auto good = D3D12_DxcCompile( *library, BINDLESS_HLSL, "bindless test", "PSMain", "ps_6_6" );
	if ( Check( good.has_value(), good ? "" : va( "compile: %s", good.error().c_str() ) ) ) {
		Check( D3D12_DxilSigned( good->code ), "dxil.dll signed the DXIL" );
		Check( good->warnings.IsEmpty(), va( "no warnings: %s", good->warnings.c_str() ) );
	}
	constexpr std::string_view DEFINED = "#ifndef ANSWER\n#error ANSWER is not defined\n#endif\nfloat4 PSMain() : SV_Target { return ANSWER; }\n";
	const char * const defines[] = { "ANSWER=42" };
	const auto defined = D3D12_DxcCompile( *library, DEFINED, "define test", "PSMain", "ps_6_6", defines );
	Check( defined.has_value(), defined ? "" : va( "a define reaches the source: %s", defined.error().c_str() ) );
	const auto broken = D3D12_DxcCompile( *library, "float4 PSMain() : SV_Target { return undefinedName; }", "broken test", "PSMain", "ps_6_6" );
	Check( !broken && broken.error().Find( "undefinedName" ) >= 0 && broken.error().Find( "broken test" ) >= 0,
		va( "the error names the source and the identifier: %s", broken ? "(compiled)" : broken.error().c_str() ) );
}

// Feature level 12_2 and SM 6.6: a root signature with the heap directly indexed, values read through ResourceDescriptorHeap.
void DxcBindless( idTestGpu & gpu ) {
	constexpr UINT POINTS = 16;		// a row of 16 float4 is the 256-byte pitch a texture copy needs
	constexpr UINT VALUES_SLOT = 5; // not 0: the index must reach the shader
	ID3D12Device5 & device = gpu.device.Get();
	Check( gpu.device.Features().shaderModel >= D3D_SHADER_MODEL_6_6, "the device runs shader model 6.6" );
	printf( "  %s\n", gpu.device.Features().versionString.c_str() );

	const auto vertex = D3D12_DxcCompile( gpu.library, BINDLESS_HLSL, "bindless test", "VSMain", "vs_6_6" );
	const auto pixel = D3D12_DxcCompile( gpu.library, BINDLESS_HLSL, "bindless test", "PSMain", "ps_6_6" );
	if ( !Check( vertex && pixel, va( "compile the bindless test shaders: %s", !vertex ? vertex.error().c_str() : ( !pixel ? pixel.error().c_str() : "" ) ) ) ) {
		return;
	}

	D3D12_ROOT_PARAMETER1 parameter = {};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameter.Constants = { 0, 0, 1 };
	parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1.NumParameters = 1;
	desc.Desc_1_1.pParameters = &parameter;
	desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	idComPtr<ID3DBlob> blob;
	idComPtr<ID3DBlob> error;
	idComPtr<ID3D12RootSignature> root;
	if ( !Check( SUCCEEDED( gpu.library.serializeRootSignature( &desc, &blob, &error ) ), "serialize the bindless root signature" )
		|| !gpu.device.Check( device.CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( &root ) ),
			"CreateRootSignature (bindless test)" ) ) {
		return;
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
	pso.pRootSignature = root.Get();
	pso.VS = { vertex->code.data(), vertex->code.size() };
	pso.PS = { pixel->code.data(), pixel->code.size() };
	pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	pso.SampleDesc.Count = 1;
	idComPtr<ID3D12PipelineState> pipeline;
	if ( !gpu.device.Check( device.CreateGraphicsPipelineState( &pso, IID_PPV_ARGS( &pipeline ) ), "CreateGraphicsPipelineState (bindless test)" ) ) {
		return;
	}

	const D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	idComPtr<ID3D12DescriptorHeap> viewHeap;
	idComPtr<ID3D12DescriptorHeap> rtvHeap;
	if ( !gpu.device.Check( device.CreateDescriptorHeap( &viewHeapDesc, IID_PPV_ARGS( &viewHeap ) ), "CreateDescriptorHeap (bindless views)" )
		|| !gpu.device.Check( device.CreateDescriptorHeap( &rtvHeapDesc, IID_PPV_ARGS( &rtvHeap ) ), "CreateDescriptorHeap (bindless target)" ) ) {
		return;
	}

	std::array<idVec4, POINTS> expected;
	for ( UINT i = 0; i < POINTS; i++ ) {
		expected[i] = idVec4( static_cast<float>( i ), 0.5f * static_cast<float>( i ), -static_cast<float>( i ), 1.0f );
	}
	const idComPtr<ID3D12Resource> values = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_UPLOAD, sizeof( expected ),
		D3D12_RESOURCE_STATE_GENERIC_READ, L"bindless test values" );
	const idComPtr<ID3D12Resource> readback = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_READBACK, sizeof( expected ),
		D3D12_RESOURCE_STATE_COPY_DEST, L"bindless test readback" );
	void * mapped = nullptr;
	const D3D12_RANGE nothingRead = { 0, 0 };
	if ( !values || !readback || !gpu.device.Check( values->Map( 0, &nothingRead, &mapped ), "Map (bindless test values)" ) ) {
		return;
	}
	memcpy( mapped, expected.data(), sizeof( expected ) );
	values->Unmap( 0, nullptr );
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = DXGI_FORMAT_UNKNOWN;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.NumElements = POINTS;
	view.Buffer.StructureByteStride = sizeof( idVec4 );
	D3D12_CPU_DESCRIPTOR_HANDLE slot = viewHeap->GetCPUDescriptorHandleForHeapStart();
	slot.ptr += static_cast<SIZE_T>( VALUES_SLOT ) * device.GetDescriptorHandleIncrementSize( D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV );
	device.CreateShaderResourceView( values.Get(), &view, slot );

	D3D12_HEAP_PROPERTIES defaultHeap = {};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC targetDesc = {};
	targetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	targetDesc.Width = POINTS;
	targetDesc.Height = 1;
	targetDesc.DepthOrArraySize = 1;
	targetDesc.MipLevels = 1;
	targetDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	targetDesc.SampleDesc.Count = 1;
	targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	idComPtr<ID3D12Resource> target;
	if ( !gpu.device.Check( device.CreateCommittedResource( &defaultHeap, D3D12_HEAP_FLAG_NONE, &targetDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
								nullptr, IID_PPV_ARGS( &target ) ),
			 "CreateCommittedResource (bindless test target)" ) ) {
		return;
	}
	d3d12ResourceState_t targetState;
	targetState.current = D3D12_RESOURCE_STATE_RENDER_TARGET;
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	device.CreateRenderTargetView( target.Get(), nullptr, rtv );

	ID3D12GraphicsCommandList4 & list = gpu.List();
	ID3D12DescriptorHeap * heaps[] = { viewHeap.Get() };
	list.SetDescriptorHeaps( 1, heaps ); // before the root signature: it indexes the heap set at that moment
	list.SetGraphicsRootSignature( root.Get() );
	list.SetPipelineState( pipeline.Get() );
	list.SetGraphicsRoot32BitConstant( 0, VALUES_SLOT, 0 );
	list.OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
	const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>( POINTS ), 1.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor = { 0, 0, static_cast<LONG>( POINTS ), 1 };
	list.RSSetViewports( 1, &viewport );
	list.RSSetScissorRects( 1, &scissor );
	list.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	list.DrawInstanced( 3, 1, 0, 0 );
	gpu.barriers.Transition( *target.Get(), targetState, D3D12_RESOURCE_STATE_COPY_SOURCE );
	gpu.barriers.Flush();
	D3D12_TEXTURE_COPY_LOCATION destination = {};
	destination.pResource = readback.Get();
	destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	destination.PlacedFootprint.Footprint = { DXGI_FORMAT_R32G32B32A32_FLOAT, POINTS, 1, 1, POINTS * sizeof( idVec4 ) };
	D3D12_TEXTURE_COPY_LOCATION source = {};
	source.pResource = target.Get();
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list.CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
	gpu.WaitIdle();

	std::array<idVec4, POINTS> drawn;
	const D3D12_RANGE everything = { 0, sizeof( drawn ) };
	void * read = nullptr;
	if ( gpu.device.Check( readback->Map( 0, &everything, &read ), "Map (bindless test readback)" ) ) {
		memcpy( drawn.data(), read, sizeof( drawn ) );
		const D3D12_RANGE nothingWritten = { 0, 0 };
		readback->Unmap( 0, &nothingWritten );
		for ( UINT i = 0; i < POINTS; i++ ) {
			Check( drawn[i] == expected[i], va( "pixel %u: %s, expected %s", i, drawn[i].ToString(), expected[i].ToString() ) );
		}
	}
	CheckNoLayerErrors( gpu );
}

// ---- WARP: the render graph --------------------------------------------------------------------------------

// FILL writes ( x, y, 1.5, 1 ), DOWN averages 2 x 2 texels of source into target, ADD adds 1; CLEAR and COUNT
// clear and add to word 0 of a raw buffer.
constexpr const char * GRAPH_COMPUTE =
	"cbuffer Parms : register( b0 ) { uint target; uint source; uint2 size; };\n"
	"cbuffer Dispatch : register( b1 ) { uint amount; };\n"
	"[numthreads( 8, 8, 1 )]\n"
	"void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
	"#if defined( CLEAR ) || defined( COUNT )\n"
	"	RWByteAddressBuffer counter = ResourceDescriptorHeap[target];\n"
	"#if defined( CLEAR )\n"
	"	if ( all( id == 0 ) ) { counter.Store( 0, 0 ); }\n"
	"#else\n"
	"	counter.InterlockedAdd( 0, amount );\n"
	"#endif\n"
	"#else\n"
	"	RWTexture2D<float4> output = ResourceDescriptorHeap[target];\n"
	"	if ( any( id.xy >= size ) ) { return; }\n"
	"#if defined( FILL )\n"
	"	output[id.xy] = float4( id.x, id.y, 1.5, 1.0 );\n"
	"#elif defined( DOWN )\n"
	"	Texture2D<float4> input = ResourceDescriptorHeap[source];\n"
	"	const int2 at = int2( id.xy * 2 );\n"
	"	output[id.xy] = ( input.Load( int3( at, 0 ) ) + input.Load( int3( at + int2( 1, 0 ), 0 ) ) + input.Load( int3( at + int2( 0, 1 ), 0 ) )\n"
	"		+ input.Load( int3( at + int2( 1, 1 ), 0 ) ) ) * 0.25;\n"
	"#else\n"
	"	Texture2D<float4> input = ResourceDescriptorHeap[source];\n"
	"	output[id.xy] = input.Load( int3( id.xy, 0 ) ) + 1.0;\n"
	"#endif\n"
	"#endif\n"
	"}\n";

// The texel of source under the pixel, the counter's word 0 added to alpha.
constexpr const char * GRAPH_PIXEL =
	"cbuffer Parms : register( b1 ) { uint source; uint counter; };\n"
	"float4 PSMain( float4 position : SV_Position ) : SV_Target {\n"
	"#if defined( FACTOR )\n"
	"	return float4( 0.5, 2.0, 1.0, 0.25 );\n"
	"#else\n"
	"	Texture2D<float4> input = ResourceDescriptorHeap[source];\n"
	"	ByteAddressBuffer count = ResourceDescriptorHeap[counter];\n"
	"	return input.Load( int3( position.xy, 0 ) ) + float4( 0.0, 0.0, 0.0, float( count.Load( 0 ) ) );\n"
	"#endif\n"
	"}\n";

[[nodiscard]] d3d12HlslSource_t GraphSource( const char * text, const char * define ) {
	d3d12HlslSource_t source;
	source.name = va( "test_graph_%s", define );
	source.path = "shaders/test_graph.hlsl";
	source.text = text;
	source.defines.Append( va( "%s=1", define ) );
	return source;
}

[[nodiscard]] d3d12ComputePipeline_t GraphCompute( idTestCopies & fixture, const idD3D12ComputeRootSignature & root, const char * define ) {
	const auto built = fixture.hlslCompiler.Build( GraphSource( GRAPH_COMPUTE, define ), shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	if ( !Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		return {};
	}
	return D3D12_CreateComputePipeline( fixture.gpu.device, root, built->code, built->reflection, L"test graph" );
}

// A committed resource the graph imports; its views are made by the caller.
[[nodiscard]] idComPtr<ID3D12Resource> GraphTarget( idTestGpu & gpu, const D3D12_RESOURCE_DESC & desc ) {
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	idComPtr<ID3D12Resource> resource;
	gpu.device.Check( gpu.device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
						  IID_PPV_ARGS( &resource ) ),
		"CreateCommittedResource (test graph target)" );
	return resource;
}

/*
	One graph of compute, raster and copy passes, built twice as two frames would build it:

	  fill      levels mip 0 = ( x, y, 1.5, 1 )                  16 x 16, 2 mips
	  down      levels mip 1 = the 2 x 2 average of mip 0         the same resource as SRV (mip 0) and UAV (mip 1)
	  unused    a transient nobody reads                          culled, never recorded
	  count     counter = 0, UAV barrier, += amount x 256         two dispatches in one pass
	  draw      output = levels mip 1 + ( 0, 0, 0, counter )      raster into an imported 8 x 8 target
	  copy      result = counter                                  buffer copy into an imported buffer
	  chain     a = fill, b = a + 1, c = b + 1, added = c + 1      c takes a's pooled resource
*/
void RenderGraph( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t down = GraphCompute( fixture, computeRoot, "DOWN" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	const d3d12ComputePipeline_t clear = GraphCompute( fixture, computeRoot, "CLEAR" );
	const d3d12ComputePipeline_t count = GraphCompute( fixture, computeRoot, "COUNT" );
	const auto pixel = fixture.hlslCompiler.Build( GraphSource( GRAPH_PIXEL, "DRAW" ), shaderStageType_t::FRAGMENT, hlslParms_t::ANY );
	if ( !Check( pixel.has_value(), pixel ? "" : pixel.error().c_str() ) || !computeRoot.Get() || !fill || !down || !add || !clear || !count ) {
		return;
	}
	const idComPtr<ID3D12PipelineState> drawPso = fixture.passes.CreatePipeline( pixel->code, DXGI_FORMAT_R32G32B32A32_FLOAT,
		static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"test graph draw" );

	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = 8;
	textureDesc.Height = 8;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	const idComPtr<ID3D12Resource> output = GraphTarget( gpu, textureDesc );
	textureDesc.Width = textureDesc.Height = 16;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const idComPtr<ID3D12Resource> added = GraphTarget( gpu, textureDesc );
	const idComPtr<ID3D12Resource> result = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, 16, D3D12_RESOURCE_STATE_COMMON, L"test graph result" );
	if ( !Check( drawPso && output && added && result, "the graph's PSO and imported resources" ) ) {
		return;
	}
	d3d12ResourceState_t outputState, addedState, resultState;
	resultState.decays = true;
	const d3d12Descriptor_t outputRtv = gpu.rtvPool.Allocate();
	D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
	rtvDesc.Format = FLOAT4;
	rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	gpu.device.Get().CreateRenderTargetView( output.Get(), &rtvDesc, gpu.rtvPool.Cpu( outputRtv ) );
	const d3d12Descriptor_t addedUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = FLOAT4;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	gpu.srvPool.CreateUav( addedUav, *added.Get(), uavDesc );

	uint32 amount = 1;
	bool unusedRecorded = false;
	const auto build = [&]() {
		constexpr d3d12PoolDesc_t PLAIN = { .format = FLOAT4, .width = 16, .height = 16, .unorderedAccess = true };
		constexpr d3d12PoolDesc_t MIPPED = { .format = FLOAT4, .width = 16, .height = 16, .mips = 2, .unorderedAccess = true };
		constexpr d3d12PoolDesc_t COUNTER = { .kind = d3d12PoolDesc_t::kind_t::BUFFER, .width = 16, .unorderedAccess = true };
		using access = d3d12GraphAccess_t;
		using pass = d3d12GraphPass_t;
		const d3d12GraphResource_t levels = graph.Create( "test levels", MIPPED );
		const d3d12GraphResource_t counter = graph.Create( "test counter", COUNTER );
		const d3d12GraphResource_t unused = graph.Create( "test unused", PLAIN );
		const std::array<d3d12GraphResource_t, 3> chain = { graph.Create( "test chain a", PLAIN ), graph.Create( "test chain b", PLAIN ),
			graph.Create( "test chain c", PLAIN ) };
		const d3d12GraphResource_t outputs = graph.Import( "test output", { output.Get(), &outputState, {}, {}, gpu.rtvPool.Cpu( outputRtv ), 8, 8 } );
		const d3d12GraphResource_t results = graph.Import( "test result", { result.Get(), &resultState, {}, {}, {}, 16, 1 } );
		const d3d12GraphResource_t adds = graph.Import( "test added", { added.Get(), &addedState, {}, addedUav, {}, 16, 16 } );
		const auto dispatch = [&]( const d3d12ComputePipeline_t & pipeline, d3d12GraphResource_t target, std::optional<d3d12GraphResource_t> source,
								  uint16 targetMip, uint16 sourceMip ) {
			return [&pipeline, target, source, targetMip, sourceMip]( idD3D12GraphContext & context ) {
				const uint32 size = context.Width( target, targetMip );
				const std::array<uint32, 4> parms = { context.Uav( target, targetMip ), source ? context.Srv( *source, sourceMip ) : 0, size, size };
				const d3d12UploadSpan_t span = context.Parms( parms );
				context.Dispatch( pipeline, &span, size, size );
			};
		};
		graph.AddPass( "fill", pass::COMPUTE, { { levels, access::UAV, 0 } }, dispatch( fill, levels, std::nullopt, 0, 0 ) );
		graph.AddPass( "down", pass::COMPUTE, { { levels, access::SRV, 0 }, { levels, access::UAV, 1 } }, dispatch( down, levels, levels, 1, 0 ) );
		graph.AddPass( "unused", pass::COMPUTE, { { unused, access::UAV, 0 } }, [&unusedRecorded]( idD3D12GraphContext & ) {
			unusedRecorded = true;
		} );
		graph.AddPass( "count", pass::COMPUTE, { { counter, access::UAV } }, [&, counter]( idD3D12GraphContext & context ) {
			const std::array<uint32, 4> parms = { context.Uav( counter ), 0, 0, 0 };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( clear, &span, 1 );
			context.UavBarrier( counter );
			context.Dispatch( count, &span, 16, 16, 1, std::span( &amount, 1 ) );
		} );
		graph.AddPass( "draw", pass::RASTER, { { levels, access::SRV, 1 }, { counter, access::SRV }, { outputs, access::RTV } },
			[&, levels, counter, outputs]( idD3D12GraphContext & context ) {
				const d3d12UploadSpan_t span = context.Parms( std::array<uint32, 2>{ context.Srv( levels, 1 ), context.Srv( counter ) } );
				context.Draw( *drawPso.Get(), outputs, 0, { 0, 0, 8, 8 }, span );
			} );
		graph.AddPass( "copy", pass::COPY, { { counter, access::COPY_SOURCE }, { results, access::COPY_DEST } },
			[counter, results]( idD3D12GraphContext & context ) {
				context.List().CopyBufferRegion( &context.Resource( results ), 0, &context.Resource( counter ), 0, 16 );
			} );
		graph.AddPass( "chain a", pass::COMPUTE, { { chain[0], access::UAV, 0 } }, dispatch( fill, chain[0], std::nullopt, 0, 0 ) );
		graph.AddPass( "chain b", pass::COMPUTE, { { chain[0], access::SRV }, { chain[1], access::UAV, 0 } }, dispatch( add, chain[1], chain[0], 0, 0 ) );
		graph.AddPass( "chain c", pass::COMPUTE, { { chain[1], access::SRV }, { chain[2], access::UAV, 0 } }, dispatch( add, chain[2], chain[1], 0, 0 ) );
		graph.AddPass( "chain out", pass::COMPUTE, { { chain[2], access::SRV }, { adds, access::UAV } }, dispatch( add, adds, chain[2], 0, 0 ) );
	};

	const auto checkFrame = [&]( const char * frame ) {
		const idD3D12RenderGraph::stats_t & stats = graph.LastStats();
		Check( stats.passes == 9 && stats.culled == 1 && stats.transients == 5, va( "%s: %d passes, %d culled, %d transients: not 9, 1, 5", frame, stats.passes, stats.culled, stats.transients ) );
		Check( !unusedRecorded, va( "%s: the culled pass was recorded", frame ) );
		const std::vector<idVec4> drawn = ReadTexels<idVec4>( gpu, *output.Get(), outputState );
		const std::vector<idVec4> chained = ReadTexels<idVec4>( gpu, *added.Get(), addedState );
		const std::vector<byte> counted = gpu.Read( *result.Get(), &resultState, 0, 4 );
		if ( !Check( drawn.size() == 64 && chained.size() == 256 && counted.size() == 4, va( "%s: the readbacks", frame ) ) ) {
			return;
		}
		uint32 total = 0;
		memcpy( &total, counted.data(), sizeof( total ) );
		Check( total == amount * 256, va( "%s: the counter is %u, not %u", frame, total, amount * 256 ) );
		int wrongDrawn = 0;
		int wrongChained = 0;
		for ( int y = 0; y < 16; y++ ) {
			for ( int x = 0; x < 16; x++ ) {
				const idVec4 chainExpected( x + 3.0f, y + 3.0f, 4.5f, 4.0f );
				wrongChained += ( chained[y * 16 + x] != chainExpected ) ? 1 : 0;
				if ( x < 8 && y < 8 ) {
					const idVec4 drawExpected( x * 2.0f + 0.5f, y * 2.0f + 0.5f, 1.5f, 1.0f + static_cast<float>( amount * 256 ) );
					wrongDrawn += ( drawn[y * 8 + x] != drawExpected ) ? 1 : 0;
				}
			}
		}
		Check( wrongDrawn == 0, va( "%s: %d of 64 drawn texels wrong, ( 0, 0 ) is %s", frame, wrongDrawn, drawn[0].ToString() ) );
		Check( wrongChained == 0, va( "%s: %d of 256 chained texels wrong, ( 0, 0 ) is %s", frame, wrongChained, chained[0].ToString() ) );
		CheckNoLayerErrors( gpu );
	};

	fixture.Bind();
	build();
	graph.Execute();
	checkFrame( "frame 1" );
	// levels, the counter and two of the three chain textures: c reuses a's
	Check( pool.CreatedThisFrame() == 4 && pool.Num() == 4, va( "frame 1: %d pooled resources, %d created: not 4", pool.Num(), pool.CreatedThisFrame() ) );
	pool.EndFrame();

	amount = 2;
	fixture.Bind();
	build();
	graph.Execute();
	checkFrame( "frame 2" );
	Check( pool.CreatedThisFrame() == 0 && pool.Num() == 4, va( "frame 2: %d pooled resources, %d created: not 4 and 0", pool.Num(), pool.CreatedThisFrame() ) );

	// an internal pipeline that multiplies: what frame 2 drew times ( 0.5, 2, 1, 0.25 ), then that plus the factor
	const auto factor = fixture.hlslCompiler.Build( GraphSource( GRAPH_PIXEL, "FACTOR" ), shaderStageType_t::FRAGMENT, hlslParms_t::ANY );
	if ( Check( factor.has_value(), factor ? "" : factor.error().c_str() ) ) {
		const std::vector<idVec4> before = ReadTexels<idVec4>( gpu, *output.Get(), outputState );
		std::vector<idVec4> expected = before;
		for ( const d3d12PassBlend_t blend : { d3d12PassBlend_t::MULTIPLY, d3d12PassBlend_t::ADD } ) {
			const bool multiply = ( blend == d3d12PassBlend_t::MULTIPLY );
			const idComPtr<ID3D12PipelineState> pso = fixture.passes.CreatePipeline( factor->code, FLOAT4, static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ),
				L"test graph blend", blend );
			fixture.Bind();
			const d3d12GraphResource_t outputs = graph.Import( "test output", { output.Get(), &outputState, {}, {}, gpu.rtvPool.Cpu( outputRtv ), 8, 8 } );
			graph.AddPass( "blend", d3d12GraphPass_t::RASTER, { { outputs, d3d12GraphAccess_t::RTV } }, [&pso, outputs]( idD3D12GraphContext & context ) {
				const d3d12UploadSpan_t span = context.Parms( std::array<uint32, 2>{} );
				context.Draw( *pso.Get(), outputs, 0, { 0, 0, 8, 8 }, span );
			} );
			graph.Execute();
			const idVec4 by( 0.5f, 2.0f, 1.0f, 0.25f );
			for ( idVec4 & texel : expected ) {
				texel = multiply ? idVec4( texel.x * by.x, texel.y * by.y, texel.z * by.z, texel.w * by.w ) : texel + by;
			}
			const std::vector<idVec4> blended = ReadTexels<idVec4>( gpu, *output.Get(), outputState );
			Check( pso && blended == expected && blended != before, va( "%s: ( 1, 1 ) is %s, not %s", multiply ? "a pipeline that multiplies" : "one that adds", blended.empty() ? "" : blended[9].ToString(), expected[9].ToString() ) );
		}
	}

	for ( uint64 frame = 0; frame < idD3D12ResourcePool::UNUSED_FRAMES; frame++ ) {
		pool.EndFrame();
	}
	Check( pool.Num() == 4, va( "%d pooled resources after %llu unused frames: not 4", pool.Num(), idD3D12ResourcePool::UNUSED_FRAMES ) );
	pool.EndFrame();
	Check( pool.Num() == 0 && pool.Bytes() == 0, va( "%d pooled resources after %llu unused frames: not 0", pool.Num(), idD3D12ResourcePool::UNUSED_FRAMES + 1 ) );
	gpu.WaitIdle();
	gpu.srvPool.Free( addedUav );
	gpu.rtvPool.Free( outputRtv );
	CheckNoLayerErrors( gpu );
}

/*
	A library that records into the list with a descriptor heap and root signatures of its own (FidelityFX): after
	External the passes of the same list index our heap and bind our root signatures again.

	  fill      a = ( x, y, 1.5, 1 )            16 x 16, a transient
	  foreign   a as SRV; another heap, root signature and table for compute and graphics
	  add       added = a + 1                   ResourceDescriptorHeap: our heap again; the compute root signature
	  factor    output = ( 0.5, 2, 1, 0.25 )    the graphics root signature's FRAGMENT_PARMS
*/
void RenderGraphExternal( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	ID3D12Device5 & device = gpu.device.Get();
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	graph.SetListBindings( [&fixture]( ID3D12GraphicsCommandList4 & list ) {
		ID3D12DescriptorHeap * heaps[] = { fixture.gpu.srvPool.ShaderVisibleHeap(), fixture.gpu.samplers.Heap() };
		list.SetDescriptorHeaps( 2, heaps );
		list.SetGraphicsRootSignature( fixture.root.Get() );
	} );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	const auto factor = fixture.hlslCompiler.Build( GraphSource( GRAPH_PIXEL, "FACTOR" ), shaderStageType_t::FRAGMENT, hlslParms_t::ANY );
	if ( !Check( factor.has_value(), factor ? "" : factor.error().c_str() ) || !computeRoot.Get() || !fill || !add ) {
		return;
	}
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	const idComPtr<ID3D12PipelineState> factorPso = fixture.passes.CreatePipeline( factor->code, FLOAT4,
		static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"test graph factor" );

	// the foreign side: a heap of one null UAV and a root signature of one table
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	idComPtr<ID3D12DescriptorHeap> foreignHeap;
	gpu.device.Check( device.CreateDescriptorHeap( &heapDesc, IID_PPV_ARGS( &foreignHeap ) ), "CreateDescriptorHeap (foreign)" );
	D3D12_DESCRIPTOR_RANGE1 range = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0 };
	D3D12_ROOT_PARAMETER1 parameter = {};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = { 1, &range };
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc = {};
	rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	rootDesc.Desc_1_1.NumParameters = 1;
	rootDesc.Desc_1_1.pParameters = &parameter;
	idComPtr<ID3DBlob> blob;
	idComPtr<ID3DBlob> error;
	idComPtr<ID3D12RootSignature> foreignRoot;
	if ( !Check( foreignHeap && SUCCEEDED( gpu.library.serializeRootSignature( &rootDesc, &blob, &error ) ), "the foreign heap and root signature" )
		|| !gpu.device.Check( device.CreateRootSignature( 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS( &foreignRoot ) ),
			"CreateRootSignature (foreign)" )
		|| !Check( factorPso != nullptr, "the factor PSO" ) ) {
		return;
	}
	D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav = {};
	nullUav.Format = FLOAT4;
	nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	device.CreateUnorderedAccessView( nullptr, nullptr, &nullUav, foreignHeap->GetCPUDescriptorHandleForHeapStart() );

	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = textureDesc.Height = 16;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const idComPtr<ID3D12Resource> added = GraphTarget( gpu, textureDesc );
	textureDesc.Width = textureDesc.Height = 8;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	const idComPtr<ID3D12Resource> output = GraphTarget( gpu, textureDesc );
	if ( !Check( added && output, "the imported textures" ) ) {
		return;
	}
	d3d12ResourceState_t addedState, outputState;
	const d3d12Descriptor_t addedUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = FLOAT4;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	gpu.srvPool.CreateUav( addedUav, *added.Get(), uavDesc );
	const d3d12Descriptor_t outputRtv = gpu.rtvPool.Allocate();
	D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
	rtvDesc.Format = FLOAT4;
	rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	device.CreateRenderTargetView( output.Get(), &rtvDesc, gpu.rtvPool.Cpu( outputRtv ) );

	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;
	bool foreignRecorded = false;
	fixture.Bind();
	const d3d12GraphResource_t a = graph.Create( "test external a", { .format = FLOAT4, .width = 16, .height = 16, .unorderedAccess = true } );
	const d3d12GraphResource_t adds = graph.Import( "test added", { added.Get(), &addedState, {}, addedUav, {}, 16, 16 } );
	const d3d12GraphResource_t outputs = graph.Import( "test output", { output.Get(), &outputState, {}, {}, gpu.rtvPool.Cpu( outputRtv ), 8, 8 } );
	graph.AddPass( "fill", pass::COMPUTE, { { a, access::UAV, 0 } }, [&fill, a]( idD3D12GraphContext & context ) {
		const d3d12UploadSpan_t span = context.Parms( std::array<uint32, 4>{ context.Uav( a ), 0, 16, 16 } );
		context.Dispatch( fill, &span, 16, 16 );
	} );
	graph.AddPass( "foreign", pass::COMPUTE, { { a, access::SRV } }, [&]( idD3D12GraphContext & context ) { context.External( [&]( ID3D12GraphicsCommandList4 & list ) {
																												ID3D12DescriptorHeap * heaps[] = { foreignHeap.Get() };
																												list.SetDescriptorHeaps( 1, heaps );
																												list.SetComputeRootSignature( foreignRoot.Get() );
																												list.SetComputeRootDescriptorTable( 0, foreignHeap->GetGPUDescriptorHandleForHeapStart() );
																												list.SetGraphicsRootSignature( foreignRoot.Get() );
																												list.SetGraphicsRootDescriptorTable( 0, foreignHeap->GetGPUDescriptorHandleForHeapStart() );
																												foreignRecorded = true;
																											} ); }, true );
	graph.AddPass( "add", pass::COMPUTE, { { a, access::SRV }, { adds, access::UAV } }, [&add, a, adds]( idD3D12GraphContext & context ) {
		const d3d12UploadSpan_t span = context.Parms( std::array<uint32, 4>{ context.Uav( adds ), context.Srv( a ), 16, 16 } );
		context.Dispatch( add, &span, 16, 16 );
	} );
	graph.AddPass( "factor", pass::RASTER, { { outputs, access::RTV } }, [&factorPso, outputs]( idD3D12GraphContext & context ) {
		const d3d12UploadSpan_t span = context.Parms( std::array<uint32, 2>{} );
		context.Draw( *factorPso.Get(), outputs, 0, { 0, 0, 8, 8 }, span );
	} );
	graph.Execute();

	Check( foreignRecorded, "the foreign pass was recorded" );
	const std::vector<idVec4> sums = ReadTexels<idVec4>( gpu, *added.Get(), addedState );
	const std::vector<idVec4> drawn = ReadTexels<idVec4>( gpu, *output.Get(), outputState );
	if ( Check( sums.size() == 256 && drawn.size() == 64, "the readbacks" ) ) {
		int wrongSums = 0;
		for ( int y = 0; y < 16; y++ ) {
			for ( int x = 0; x < 16; x++ ) {
				wrongSums += ( sums[y * 16 + x] != idVec4( x + 1.0f, y + 1.0f, 2.5f, 2.0f ) ) ? 1 : 0;
			}
		}
		const int wrongDrawn = static_cast<int>( std::ranges::count_if( drawn, []( const idVec4 & texel ) {
			return texel != idVec4( 0.5f, 2.0f, 1.0f, 0.25f );
		} ) );
		Check( wrongSums == 0, va( "after External: %d of 256 sums wrong, ( 1, 1 ) is %s", wrongSums, sums[17].ToString() ) );
		Check( wrongDrawn == 0, va( "after External: %d of 64 drawn texels wrong, ( 0, 0 ) is %s", wrongDrawn, drawn[0].ToString() ) );
	}
	pool.EndFrame();
	gpu.WaitIdle();
	gpu.srvPool.Free( addedUav );
	gpu.rtvPool.Free( outputRtv );
	CheckNoLayerErrors( gpu );
}

#if defined( USE_FSR )
// AMD's FidelityFX DLLs from the exe's folder: FSR 3.1 for every device, FSR 4 never on WARP (the ML upscaler needs an
// AMD GPU), Newest() the highest version number, and Pick() Auto that one, FSR 4 without one the same.
void FsrVersions( idTestGpu & gpu ) {
	const idD3D12Fsr fsr( gpu.device );
	printf( "  %s\n", fsr.Status().c_str() );
	if ( !Check( fsr.Available(), fsr.Status().c_str() ) ) {
		return;
	}
	const idD3D12Fsr::version_t * fsr3 = fsr.Newest( 3 );
	Check( fsr3 != nullptr && fsr3->number[1] >= 1 && fsr3->id != 0, "FSR 3.1 in the list" );
	if ( gpu.device.Features().warp ) {
		Check( fsr.Newest( 4 ) == nullptr, "no FSR 4 on WARP" );
	}
	const idD3D12Fsr::version_t * newest = fsr.Newest();
	for ( const idD3D12Fsr::version_t & version : fsr.Versions() ) {
		Check( version.number[0] > 0 && !version.name.IsEmpty(), va( "a version with a name and a number: '%s'", version.name.c_str() ) );
		Check( newest != nullptr && version.number <= newest->number, va( "%s is newer than Newest() %s", version.name.c_str(), newest != nullptr ? newest->name.c_str() : "nullptr" ) );
	}
	// by the id, so that Auto and the version it names share a context
	Check( fsr.Pick( fsrVersion_t::AUTO ) == newest, "Auto picks Newest()" );
	Check( fsr.Pick( fsrVersion_t::FSR3 ) == fsr3, "FSR 3 picks the newest FSR 3" );
	const idD3D12Fsr::version_t * fsr4 = fsr.Newest( 4 );
	Check( fsr.Pick( fsrVersion_t::FSR4 ) == ( fsr4 != nullptr ? fsr4 : newest ), "FSR 4 picks the newest FSR 4, without one Newest()" );
	CheckNoLayerErrors( gpu );
}

// FFX's own answers against ours (Test_FsrPresets), from a context of FSR 3 and of FSR 4 where the device has it: the
// render sizes of the 5 presets at 720p, 1080p, 1440p and 4K, the jitter's phases and each phase's offset (FFX's y
// points down). A device FFX makes no context for has nothing to ask (WARP may be one).
void FsrQueries( idTestGpu & gpu ) {
	idD3D12Fsr fsr( gpu.device );
	if ( !Check( fsr.Available(), fsr.Status().c_str() ) ) {
		return;
	}
	const uint32 messagesBefore = idD3D12Fsr::Messages();
	constexpr std::array<std::array<int, 2>, 4> OUTPUTS = { { { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } } };
	for ( const fsrVersion_t pick : { fsrVersion_t::FSR3, fsrVersion_t::FSR4 } ) {
		const idD3D12Fsr::version_t * version = fsr.Pick( pick );
		if ( version == nullptr ) {
			Check( pick == fsrVersion_t::FSR4, "FSR 3 in the list" );
			continue;
		}
		if ( !fsr.Prepare( 0, 64, 64, version, true, gpu.PendingFence() ) ) {
			Check( gpu.device.Features().warp, va( "%s: a context", version->name.c_str() ) );
			printf( "  %s: FFX makes this device no context, nothing asked\n", version->name.c_str() );
			continue;
		}
		int sizes = 0;
		int phaseCounts = 0;
		int offsets = 0;
		idStr first;
		for ( const std::array<int, 2> & output : OUTPUTS ) {
			for ( int q = 0; q < static_cast<int>( fsrQuality_t::COUNT ); q++ ) {
				const fsrQuality_t quality = static_cast<fsrQuality_t>( q );
				const std::array<int, 2> ours = R_FsrRenderSize( quality, output[0], output[1] );
				const auto theirs = fsr.QueryRenderSize( 0, static_cast<uint32>( output[0] ), static_cast<uint32>( output[1] ), quality );
				if ( !theirs || static_cast<int>( ( *theirs )[0] ) != ours[0] || static_cast<int>( ( *theirs )[1] ) != ours[1] ) {
					first = first.IsEmpty() ? idStr( va( "preset %d at %d x %d: ours %d x %d, FFX's %d x %d", q, output[0], output[1], ours[0], ours[1],
												  theirs ? static_cast<int>( ( *theirs )[0] ) : -1, theirs ? static_cast<int>( ( *theirs )[1] ) : -1 ) )
											: first;
					sizes++;
				}
				const uint32 phases = R_FsrJitterPhases( ours[0], output[0] );
				const std::optional<uint32> theirPhases = fsr.QueryJitterPhases( 0, static_cast<uint32>( ours[0] ), static_cast<uint32>( output[0] ) );
				if ( theirPhases != phases ) {
					first = first.IsEmpty() ? idStr( va( "%d wide to %d: %u phases, FFX's %d", ours[0], output[0], phases,
												  theirPhases ? static_cast<int>( *theirPhases ) : -1 ) )
											: first;
					phaseCounts++;
				}
				for ( uint32 index = 0; index < phases; index++ ) {
					const std::array<float, 2> jitter = R_FsrJitter( index, phases );
					const std::optional<std::array<float, 2>> their = fsr.QueryJitter( 0, index, phases );
					if ( !their || idMath::Fabs( jitter[0] - ( *their )[0] ) > 1e-6f || idMath::Fabs( jitter[1] + ( *their )[1] ) > 1e-6f ) {
						first = first.IsEmpty() ? idStr( va( "phase %u of %u: ours %g %g, FFX's %g %g", index, phases, jitter[0], jitter[1],
													  their ? ( *their )[0] : 0.0f, their ? ( *their )[1] : 0.0f ) )
												: first;
						offsets++;
					}
				}
			}
		}
		Check( sizes == 0 && phaseCounts == 0 && offsets == 0, va( "%s: %d render sizes, %d phase counts and %d offsets are not FFX's (%s)", fsr.Running( 0 ).c_str(), sizes, phaseCounts, offsets, first.c_str() ) );
		printf( "  %s: render sizes, phases and offsets of 5 presets at 4 sizes\n", fsr.Running( 0 ).c_str() );
	}
	Check( idD3D12Fsr::Messages() == messagesBefore, "FFX's checks say nothing" );
	CheckNoLayerErrors( gpu );
}
#endif

// ---- WARP: the HDR scene (R13) -----------------------------------------------------------------------------

[[nodiscard]] float HalfToFloat( uint16 half ) {
	const int exponent = ( half >> 10 ) & 0x1F;
	const int mantissa = half & 0x3FF;
	float value = 0.0f;
	if ( exponent == 0 ) {
		value = std::ldexp( static_cast<float>( mantissa ), -24 );
	} else if ( exponent == 31 ) {
		value = ( mantissa != 0 ) ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
	} else {
		value = std::ldexp( static_cast<float>( mantissa | 0x400 ), exponent - 25 );
	}
	return ( ( half & 0x8000 ) != 0 ) ? -value : value;
}

// An RGBA16F texel as read back.
[[nodiscard]] idVec4 HalfTexel( uint64 texel ) {
	return idVec4( HalfToFloat( static_cast<uint16>( texel ) ), HalfToFloat( static_cast<uint16>( texel >> 16 ) ),
		HalfToFloat( static_cast<uint16>( texel >> 32 ) ), HalfToFloat( static_cast<uint16>( texel >> 48 ) ) );
}

[[nodiscard]] double SrgbEncodeRef( double c ) {
	return ( c <= 0.0031308 ) ? c * 12.92 : 1.055 * std::pow( c, 1.0 / 2.4 ) - 0.055;
}

[[nodiscard]] double SrgbDecodeRef( double c ) {
	return ( c <= 0.04045 ) ? c / 12.92 : std::pow( ( c + 0.055 ) / 1.055, 2.4 );
}

// include/srgb.hlsli against the CPU: 256 inputs, below and above 1, and the round trip.
constexpr const char * COLORSPACE_COMPUTE =
	"#include \"include/srgb.hlsli\"\n"
	"cbuffer Parms : register( b0 ) { uint target; };\n"
	"[numthreads( 64, 1, 1 )]\n"
	"void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
	"	RWTexture2D<float4> output = ResourceDescriptorHeap[target];\n"
	"	const float v = id.x / 255.0;\n"
	"	output[id.xy] = float4( SRGBToLinear( v.xxx ).x, LinearToSRGB( v.xxx ).x, SRGBToLinear( ( v * 4.0 ).xxx ).x,\n"
	"		LinearToSRGB( SRGBToLinear( v.xxx ) ).x );\n"
	"}\n";

void ColorSpace( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	d3d12HlslSource_t source;
	source.name = "test_colorspace";
	source.path = "shaders/test_colorspace.hlsl";
	source.text = COLORSPACE_COMPUTE;
	const auto built = fixture.hlslCompiler.Build( source, shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	if ( !Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		return;
	}
	const d3d12ComputePipeline_t pipeline = D3D12_CreateComputePipeline( gpu.device, computeRoot, built->code, built->reflection, L"test colorspace" );
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = 256;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const idComPtr<ID3D12Resource> target = GraphTarget( gpu, desc );
	if ( !Check( pipeline && target, "the pipeline and the target" ) ) {
		return;
	}
	d3d12ResourceState_t state;
	const d3d12Descriptor_t uav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = desc.Format;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	gpu.srvPool.CreateUav( uav, *target.Get(), uavDesc );

	fixture.Bind();
	const d3d12GraphResource_t output = graph.Import( "colorspace", { target.Get(), &state, {}, uav, {}, 256, 1 } );
	graph.AddPass( "colorspace", d3d12GraphPass_t::COMPUTE, { { output, d3d12GraphAccess_t::UAV, 0 } }, [&]( idD3D12GraphContext & context ) {
		const uint32 index = context.Uav( output );
		const d3d12UploadSpan_t parms = context.Parms( index );
		context.Dispatch( pipeline, &parms, 256 );
	} );
	graph.Execute();
	const std::vector<idVec4> texels = ReadTexels<idVec4>( gpu, *target.Get(), state );
	if ( Check( texels.size() == 256, "the curves are read" ) ) {
		double worst[4] = {};
		for ( int i = 0; i < 256; i++ ) {
			const double v = i / 255.0;
			const double expected[4] = { SrgbDecodeRef( v ), SrgbEncodeRef( v ), SrgbDecodeRef( v * 4.0 ), v };
			for ( int c = 0; c < 4; c++ ) {
				worst[c] = Max( worst[c], std::abs( texels[i][c] - expected[c] ) / Max( 1.0, expected[c] ) );
			}
		}
		Check( worst[0] < 2e-6 && worst[1] < 2e-6, va( "the curves within 2e-6 of the CPU's (%g, %g)", worst[0], worst[1] ) );
		Check( worst[2] < 4e-6, va( "above 1 the decode goes on with the same formula (%g)", worst[2] ) );
		Check( worst[3] < 4e-6, va( "decode then encode gives the input back (%g)", worst[3] ) );
	}
	gpu.srvPool.Free( uav );
	CheckNoLayerErrors( gpu );
}

// ---- WARP: inline ray queries (DXR 1.1) ----------------------------------------------------------------------

// An UPLOAD buffer holding bytes; nullptr only on a lost device.
template<typename T, size_t N>
[[nodiscard]] idComPtr<ID3D12Resource> UploadBytes( idTestGpu & gpu, const std::array<T, N> & values, const wchar_t * name ) {
	idComPtr<ID3D12Resource> buffer = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_UPLOAD, sizeof( values ), D3D12_RESOURCE_STATE_GENERIC_READ, name );
	void * mapped = nullptr;
	const D3D12_RANGE nothingRead = { 0, 0 };
	if ( buffer && gpu.device.Check( buffer->Map( 0, &nothingRead, &mapped ), "Map (test upload)" ) ) {
		memcpy( mapped, values.data(), sizeof( values ) );
		buffer->Unmap( 0, nullptr );
	}
	return buffer;
}

struct testAccelerationStructure_t {
	idComPtr<ID3D12Resource> data; // always in RAYTRACING_ACCELERATION_STRUCTURE
	idComPtr<ID3D12Resource> scratch;
	d3d12ResourceState_t scratchState;
};

// Records the build into the open list, then the UAV barrier the next build or query waits on.
[[nodiscard]] testAccelerationStructure_t BuildAccelerationStructure( idTestGpu & gpu, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS & inputs,
	const wchar_t * name ) {
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
	gpu.device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &inputs, &info );
	testAccelerationStructure_t built;
	built.data = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
		name, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	built.scratch = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, Max( info.ScratchDataSizeInBytes, 256ull ), D3D12_RESOURCE_STATE_COMMON,
		L"test AS scratch", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !Check( built.data && built.scratch && info.ResultDataMaxSizeInBytes > 0, "the acceleration structure and its scratch" ) ) {
		return {};
	}
	built.scratchState.decays = true;
	gpu.barriers.Transition( *built.scratch.Get(), built.scratchState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
	gpu.barriers.Flush();
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
	build.Inputs = inputs;
	build.DestAccelerationStructureData = built.data->GetGPUVirtualAddress();
	build.ScratchAccelerationStructureData = built.scratch->GetGPUVirtualAddress();
	gpu.List().BuildRaytracingAccelerationStructure( &build, 0, nullptr );
	gpu.barriers.Uav( *built.data.Get() );
	gpu.barriers.Flush();
	return built;
}

// Rows 0-3 trace every instance, rows 4-7 the same rays with mask 1. A non-opaque candidate left of x = 10 is
// not committed: the hole an alpha test makes.
constexpr const char * RAY_QUERY_COMPUTE =
	"cbuffer Parms : register( b0 ) { uint results; uint scene; uint width; uint unused; };\n"
	"[numthreads( 8, 8, 1 )]\n"
	"void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
	"	RWByteAddressBuffer output = ResourceDescriptorHeap[results];\n"
	"	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[scene];\n"
	"	RayDesc ray;\n"
	"	ray.Origin = float3( id.x + 0.25, ( id.y & 3 ) + 0.75, 10.0 );\n"
	"	ray.Direction = float3( 0.0, 0.0, -1.0 );\n"
	"	ray.TMin = 0.0;\n"
	"	ray.TMax = 100.0;\n"
	"	RayQuery<RAY_FLAG_NONE> query;\n"
	"	query.TraceRayInline( tlas, RAY_FLAG_NONE, ( id.y < 4 ) ? 0xFF : 0x01, ray );\n"
	"	while ( query.Proceed() ) {\n"
	"		if ( query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE && ray.Origin.x >= 10.0 ) {\n"
	"			query.CommitNonOpaqueTriangleHit();\n"
	"		}\n"
	"	}\n"
	"	const uint offset = ( id.y * width + id.x ) * 32;\n"
	"	if ( query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ) {\n"
	"		output.Store4( offset, uint4( query.CommittedInstanceID(), query.CommittedInstanceIndex(), query.CommittedPrimitiveIndex(),\n"
	"			asuint( query.CommittedRayT() ) ) );\n"
	"		output.Store4( offset + 16, uint4( asuint( query.CommittedTriangleBarycentrics() ), query.CommittedTriangleFrontFace() ? 1 : 0, 1 ) );\n"
	"	} else {\n"
	"		output.Store4( offset, uint4( 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0 ) );\n"
	"		output.Store4( offset + 16, uint4( 0, 0, 0, 0 ) );\n"
	"	}\n"
	"}\n";

/*
	A BLAS of one quad of idDrawVerts (stride 32, 32-bit indexes: the vertex cache's layout), 4 x 4 at z = 0:
	triangle 0 below the diagonal, 1 above. The TLAS holds it twice:

	  instance 0   InstanceID 10, mask 1, opaque               at the origin
	  instance 1   InstanceID 20, mask 2, forced non-opaque    moved by ( 8, 0, -2 )

	16 x 8 rays straight down from z = 10, off the diagonal and the edges; the query reads the TLAS from the heap.
*/
class idTestRayScene {
public:
	static constexpr uint32 WIDTH = 16;
	static constexpr uint32 HEIGHT = 8;
	static constexpr uint32 BYTES = WIDTH * HEIGHT * 32;
	static constexpr std::array<triIndex_t, 6> INDEXES = { 0, 1, 2, 0, 2, 3 };

	explicit idTestRayScene( idTestGpu & gpu );
	~idTestRayScene();
	idTestRayScene( const idTestRayScene & ) = delete;
	idTestRayScene & operator=( const idTestRayScene & ) = delete;
	[[nodiscard]] bool Ready() const { return ready; }
	// Point at this object's geometry.
	[[nodiscard]] D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS BottomInputs() const;
	[[nodiscard]] static D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS TopInputs( D3D12_GPU_VIRTUAL_ADDRESS instances );
	[[nodiscard]] static std::array<D3D12_RAYTRACING_INSTANCE_DESC, 2> Instances( D3D12_GPU_VIRTUAL_ADDRESS bottom );
	// The trace pass into the results, the TLAS's heap index from the pass's context.
	void AddTrace( std::function<uint32( idD3D12GraphContext & )> scene, std::initializer_list<d3d12GraphUse_t> reads );
	void CheckResults( const char * label );
	[[nodiscard]] int Hits(); // of the last trace; -1 when the results cannot be read
	// The traces, then their composite, in one batch of a frame as the game's: the traces' outputs live to the
	// composite (RG3). With async compute between them a direct pass, as its lighting is, for the queue to run beside.
	void TraceAndComposite( const std::function<void()> & trace, const std::function<void()> & composite );

	idTestGpu & gpu;
	idTestCopies fixture;
	idD3D12ComputeRootSignature computeRoot;
	idD3D12ResourcePool pool;
	idD3D12RenderGraph graph;
	d3d12ComputePipeline_t pipeline;
	idComPtr<ID3D12Resource> vertexBuffer;
	idComPtr<ID3D12Resource> indexBuffer;
	idComPtr<ID3D12Resource> results;
	d3d12ResourceState_t resultsState;
	d3d12Descriptor_t resultsUav;
	D3D12_RAYTRACING_GEOMETRY_DESC geometry = {};
	d3d12ComputePipeline_t beside; // fills the direct pass's target

private:
	bool ready = false;
};

idTestRayScene::idTestRayScene( idTestGpu & owner ) : gpu( owner ),
													  fixture( owner ),
													  computeRoot( owner.device, owner.library ),
													  pool( owner.device, owner.graveyard, owner.srvPool, owner.rtvPool ),
													  graph( owner.device, owner, owner.barriers, pool, owner.srvPool, owner.rtvPool, fixture.constants, computeRoot ) {
	if ( !fixture.Ready() ) {
		return;
	}
	Check( gpu.device.Features().raytracingTier >= D3D12_RAYTRACING_TIER_1_1, "ray tracing tier 1.1" );
	d3d12HlslSource_t source;
	source.name = "test_rayquery";
	source.path = "shaders/test_rayquery.hlsl";
	source.text = RAY_QUERY_COMPUTE;
	const auto built = fixture.hlslCompiler.Build( source, shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	if ( !Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		return;
	}
	pipeline = D3D12_CreateComputePipeline( gpu.device, computeRoot, built->code, built->reflection, L"test ray query" );

	std::array<idDrawVert, 4> vertices;
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	for ( size_t i = 0; i < vertices.size(); i++ ) {
		vertices[i].Clear();
		vertices[i].xyz = corners[i];
	}
	vertexBuffer = UploadBytes( gpu, vertices, L"test ray vertices" );
	indexBuffer = UploadBytes( gpu, INDEXES, L"test ray indexes" );
	results = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_STATE_COMMON, L"test ray results",
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !Check( pipeline && vertexBuffer && indexBuffer && results, "the pipeline, the geometry and the results" ) ) {
		return;
	}
	geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	geometry.Triangles.IndexCount = static_cast<UINT>( INDEXES.size() );
	geometry.Triangles.VertexCount = static_cast<UINT>( vertices.size() );
	geometry.Triangles.IndexBuffer = indexBuffer->GetGPUVirtualAddress();
	geometry.Triangles.VertexBuffer = { vertexBuffer->GetGPUVirtualAddress() + DRAWVERT_XYZ_OFFSET, sizeof( idDrawVert ) };
	if ( gpu.asyncCompute ) {
		// one frame to the end: the direct lists after a fork are new ones, bound as fixture.Bind binds a list
		gpu.opened = [this]( ID3D12GraphicsCommandList4 & list ) {
			ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
			list.SetDescriptorHeaps( 2, heaps );
			list.SetGraphicsRootSignature( fixture.root.Get() );
		};
		gpu.computeQueue.Barriers().SetEnhanced( gpu.barriers.Enhanced() );
		gpu.computeQueue.SetBindings( [this]( ID3D12GraphicsCommandList4 & list ) {
			ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
			list.SetDescriptorHeaps( 2, heaps );
		} );
		graph.SetComputeQueue( &gpu.computeQueue );
		graph.BeginFrame( { .asyncCompute = true } );
		beside = GraphCompute( fixture, computeRoot, "FILL" );
		if ( !Check( static_cast<bool>( beside ), "the pass beside the traces" ) ) {
			return;
		}
	}

	resultsState.decays = true;
	resultsUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = BYTES / 4;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	gpu.srvPool.CreateUav( resultsUav, *results.Get(), uavDesc );
	ready = true;
}

idTestRayScene::~idTestRayScene() {
	if ( !gpu.device.IsLost() ) {
		gpu.WaitIdle();
	}
	if ( gpu.asyncCompute ) {
		const idD3D12RenderGraph::stats_t stats = graph.TakeFrameStats();
		const char * forks = va( "%d async passes in %d forks, %d direct beside them", stats.asyncPasses, stats.forks, stats.concurrent );
		printf( "  %s\n", forks );
		Check( stats.forks > 0, forks );
		graph.EndFrame();
		gpu.opened = nullptr;
	}
	if ( resultsUav.IsValid() ) {
		gpu.srvPool.Free( resultsUav );
	}
}

void idTestRayScene::TraceAndComposite( const std::function<void()> & trace, const std::function<void()> & composite ) {
	const bool async = gpu.asyncCompute;
	if ( async ) {
		graph.EndFrame();
	}
	graph.BeginFrame( { .flushPoints = false, .asyncCompute = async } );
	trace();
	if ( async ) {
		constexpr uint32 SIZE = 16;
		const d3d12GraphResource_t target = graph.Create( "test beside", { .format = DXGI_FORMAT_R32G32B32A32_FLOAT, .width = SIZE, .height = SIZE, .unorderedAccess = true } );
		graph.AddPass( "test beside", d3d12GraphPass_t::COMPUTE, { { target, d3d12GraphAccess_t::UAV } }, [this, target]( idD3D12GraphContext & context ) {
				const std::array<uint32, 4> parms = { context.Uav( target ), 0, SIZE, SIZE };
				const d3d12UploadSpan_t span = context.Parms( parms );
				context.Dispatch( beside, &span, SIZE, SIZE ); }, true );
	}
	composite();
	graph.Execute();
	graph.EndFrame();
	if ( async ) {
		graph.BeginFrame( { .asyncCompute = true } );
	}
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS idTestRayScene::BottomInputs() const {
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.NumDescs = 1;
	inputs.pGeometryDescs = &geometry;
	return inputs;
}

D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS idTestRayScene::TopInputs( D3D12_GPU_VIRTUAL_ADDRESS instances ) {
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.NumDescs = 2;
	inputs.InstanceDescs = instances;
	return inputs;
}

std::array<D3D12_RAYTRACING_INSTANCE_DESC, 2> idTestRayScene::Instances( D3D12_GPU_VIRTUAL_ADDRESS bottom ) {
	std::array<D3D12_RAYTRACING_INSTANCE_DESC, 2> instances = {};
	for ( size_t i = 0; i < instances.size(); i++ ) {
		D3D12_RAYTRACING_INSTANCE_DESC & instance = instances[i];
		instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1.0f;
		instance.InstanceID = ( i == 0 ) ? 10 : 20;
		instance.InstanceMask = ( i == 0 ) ? 0x01 : 0x02;
		instance.Flags = ( i == 0 ) ? D3D12_RAYTRACING_INSTANCE_FLAG_NONE : D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
		instance.AccelerationStructure = bottom;
	}
	instances[1].Transform[0][3] = 8.0f;
	instances[1].Transform[2][3] = -2.0f;
	return instances;
}

void idTestRayScene::AddTrace( std::function<uint32( idD3D12GraphContext & )> scene, std::initializer_list<d3d12GraphUse_t> reads ) {
	const d3d12GraphResource_t output = graph.Import( "test ray results", { results.Get(), &resultsState, {}, resultsUav, {}, BYTES, 1 } );
	std::vector<d3d12GraphUse_t> uses( reads );
	uses.push_back( { output, d3d12GraphAccess_t::UAV } );
	graph.AddPass( "trace", d3d12GraphPass_t::COMPUTE, uses, [this, output, scene]( idD3D12GraphContext & context ) {
		const std::array<uint32, 4> parms = { context.Uav( output ), scene( context ), WIDTH, 0 };
		const d3d12UploadSpan_t span = context.Parms( parms );
		context.Dispatch( pipeline, &span, WIDTH, HEIGHT );
	} );
}

int idTestRayScene::Hits() {
	const std::vector<byte> read = gpu.Read( *results.Get(), &resultsState, 0, BYTES );
	if ( read.size() != BYTES ) {
		return -1;
	}
	int hits = 0;
	for ( uint32 ray = 0; ray < WIDTH * HEIGHT; ray++ ) {
		uint32 hit = 0;
		memcpy( &hit, &read[ray * 32 + 28], sizeof( hit ) );
		hits += ( hit != 0 ) ? 1 : 0;
	}
	return hits;
}

void idTestRayScene::CheckResults( const char * label ) {
	const std::vector<byte> read = gpu.Read( *results.Get(), &resultsState, 0, BYTES );
	if ( !Check( read.size() == BYTES, va( "%s: the results are read", label ) ) ) {
		return;
	}
	struct hit_t {
		uint32 instanceId, instanceIndex, primitive;
		float t, u, v;
		uint32 frontFace, hit;
	};
	static_assert( sizeof( hit_t ) == 32 );
	int wrong = 0;
	int hits = 0;
	int frontFaces = 0;
	idStr first;
	for ( uint32 y = 0; y < HEIGHT; y++ ) {
		for ( uint32 x = 0; x < WIDTH; x++ ) {
			hit_t got;
			memcpy( &got, &read[( y * WIDTH + x ) * 32], sizeof( got ) );
			const float ox = x + 0.25f;
			const float oy = ( y & 3 ) + 0.75f;
			const uint32 mask = ( y < 4 ) ? 0xFF : 0x01;
			const bool hit0 = x < 4 && ( mask & 1 ) != 0;
			const bool hit1 = !hit0 && ( mask & 2 ) != 0 && x >= 8 && x < 12 && ox >= 10.0f;
			bool right = ( got.hit != 0 ) == ( hit0 || hit1 );
			if ( right && ( hit0 || hit1 ) ) {
				const float lx = hit0 ? ox : ox - 8.0f;
				const uint32 primitive = ( oy < lx ) ? 0 : 1;
				// barycentrics are the weights of the triangle's second and third vertex
				const float u = ( primitive == 0 ) ? ( lx - oy ) / 4.0f : lx / 4.0f;
				const float v = ( primitive == 0 ) ? oy / 4.0f : ( oy - lx ) / 4.0f;
				right = got.instanceId == ( hit0 ? 10u : 20u ) && got.instanceIndex == ( hit0 ? 0u : 1u ) && got.primitive == primitive
					&& idMath::Fabs( got.t - ( hit0 ? 10.0f : 12.0f ) ) < 1e-4f && idMath::Fabs( got.u - u ) < 1e-5f && idMath::Fabs( got.v - v ) < 1e-5f;
				hits++;
				frontFaces += ( got.frontFace != 0 ) ? 1 : 0;
			}
			if ( !right && wrong++ == 0 ) {
				first = va( "( %u, %u ): hit %u, id %u, index %u, primitive %u, t %g, barycentrics %g %g", x, y, got.hit, got.instanceId,
					got.instanceIndex, got.primitive, got.t, got.u, got.v );
			}
		}
	}
	Check( wrong == 0, va( "%s: %d of %u rays wrong, the first %s", label, wrong, WIDTH * HEIGHT, first.c_str() ) );
	Check( hits == 4 * 4 * 2 + 2 * 4, va( "%s: %d hits, not 40", label, hits ) );
	// the facing convention is the scene's question; one quad seen from one side faces one way
	Check( frontFaces == 0 || frontFaces == hits, va( "%s: %d of %d hits front-facing", label, frontFaces, hits ) );
}

// The structures built straight into the list, the TLAS read through a view of the test's own.
void RayQuery( idTestGpu & gpu ) {
	idTestRayScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	const testAccelerationStructure_t bottom = BuildAccelerationStructure( gpu, scene.BottomInputs(), L"test BLAS" );
	if ( !bottom.data ) {
		return;
	}
	const idComPtr<ID3D12Resource> instanceBuffer = UploadBytes( gpu, idTestRayScene::Instances( bottom.data->GetGPUVirtualAddress() ),
		L"test ray instances" );
	if ( !Check( instanceBuffer != nullptr, "the instance buffer" ) ) {
		return;
	}
	const testAccelerationStructure_t top = BuildAccelerationStructure( gpu, idTestRayScene::TopInputs( instanceBuffer->GetGPUVirtualAddress() ),
		L"test TLAS" );
	if ( !top.data ) {
		return;
	}
	const d3d12Descriptor_t sceneSrv = gpu.srvPool.Allocate();
	gpu.srvPool.CreateAccelerationStructureSrv( sceneSrv, top.data->GetGPUVirtualAddress() );
	scene.fixture.Bind();
	scene.AddTrace( [sceneSrv]( idD3D12GraphContext & ) { return sceneSrv.index; }, {} );
	scene.graph.Execute();
	scene.CheckResults( "direct builds" );
	gpu.WaitIdle();
	gpu.srvPool.Free( sceneSrv );
	CheckNoLayerErrors( gpu );
}

/*
	The same scene as graph passes, built twice as two frames would build it:

	  blas      an imported BLAS ← the quad                    AS_WRITE, scratch a
	  tlas      a pooled TLAS ← the two instances of the BLAS  AS_READ of the BLAS, AS_WRITE, scratch b (a's resource)
	  unused    a TLAS nothing reads                            culled
	  trace     the rays against the TLAS                       AS_READ through the pool's view
*/
void RenderGraphAs( idTestGpu & gpu ) {
	idTestRayScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottomInputs = scene.BottomInputs();
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottomInfo = {};
	gpu.device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &bottomInputs, &bottomInfo );
	const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS topSizeInputs = idTestRayScene::TopInputs( 0 );
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO topInfo = {};
	gpu.device.Get().GetRaytracingAccelerationStructurePrebuildInfo( &topSizeInputs, &topInfo );
	const auto aligned = []( uint64 bytes ) {
		constexpr uint64 ALIGN = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
		return static_cast<uint32>( ( bytes + ALIGN - 1 ) & ~( ALIGN - 1 ) );
	};
	const idComPtr<ID3D12Resource> bottom = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, aligned( bottomInfo.ResultDataMaxSizeInBytes ),
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"test graph BLAS", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !Check( bottom != nullptr, "the BLAS buffer" ) ) {
		return;
	}
	d3d12ResourceState_t bottomState;
	bottomState.current = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
	const d3d12PoolDesc_t topDesc = { .kind = d3d12PoolDesc_t::kind_t::ACCELERATION_STRUCTURE, .width = aligned( topInfo.ResultDataMaxSizeInBytes ) };
	// one scratch description for both builds, so the second takes the first's resource
	const d3d12PoolDesc_t scratchDesc = { .kind = d3d12PoolDesc_t::kind_t::BUFFER,
		.width = aligned( Max( Max( bottomInfo.ScratchDataSizeInBytes, topInfo.ScratchDataSizeInBytes ), 256ull ) ),
		.unorderedAccess = true };
	bool unusedRecorded = false;

	const auto build = [&]() {
		using access = d3d12GraphAccess_t;
		using pass = d3d12GraphPass_t;
		const d3d12GraphResource_t blas = scene.graph.Import( "test BLAS", { bottom.Get(), &bottomState, {}, {}, {}, 0, 0 } );
		const d3d12GraphResource_t tlas = scene.graph.Create( "test TLAS", topDesc );
		const d3d12GraphResource_t unused = scene.graph.Create( "test unused TLAS", topDesc );
		const d3d12GraphResource_t scratchA = scene.graph.Create( "test scratch a", scratchDesc );
		const d3d12GraphResource_t scratchB = scene.graph.Create( "test scratch b", scratchDesc );
		const d3d12GraphResource_t scratchC = scene.graph.Create( "test scratch c", scratchDesc );
		scene.graph.AddPass( "blas", pass::AS_BUILD, { { blas, access::AS_WRITE }, { scratchA, access::UAV } }, [&, blas, scratchA]( idD3D12GraphContext & context ) {
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {};
			desc.Inputs = bottomInputs;
			desc.DestAccelerationStructureData = context.Address( blas );
			desc.ScratchAccelerationStructureData = context.Address( scratchA );
			context.List().BuildRaytracingAccelerationStructure( &desc, 0, nullptr );
		} );
		const auto buildTop = [blas]( d3d12GraphResource_t target, d3d12GraphResource_t scratch ) {
			return [blas, target, scratch]( idD3D12GraphContext & context ) {
				const d3d12UploadSpan_t instances = context.Parms( idTestRayScene::Instances( context.Address( blas ) ) );
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc = {};
				desc.Inputs = idTestRayScene::TopInputs( instances.gpu );
				desc.DestAccelerationStructureData = context.Address( target );
				desc.ScratchAccelerationStructureData = context.Address( scratch );
				context.List().BuildRaytracingAccelerationStructure( &desc, 0, nullptr );
			};
		};
		scene.graph.AddPass( "tlas", pass::AS_BUILD, { { blas, access::AS_READ }, { tlas, access::AS_WRITE }, { scratchB, access::UAV } },
			buildTop( tlas, scratchB ) );
		scene.graph.AddPass( "unused", pass::AS_BUILD, { { blas, access::AS_READ }, { unused, access::AS_WRITE }, { scratchC, access::UAV } },
			[&unusedRecorded]( idD3D12GraphContext & ) { unusedRecorded = true; } );
		scene.AddTrace( [tlas]( idD3D12GraphContext & context ) { return context.Srv( tlas ); }, { { tlas, access::AS_READ } } );
	};

	for ( int frame = 1; frame <= 2; frame++ ) {
		scene.fixture.Bind();
		build();
		scene.graph.Execute();
		const idD3D12RenderGraph::stats_t & stats = scene.graph.LastStats();
		Check( stats.passes == 3 && stats.culled == 1 && stats.transients == 3, va( "frame %d: %d passes, %d culled, %d transients: not 3, 1, 3", frame, stats.passes, stats.culled, stats.transients ) );
		Check( !unusedRecorded, va( "frame %d: the culled build was recorded", frame ) );
		scene.CheckResults( va( "frame %d", frame ) );
		Check( scene.pool.Num() == 2 && scene.pool.CreatedThisFrame() == ( ( frame == 1 ) ? 2 : 0 ), va( "frame %d: %d pooled, %d created: not 2 and %d", frame, scene.pool.Num(), scene.pool.CreatedThisFrame(), ( frame == 1 ) ? 2 : 0 ) );
		scene.pool.EndFrame();
	}
	CheckNoLayerErrors( gpu );
}

// The scene depth (a different value per 4 x 4 block) read by a compute pass as DEPTH_READ, then cleared and read
// again: the graph moves it out of DEPTH_WRITE and the clear moves it back.
constexpr const char * DEPTH_READ_COMPUTE =
	"cbuffer Parms : register( b0 ) { uint depth; uint results; uint width; uint unused; };\n"
	"[numthreads( 8, 8, 1 )]\n"
	"void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
	"	Texture2D<float> input = ResourceDescriptorHeap[depth];\n"
	"	RWByteAddressBuffer output = ResourceDescriptorHeap[results];\n"
	"	output.Store( ( id.y * width + id.x ) * 4, asuint( input.Load( int3( id.xy, 0 ) ) ) );\n"
	"}\n";

void RenderGraphDepth( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	d3d12HlslSource_t source;
	source.name = "test_depthread";
	source.path = "shaders/test_depthread.hlsl";
	source.text = DEPTH_READ_COMPUTE;
	const auto built = fixture.hlslCompiler.Build( source, shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	if ( !Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		return;
	}
	const d3d12ComputePipeline_t pipeline = D3D12_CreateComputePipeline( gpu.device, computeRoot, built->code, built->reflection, L"test depth read" );
	constexpr uint32 SIZE = idTestCopies::SIZE;
	constexpr uint32 BYTES = SIZE * SIZE * 4;
	const idComPtr<ID3D12Resource> results = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_STATE_COMMON,
		L"test depth results", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !Check( pipeline && results, "the pipeline and the results" ) ) {
		return;
	}
	d3d12ResourceState_t resultsState;
	resultsState.decays = true;
	const d3d12Descriptor_t resultsUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = BYTES / 4;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	gpu.srvPool.CreateUav( resultsUav, *results.Get(), uavDesc );

	idD3D12SceneTarget::surface_t & depth = fixture.scene.Depth();
	for ( int round = 1; round <= 2; round++ ) {
		fixture.Bind();
		fixture.FillDepth();
		const d3d12GraphResource_t depths = graph.Import( "test depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, SIZE, SIZE } );
		const d3d12GraphResource_t output = graph.Import( "test depth results", { results.Get(), &resultsState, {}, resultsUav, {}, BYTES, 1 } );
		graph.AddPass( "read depth", d3d12GraphPass_t::COMPUTE, { { depths, d3d12GraphAccess_t::DEPTH_READ }, { output, d3d12GraphAccess_t::UAV } },
			[&, depths, output]( idD3D12GraphContext & context ) {
				const std::array<uint32, 4> parms = { context.Srv( depths ), context.Uav( output ), SIZE, 0 };
				const d3d12UploadSpan_t span = context.Parms( parms );
				context.Dispatch( pipeline, &span, SIZE, SIZE );
			} );
		graph.Execute();
		Check( gpu.barriers.Current( depth.state ) == ( D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE ),
			va( "round %d: the depth is left in DEPTH_READ and shader resource", round ) );
		const std::vector<byte> read = gpu.Read( *results.Get(), &resultsState, 0, BYTES );
		if ( !Check( read.size() == BYTES, va( "round %d: the depths are read", round ) ) ) {
			break;
		}
		int wrong = 0;
		idStr first;
		for ( uint32 row = 0; row < SIZE; row++ ) {
			for ( uint32 column = 0; column < SIZE; column++ ) {
				float got = 0.0f;
				memcpy( &got, &read[( row * SIZE + column ) * 4], sizeof( got ) );
				// the clear stores 24-bit unorm
				constexpr double MAX24 = 16777215.0;
				const float expected = static_cast<float>( std::round( idTestCopies::DepthAt( column, row ) * MAX24 ) / MAX24 );
				if ( idMath::Fabs( got - expected ) > 1e-7f && wrong++ == 0 ) {
					first = va( "( %u, %u ) %.9g, not %.9g", column, row, got, expected );
				}
			}
		}
		Check( wrong == 0, va( "round %d: %d of %u depths wrong, the first %s", round, wrong, SIZE * SIZE, first.c_str() ) );
	}
	gpu.WaitIdle();
	gpu.srvPool.Free( resultsUav );
	CheckNoLayerErrors( gpu );
}

// Per pixel of the targets test: the colour, the second target's x, the depth and the stencil.
constexpr const char * GRAPH_TARGETS_COMPUTE =
	"cbuffer Parms : register( b0 ) { uint color; uint second; uint depth; uint stencil; uint results; uint width; };\n"
	"[numthreads( 8, 8, 1 )]\n"
	"void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
	"	if ( any( id.xy >= width ) ) { return; }\n"
	"	Texture2D<float4> colors = ResourceDescriptorHeap[color];\n"
	"	Texture2D<float4> seconds = ResourceDescriptorHeap[second];\n"
	"	Texture2D<float> depths = ResourceDescriptorHeap[depth];\n"
	"	Texture2D<uint2> stencils = ResourceDescriptorHeap[stencil];\n"
	"	RWByteAddressBuffer output = ResourceDescriptorHeap[results];\n"
	"	const uint at = ( id.y * width + id.x ) * 32;\n"
	"	output.Store4( at, asuint( colors.Load( int3( id.xy, 0 ) ) ) );\n"
	"	output.Store4( at + 16, uint4( asuint( seconds.Load( int3( id.xy, 0 ) ).x ), asuint( depths.Load( int3( id.xy, 0 ) ) ),\n"
	"		stencils.Load( int3( id.xy, 0 ) ).y, 0 ) );\n"
	"}\n";

constexpr uint32 TARGETS_SIZE = 8;

/*
	Raster passes into declared targets, built twice as two frames would build them:

	  clear     colour CLEAR ( 1, 2, 3, 4 ), depth CLEAR 0.25 and stencil 9    records nothing
	  blend     colour LOAD, + ( 0.5, 2, 1, 0.25 )                           the load keeps clear
	  unused    other DONT_CARE                                              culled: nothing reads other
	  read      second CLEAR ( 5, 6, 7, 8 ), the depth read-only             its views beside the read-only DSV
	  resolve   colour, second.x, depth and stencil into results             compute, DEPTH_READ
	  lone      clear a transient, then load it in a pass never culled      only the load keeps the clear
*/
void RenderGraphTargets( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool, &fixture.dsvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	d3d12HlslSource_t source;
	source.name = "test_graphtargets";
	source.path = "shaders/test_graphtargets.hlsl";
	source.text = GRAPH_TARGETS_COMPUTE;
	const auto built = fixture.hlslCompiler.Build( source, shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	const auto factor = fixture.hlslCompiler.Build( GraphSource( GRAPH_PIXEL, "FACTOR" ), shaderStageType_t::FRAGMENT, hlslParms_t::ANY );
	if ( !Check( built.has_value(), built ? "" : built.error().c_str() ) || !Check( factor.has_value(), factor ? "" : factor.error().c_str() ) ) {
		return;
	}
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	constexpr uint32 STRIDE = 32;
	constexpr uint32 BYTES = TARGETS_SIZE * TARGETS_SIZE * STRIDE;
	const d3d12ComputePipeline_t resolve = D3D12_CreateComputePipeline( gpu.device, computeRoot, built->code, built->reflection, L"test graph targets" );
	const idComPtr<ID3D12PipelineState> addPso = fixture.passes.CreatePipeline( factor->code, FLOAT4, static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ),
		L"test graph targets add", d3d12PassBlend_t::ADD );
	const idComPtr<ID3D12Resource> results = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, BYTES, D3D12_RESOURCE_STATE_COMMON,
		L"test graph targets results", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	if ( !Check( computeRoot.Get() && resolve && addPso && results, "the pipelines and the results" ) ) {
		return;
	}
	d3d12ResourceState_t resultsState;
	resultsState.decays = true;
	const d3d12Descriptor_t resultsUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = BYTES / 4;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	gpu.srvPool.CreateUav( resultsUav, *results.Get(), uavDesc );

	bool unusedRecorded = false;
	bool distinctViews = false;
	bool loneCleared = false;
	for ( int frame = 1; frame <= 2; frame++ ) {
		constexpr d3d12PoolDesc_t TARGET = { .format = FLOAT4, .width = TARGETS_SIZE, .height = TARGETS_SIZE, .renderTarget = true };
		constexpr d3d12PoolDesc_t DEPTH = { .format = DXGI_FORMAT_R24G8_TYPELESS, .width = TARGETS_SIZE, .height = TARGETS_SIZE, .depthStencil = true };
		using access = d3d12GraphAccess_t;
		using load = d3d12GraphLoad_t;
		fixture.Bind();
		const d3d12GraphResource_t color = graph.Create( "test color", TARGET );
		const d3d12GraphResource_t second = graph.Create( "test second", TARGET );
		const d3d12GraphResource_t other = graph.Create( "test other", TARGET );
		const d3d12GraphResource_t depth = graph.Create( "test depth", DEPTH );
		const d3d12GraphResource_t lone = graph.Create( "test lone", TARGET );
		const d3d12GraphResource_t output = graph.Import( "test targets results", { results.Get(), &resultsState, {}, resultsUav, {}, BYTES, 1 } );

		d3d12GraphTargets_t cleared;
		cleared.color[0] = { color, 0, false, load::CLEAR, { 1.0f, 2.0f, 3.0f, 4.0f } };
		cleared.numColor = 1;
		cleared.depth = { depth, true, load::CLEAR, 0.25f, 9 };
		graph.AddPass( "clear", cleared, {}, []( idD3D12GraphContext & ) {} );
		d3d12GraphTargets_t blended;
		blended.color[0] = { color };
		blended.numColor = 1;
		graph.AddPass( "blend", blended, {}, [&addPso]( idD3D12GraphContext & context ) {
			const d3d12UploadSpan_t span = context.Parms( std::array<uint32, 2>{} );
			context.Draw( *addPso.Get(), { 0, 0, TARGETS_SIZE, TARGETS_SIZE }, span );
		} );
		d3d12GraphTargets_t unused;
		unused.color[0] = { other, 0, false, load::DONT_CARE };
		unused.numColor = 1;
		graph.AddPass( "unused", unused, {}, [&unusedRecorded]( idD3D12GraphContext & ) {
			unusedRecorded = true;
		} );
		d3d12GraphTargets_t read;
		read.color[0] = { second, 0, false, load::CLEAR, { 5.0f, 6.0f, 7.0f, 8.0f } };
		read.numColor = 1;
		read.depth = { depth, false };
		graph.AddPass( "read", read, {}, [&distinctViews, depth]( idD3D12GraphContext & context ) {
			distinctViews = ( context.Srv( depth ) != context.StencilSrv( depth ) );
		} );
		graph.AddPass( "resolve", d3d12GraphPass_t::COMPUTE,
			{ { color, access::SRV }, { second, access::SRV }, { depth, access::DEPTH_READ }, { output, access::UAV } },
			[&resolve, color, second, depth, output]( idD3D12GraphContext & context ) {
				const std::array<uint32, 8> parms = { context.Srv( color ), context.Srv( second ), context.Srv( depth ), context.StencilSrv( depth ),
					context.Uav( output ), TARGETS_SIZE, 0, 0 };
				const d3d12UploadSpan_t span = context.Parms( parms );
				context.Dispatch( resolve, &span, TARGETS_SIZE, TARGETS_SIZE );
			} );
		d3d12GraphTargets_t loneClear;
		loneClear.color[0] = { lone, 0, false, load::CLEAR };
		loneClear.numColor = 1;
		loneCleared = false;
		graph.AddPass( "lone clear", loneClear, {}, [&loneCleared]( idD3D12GraphContext & ) {
			loneCleared = true;
		} );
		d3d12GraphTargets_t loneLoad;
		loneLoad.color[0] = { lone };
		loneLoad.numColor = 1;
		graph.AddPass( "lone load", loneLoad, {}, []( idD3D12GraphContext & ) {}, true );
		graph.Execute();

		// lone takes the resource colour had: its first pass comes after colour's last
		const idD3D12RenderGraph::stats_t & stats = graph.LastStats();
		// lone load keeps the targets lone clear bound (RG3): the only pair with the same ones, loaded. The colour
		// (blend → resolve) and the depth (clear → read) change state across a pass: their transitions split (RG4)
		Check( stats.passes == 6 && stats.culled == 1 && stats.transients == 4 && stats.clears == 4 && stats.merged == 1 && stats.splits == 2,
			va( "frame %d: %d passes, %d culled, %d transients, %d clears, %d merged, %d splits: not 6, 1, 4, 4, 1, 2", frame, stats.passes,
				stats.culled, stats.transients, stats.clears, stats.merged, stats.splits ) );
		Check( !unusedRecorded && distinctViews && loneCleared,
			va( "frame %d: the culled pass was not recorded, the depth and stencil views differ, the loaded target was cleared", frame ) );
		Check( pool.CreatedThisFrame() == ( frame == 1 ? 3 : 0 ) && pool.Num() == 3,
			va( "frame %d: %d pooled resources, %d created", frame, pool.Num(), pool.CreatedThisFrame() ) );
		const std::vector<byte> resolved = gpu.Read( *results.Get(), &resultsState, 0, BYTES );
		if ( Check( resolved.size() == BYTES, va( "frame %d: the results are read", frame ) ) ) {
			constexpr double MAX24 = 16777215.0; // the depth is 24-bit unorm
			const float depthExpected = static_cast<float>( std::round( 0.25 * MAX24 ) / MAX24 );
			const idVec4 colorExpected( 1.5f, 4.0f, 4.0f, 4.25f );
			int wrong = 0;
			idStr first;
			for ( uint32 pixel = 0; pixel < TARGETS_SIZE * TARGETS_SIZE; pixel++ ) {
				idVec4 got;
				float secondX = 0.0f;
				float depthGot = 0.0f;
				uint32 stencilGot = 0;
				memcpy( got.ToFloatPtr(), &resolved[pixel * STRIDE], sizeof( float ) * 4 );
				memcpy( &secondX, &resolved[pixel * STRIDE + 16], sizeof( float ) );
				memcpy( &depthGot, &resolved[pixel * STRIDE + 20], sizeof( float ) );
				memcpy( &stencilGot, &resolved[pixel * STRIDE + 24], sizeof( uint32 ) );
				const bool right = got == colorExpected && secondX == 5.0f && idMath::Fabs( depthGot - depthExpected ) <= 1e-7f && stencilGot == 9;
				if ( !right && wrong++ == 0 ) {
					first = va( "%u: %s, %g, %.9g, %u", pixel, got.ToString(), secondX, depthGot, stencilGot );
				}
			}
			Check( wrong == 0, va( "frame %d: %d of %u pixels wrong, the first %s", frame, wrong, TARGETS_SIZE * TARGETS_SIZE, first.c_str() ) );
		}
		pool.EndFrame();
	}
	const idD3D12RenderGraph::stats_t framed = graph.TakeFrameStats();
	Check( framed.executes == 2 && framed.passes == 12 && framed.culled == 2 && framed.clears == 8 && framed.merged == 2,
		va( "the frames' stats: %d executes, %d passes, %d culled, %d clears, %d merged", framed.executes, framed.passes, framed.culled,
			framed.clears, framed.merged ) );
	Check( graph.TakeFrameStats().executes == 0, "a take empties the frame's stats" );

	for ( uint64 frame = 0; frame <= idD3D12ResourcePool::UNUSED_FRAMES; frame++ ) {
		pool.EndFrame();
	}
	Check( pool.Num() == 0 && pool.Bytes() == 0, va( "%d pooled resources after the unused frames, the depth's views with them", pool.Num() ) );
	gpu.WaitIdle(); // the graves of the DSVs go back into the fixture's pool while it lives
	gpu.srvPool.Free( resultsUav );
	CheckNoLayerErrors( gpu );
}

/*
	Placed transients (RG5), four frames of two textures that live one after the other and one that is never written:

	  fill a, a out     a = fill, outA = a + 1               a: a target and UAV; aliased in (fresh memory, then b's)
	  fill b, b out     b = fill, outB = b + 1               b: a UAV only, so another resource at a's offset, aliased in
	  frames 3 and 4    only a's passes                      aliased in after b, then nothing: it alone held the memory
	  frame 5, poison   outA = peek + 1, peek never written  peek is the poison
*/
void GraphAliasing( idTestGpu & gpu ) {
	gpu.device.SetGraphAliasing( 1 );
	if ( gpu.device.HeapsByKind() ) {
		printf( "  no resource heap tier 2: heaps by kind (GraphHeapsByKind)\n" );
		return;
	}
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = textureDesc.Height = 16;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const std::array<idComPtr<ID3D12Resource>, 2> outputs = { GraphTarget( gpu, textureDesc ), GraphTarget( gpu, textureDesc ) };
	if ( !Check( computeRoot.Get() && fill && add && outputs[0] && outputs[1], "the pipelines and the outputs" ) ) {
		return;
	}
	std::array<d3d12ResourceState_t, 2> outputStates;
	std::array<d3d12Descriptor_t, 2> outputUavs;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = FLOAT4;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	for ( int i = 0; i < 2; i++ ) {
		outputUavs[i] = gpu.srvPool.Allocate();
		gpu.srvPool.CreateUav( outputUavs[i], *outputs[i].Get(), uavDesc );
	}
	constexpr d3d12PoolDesc_t A = { .format = FLOAT4, .width = 16, .height = 16, .renderTarget = true, .unorderedAccess = true };
	constexpr d3d12PoolDesc_t B = { .format = FLOAT4, .width = 16, .height = 16, .unorderedAccess = true };
	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;
	std::array<const ID3D12Resource *, 2> placedAs = {};
	const auto dispatch = [&]( const d3d12ComputePipeline_t & pipeline, d3d12GraphResource_t target, std::optional<d3d12GraphResource_t> source,
							  const ID3D12Resource ** seen ) {
		return [&pipeline, target, source, seen]( idD3D12GraphContext & context ) {
			if ( seen != nullptr ) {
				*seen = &context.Resource( target );
			}
			const std::array<uint32, 4> parms = { context.Uav( target ), source ? context.Srv( *source ) : 0, 16, 16 };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, 16, 16 );
		};
	};
	const auto build = [&]( bool withB ) {
		fixture.Bind();
		const d3d12GraphResource_t a = graph.Create( "test a", A );
		const d3d12GraphResource_t outA = graph.Import( "test out a", { outputs[0].Get(), &outputStates[0], {}, outputUavs[0], {}, 16, 16 } );
		graph.AddPass( "fill a", pass::COMPUTE, { { a, access::UAV } }, dispatch( fill, a, std::nullopt, &placedAs[0] ) );
		graph.AddPass( "a out", pass::COMPUTE, { { a, access::SRV }, { outA, access::UAV } }, dispatch( add, outA, a, nullptr ) );
		if ( withB ) {
			const d3d12GraphResource_t b = graph.Create( "test b", B );
			const d3d12GraphResource_t outB = graph.Import( "test out b", { outputs[1].Get(), &outputStates[1], {}, outputUavs[1], {}, 16, 16 } );
			graph.AddPass( "fill b", pass::COMPUTE, { { b, access::UAV } }, dispatch( fill, b, std::nullopt, &placedAs[1] ) );
			graph.AddPass( "b out", pass::COMPUTE, { { b, access::SRV }, { outB, access::UAV } }, dispatch( add, outB, b, nullptr ) );
		}
		graph.Execute();
	};
	const auto filled = [&]( int output, const idVec4 & plus ) {
		const std::vector<idVec4> texels = ReadTexels<idVec4>( gpu, *outputs[output].Get(), outputStates[output] );
		int wrong = 0;
		for ( int y = 0; y < 16 && texels.size() == 256; y++ ) {
			for ( int x = 0; x < 16; x++ ) {
				wrong += ( texels[y * 16 + x] != idVec4( x + 1.0f, y + 1.0f, 2.5f, 2.0f ) + plus ) ? 1 : 0;
			}
		}
		return texels.size() == 256 && wrong == 0;
	};

	for ( int frame = 1; frame <= 4; frame++ ) {
		const bool withB = ( frame <= 2 );
		build( withB );
		const int activations = graph.LastStats().activations;
		const int expected = withB ? 2 : ( frame == 3 ) ? 1
														: 0;
		Check( activations == expected, va( "frame %d: %d aliased in, not %d", frame, activations, expected ) );
		Check( filled( 0, idVec4( 0, 0, 0, 0 ) ) && ( !withB || filled( 1, idVec4( 0, 0, 0, 0 ) ) ), va( "frame %d: the outputs", frame ) );
		Check( pool.CreatedThisFrame() == ( frame == 1 ? 2 : 0 ) && pool.Num() == 2 && pool.Heaps() == 1,
			va( "frame %d: %d pooled, %d created, %d heaps: not 2, %d, 1", frame, pool.Num(), pool.CreatedThisFrame(), pool.Heaps(), frame == 1 ? 2 : 0 ) );
		if ( frame == 1 ) {
			const d3d12PooledResource_t * placedA = pool.Find( placedAs[0] );
			const d3d12PooledResource_t * placedB = pool.Find( placedAs[1] );
			Check( placedA != nullptr && placedB != nullptr && placedA != placedB && placedA->heap != nullptr && placedA->heap == placedB->heap
					&& placedA->offset == placedB->offset,
				"a and b: two resources at one offset of one heap" );
		}
		CheckNoLayerErrors( gpu );
		pool.EndFrame();
	}

	idD3D12RenderGraph::frameOptions_t poisoned;
	poisoned.poison = true;
	graph.BeginFrame( poisoned );
	fixture.Bind();
	const d3d12GraphResource_t peek = graph.Create( "test peek", A );
	const d3d12GraphResource_t outA = graph.Import( "test out a", { outputs[0].Get(), &outputStates[0], {}, outputUavs[0], {}, 16, 16 } );
	graph.AddPass( "peek out", pass::COMPUTE, { { peek, access::SRV }, { outA, access::UAV } }, dispatch( add, outA, peek, nullptr ) );
	graph.Execute();
	graph.EndFrame();
	const std::vector<idVec4> poison = ReadTexels<idVec4>( gpu, *outputs[0].Get(), outputStates[0] );
	Check( poison.size() == 256 && poison[0] == idVec4( 65.0f, 1.0f, 65.0f, 2.0f ) && poison[255] == poison[0],
		va( "poison: what no pass wrote reads as the poison, ( 0, 0 ) is %s", poison.empty() ? "" : poison[0].ToString() ) );
	CheckNoLayerErrors( gpu );

	// w, then x and y at once over its two halves: w goes out of use once, at x, not again at y. y may take more than
	// its texels (AMD gives a 64x64 target 128 KB), so it only has to start in w's memory.
	{
		constexpr d3d12PoolDesc_t W = { .format = FLOAT4, .width = 64, .height = 128, .unorderedAccess = true };
		constexpr d3d12PoolDesc_t X = { .format = FLOAT4, .width = 64, .height = 64, .unorderedAccess = true };
		constexpr d3d12PoolDesc_t Y = { .format = FLOAT4, .width = 64, .height = 64, .renderTarget = true, .unorderedAccess = true };
		graph.BeginFrame( {} );
		fixture.Bind();
		const d3d12GraphResource_t w = graph.Create( "test w", W );
		const d3d12GraphResource_t x = graph.Create( "test x", X );
		const d3d12GraphResource_t y = graph.Create( "test y", Y );
		std::array<d3d12GraphResource_t, 2> out;
		for ( int i = 0; i < 2; i++ ) {
			out[i] = graph.Import( "test out", { outputs[i].Get(), &outputStates[i], {}, outputUavs[i], {}, 16, 16 } );
		}
		std::array<const ID3D12Resource *, 3> seen = {};
		graph.AddPass( "fill w", pass::COMPUTE, { { w, access::UAV } }, dispatch( fill, w, std::nullopt, &seen[0] ) );
		graph.AddPass( "w out", pass::COMPUTE, { { w, access::SRV }, { out[0], access::UAV } }, dispatch( add, out[0], w, nullptr ) );
		graph.AddPass( "fill x", pass::COMPUTE, { { x, access::UAV } }, dispatch( fill, x, std::nullopt, &seen[1] ) );
		graph.AddPass( "fill y", pass::COMPUTE, { { y, access::UAV } }, dispatch( fill, y, std::nullopt, &seen[2] ) );
		graph.AddPass( "x out", pass::COMPUTE, { { x, access::SRV }, { out[0], access::UAV } }, dispatch( add, out[0], x, nullptr ) );
		graph.AddPass( "y out", pass::COMPUTE, { { y, access::SRV }, { out[1], access::UAV } }, dispatch( add, out[1], y, nullptr ) );
		graph.Execute();
		graph.EndFrame();
		const d3d12PooledResource_t * placed[3] = { pool.Find( seen[0] ), pool.Find( seen[1] ), pool.Find( seen[2] ) };
		const bool halves = placed[0] != nullptr && placed[1] != nullptr && placed[2] != nullptr && placed[1]->heap == placed[0]->heap
			&& placed[2]->heap == placed[0]->heap && placed[1]->offset == placed[0]->offset && placed[2]->offset >= placed[1]->offset + placed[1]->bytes
			&& placed[1]->offset + placed[1]->bytes <= placed[0]->offset + placed[0]->bytes && placed[2]->offset < placed[0]->offset + placed[0]->bytes;
		Check( halves, va( "x and y in w's memory: w %llu+%llu, x %llu+%llu, y %llu+%llu", placed[0] ? placed[0]->offset : 0ull, placed[0] ? placed[0]->bytes : 0ull, placed[1] ? placed[1]->offset : 0ull, placed[1] ? placed[1]->bytes : 0ull, placed[2] ? placed[2]->offset : 0ull, placed[2] ? placed[2]->bytes : 0ull ) );
		Check( filled( 0, idVec4( 0, 0, 0, 0 ) ) && filled( 1, idVec4( 0, 0, 0, 0 ) ), "x and y over w: the outputs" );
		CheckNoLayerErrors( gpu );
		pool.EndFrame();
	}

	// three 16 MB textures at once: two heaps of 32 MB, given up at the frame's end for one of 48 MB, which the
	// next frame fits in and keeps
	constexpr d3d12PoolDesc_t BIG = { .format = FLOAT4, .width = 1024, .height = 1024, .unorderedAccess = true };
	const int consolidations = pool.Consolidations();
	for ( int frame = 1; frame <= 3; frame++ ) {
		graph.BeginFrame( {} );
		fixture.Bind();
		std::vector<d3d12GraphUse_t> uses = { { graph.Import( "test out a", { outputs[0].Get(), &outputStates[0], {}, outputUavs[0], {}, 16, 16 } ), access::UAV } };
		for ( int i = 0; i < 3; i++ ) {
			uses.push_back( { graph.Create( "test big", BIG ), access::UAV, 0 } );
		}
		graph.AddPass( "big", pass::COMPUTE, uses, []( idD3D12GraphContext & ) {} );
		graph.Execute();
		graph.EndFrame();
		const int created = pool.CreatedThisFrame();
		pool.EndFrame();
		const int heaps = ( frame == 1 ) ? 0 : 1;
		Check( pool.Consolidations() == consolidations + 1 && pool.Heaps() == heaps && pool.HeapBytes() == ( heaps * 48ull << 20 ) && created == ( frame == 3 ? 0 : 3 ),
			va( "frame %d of the big ones: %d consolidations, %d heaps of %.0f MB, %d created", frame, pool.Consolidations() - consolidations, pool.Heaps(),
				pool.HeapBytes() / 1048576.0, created ) );
	}

	// 12 and 12 MB, the first released, then 16 MB: two heaps for a peak of 28 MB, under one heap's 32. Given up for
	// one of 32 MB, which the same order overflows, then for one of both heaps' 64 MB, which is kept
	{
		idD3D12ResourcePool lean( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
		constexpr d3d12PoolDesc_t TWELVE = { .format = FLOAT4, .width = 1024, .height = 768, .unorderedAccess = true };
		for ( int frame = 1; frame <= 4; frame++ ) {
			d3d12PooledResource_t * first = lean.Acquire( TWELVE, "test first" );
			d3d12PooledResource_t * second = lean.Acquire( TWELVE, "test second" );
			if ( !Check( first != nullptr && second != nullptr, "the two of 12 MB" ) ) {
				break;
			}
			lean.Release( *first );
			d3d12PooledResource_t * third = lean.Acquire( BIG, "test third" );
			if ( !Check( third != nullptr, "the one of 16 MB" ) ) {
				break;
			}
			lean.Release( *second );
			lean.Release( *third );
			const int created = lean.CreatedThisFrame();
			lean.EndFrame();
			const int heaps = ( frame <= 2 ) ? 0 : 1;
			Check( lean.Consolidations() == Min( frame, 2 ) && lean.Heaps() == heaps && lean.HeapBytes() == ( heaps * 64ull << 20 ) && created == ( frame == 4 ? 0 : 3 ),
				va( "frame %d of a peak under one heap: %d consolidations, %d heaps of %.0f MB, %d created", frame, lean.Consolidations(), lean.Heaps(),
					lean.HeapBytes() / 1048576.0, created ) );
		}
	}
	CheckNoLayerErrors( gpu );
	gpu.WaitIdle();
	for ( const d3d12Descriptor_t uav : outputUavs ) {
		gpu.srvPool.Free( uav );
	}
}

/*
	Heaps by kind (RG5: resource heap tier 1, or r_d3d12GraphAliasing 2):

	  target, texture, buffer   at once: a heap each, of its kind
	  target released, then     another UAV texture: in the textures' heap, never the target's memory
	  second target             at the first's offset in the targets' heap, aliased in
*/
void GraphHeapsByKind( idTestGpu & gpu ) {
	gpu.device.SetGraphAliasing( 2 );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	if ( !Check( pool.Placed() && pool.ByKind(), "placed in heaps by kind" ) ) {
		return;
	}
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	constexpr d3d12PoolDesc_t TARGET = { .format = FLOAT4, .width = 64, .height = 64, .renderTarget = true };
	constexpr d3d12PoolDesc_t SMALL_TARGET = { .format = FLOAT4, .width = 32, .height = 32, .renderTarget = true };
	constexpr d3d12PoolDesc_t TEXTURE = { .format = FLOAT4, .width = 64, .height = 64, .unorderedAccess = true };
	constexpr d3d12PoolDesc_t BUFFER = { .kind = d3d12PoolDesc_t::kind_t::BUFFER, .width = 65536, .unorderedAccess = true };
	d3d12PooledResource_t * target = pool.Acquire( TARGET, "test target" );
	d3d12PooledResource_t * texture = pool.Acquire( TEXTURE, "test texture" );
	d3d12PooledResource_t * buffer = pool.Acquire( BUFFER, "test buffer" );
	if ( !Check( target != nullptr && texture != nullptr && buffer != nullptr, "three resources" ) ) {
		return;
	}
	Check( pool.Heaps() == 3 && target->heap != texture->heap && texture->heap != buffer->heap && target->heap != buffer->heap,
		va( "a heap per kind: %d heaps", pool.Heaps() ) );
	pool.Release( *target );
	d3d12PooledResource_t * other = pool.Acquire( TEXTURE, "test other texture" );
	d3d12PooledResource_t * second = pool.Acquire( SMALL_TARGET, "test second target" );
	if ( Check( other != nullptr && second != nullptr, "two more" ) ) {
		Check( other->heap == texture->heap && other->offset != texture->offset, "the other texture beside the first, not in the targets' heap" );
		Check( second->heap == target->heap && second->offset == target->offset && second->activate && pool.Heaps() == 3,
			"the second target over the first, aliased in" );
		pool.Release( *other );
		pool.Release( *second );
	}
	pool.Release( *texture );
	pool.Release( *buffer );
	pool.EndFrame();
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	Kept transients (RG5), a history a later frame reads:

	  frame 1   fill h, kept: the fill stays though nothing reads it, h stays acquired after the frame
	  frame 2   h adopted (twice: one node), out = h + 1; g = h + 1 kept in its place: h goes back at its last use,
	            and a transient after it takes it again
	  frame 3   g adopted and kept again (a screenshot): out = g + 1, g still acquired
	  frame 4   g adopted, kept, dropped while the graph holds it: back in the pool at its last use
	  heaps     placed: a kept one and three big ones over two heaps, given up for one; the kept one's heap retires,
	            the next frame reads it from there and places the rest in the new heap, and the old one goes after it
*/
void GraphKeep( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = textureDesc.Height = 16;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const std::array<idComPtr<ID3D12Resource>, 2> outputs = { GraphTarget( gpu, textureDesc ), GraphTarget( gpu, textureDesc ) };
	if ( !Check( computeRoot.Get() && fill && add && outputs[0] && outputs[1], "the pipelines and the outputs" ) ) {
		return;
	}
	std::array<d3d12ResourceState_t, 2> outputStates;
	std::array<d3d12Descriptor_t, 2> outputUavs;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = FLOAT4;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	for ( int i = 0; i < 2; i++ ) {
		outputUavs[i] = gpu.srvPool.Allocate();
		gpu.srvPool.CreateUav( outputUavs[i], *outputs[i].Get(), uavDesc );
	}
	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;
	const auto dispatch = [&]( const d3d12ComputePipeline_t & pipeline, d3d12GraphResource_t target, std::optional<d3d12GraphResource_t> source,
							  const ID3D12Resource ** seen ) {
		return [&pipeline, target, source, seen]( idD3D12GraphContext & context ) {
			if ( seen != nullptr ) {
				*seen = &context.Resource( target );
			}
			const std::array<uint32, 4> parms = { context.Uav( target ), source ? context.Srv( *source ) : 0, 16, 16 };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, 16, 16 );
		};
	};
	// the fill's texels plus plus
	const auto filled = [&]( int output, float plus ) {
		const std::vector<idVec4> texels = ReadTexels<idVec4>( gpu, *outputs[output].Get(), outputStates[output] );
		int wrong = 0;
		for ( int y = 0; y < 16 && texels.size() == 256; y++ ) {
			for ( int x = 0; x < 16; x++ ) {
				wrong += ( texels[y * 16 + x] != idVec4( x + plus, y + plus, 1.5f + plus, 1.0f + plus ) ) ? 1 : 0;
			}
		}
		return texels.size() == 256 && wrong == 0;
	};

	{
		idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
		idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
		const auto out = [&]( int i ) { return graph.Import( "test out", { outputs[i].Get(), &outputStates[i], {}, outputUavs[i], {}, 16, 16 } ); };
		const auto frameEnd = [&]() {
			graph.Execute();
			graph.EndFrame();
			pool.EndFrame();
		};
		constexpr d3d12PoolDesc_t H = { .format = FLOAT4, .width = 16, .height = 16, .unorderedAccess = true };
		d3d12KeptResource_t kept;

		graph.BeginFrame( {} );
		fixture.Bind();
		const d3d12GraphResource_t h = graph.Create( "test h", H );
		const ID3D12Resource * seenH = nullptr;
		graph.AddPass( "fill h", pass::COMPUTE, { { h, access::UAV } }, dispatch( fill, h, std::nullopt, &seenH ) );
		graph.Keep( h, kept );
		frameEnd();
		Check( graph.LastStats().passes == 1 && kept.pooled != nullptr && kept.pooled->inUse && kept.pooled->resource.Get() == seenH,
			"frame 1: the fill stays, h acquired after the frame" );

		graph.BeginFrame( {} );
		fixture.Bind();
		const d3d12GraphResource_t adopted = graph.Adopt( "test h before", kept );
		Check( adopted.IsValid() && graph.Adopt( "test h again", kept ) == adopted && kept.pooled == nullptr, "frame 2: h adopted, one node" );
		const d3d12GraphResource_t g = graph.Create( "test g", H );
		const d3d12GraphResource_t after = graph.Create( "test after", H );
		const d3d12GraphResource_t out0 = out( 0 );
		const d3d12GraphResource_t out1 = out( 1 );
		const ID3D12Resource * seenG = nullptr;
		const ID3D12Resource * seenAfter = nullptr;
		graph.AddPass( "h out", pass::COMPUTE, { { adopted, access::SRV }, { out0, access::UAV } }, dispatch( add, out0, adopted, nullptr ) );
		graph.AddPass( "g", pass::COMPUTE, { { adopted, access::SRV }, { g, access::UAV } }, dispatch( add, g, adopted, &seenG ) );
		graph.Keep( g, kept );
		graph.AddPass( "fill after", pass::COMPUTE, { { after, access::UAV } }, dispatch( fill, after, std::nullopt, &seenAfter ) );
		graph.AddPass( "after out", pass::COMPUTE, { { after, access::SRV }, { out1, access::UAV } }, dispatch( add, out1, after, nullptr ) );
		frameEnd();
		const d3d12PooledResource_t * pooledH = pool.Find( seenH );
		Check( filled( 0, 1.0f ) && filled( 1, 1.0f ), "frame 2: h as frame 1 filled it, and the transient after it" );
		Check( kept.pooled != nullptr && kept.pooled->inUse && kept.pooled->resource.Get() == seenG && pooledH != nullptr && !pooledH->inUse && seenAfter == seenH,
			"frame 2: g kept, h back in the pool at its last use and taken again after it" );

		graph.BeginFrame( {} );
		fixture.Bind();
		const d3d12GraphResource_t shot = graph.Adopt( "test g before", kept );
		const d3d12GraphResource_t shotOut = out( 0 );
		graph.AddPass( "g out", pass::COMPUTE, { { shot, access::SRV }, { shotOut, access::UAV } }, dispatch( add, shotOut, shot, nullptr ) );
		graph.Keep( shot, kept );
		frameEnd();
		Check( filled( 0, 2.0f ) && kept.pooled != nullptr && kept.pooled->inUse && kept.pooled->resource.Get() == seenG, "frame 3: g + 1, g kept again" );

		d3d12PooledResource_t * pooledG = kept.pooled;
		graph.BeginFrame( {} );
		fixture.Bind();
		const d3d12GraphResource_t dropped = graph.Adopt( "test g dropped", kept );
		const d3d12GraphResource_t droppedOut = out( 1 );
		graph.AddPass( "g out", pass::COMPUTE, { { dropped, access::SRV }, { droppedOut, access::UAV } }, dispatch( add, droppedOut, dropped, nullptr ) );
		graph.Keep( dropped, kept );
		kept.Drop();
		frameEnd();
		Check( filled( 1, 2.0f ) && kept.pooled == nullptr && pooledG != nullptr && !pooledG->inUse, "frame 4: dropped while held, g back in the pool after its read" );
		CheckNoLayerErrors( gpu );
	}

	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	if ( !pool.Placed() ) {
		gpu.WaitIdle();
		for ( const d3d12Descriptor_t uav : outputUavs ) {
			gpu.srvPool.Free( uav );
		}
		return;
	}
	// k 4 MB at offset 0 of a 32 MB heap, a big one beside it, two more in a second heap: 52 MB at most of 64
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	constexpr d3d12PoolDesc_t K = { .format = FLOAT4, .width = 512, .height = 512, .unorderedAccess = true };
	constexpr d3d12PoolDesc_t BIG = { .format = FLOAT4, .width = 1024, .height = 1024, .unorderedAccess = true };
	d3d12KeptResource_t kept;
	const auto big = [&]() {
		std::vector<d3d12GraphUse_t> uses = { { graph.Import( "test out", { outputs[1].Get(), &outputStates[1], {}, outputUavs[1], {}, 16, 16 } ), access::UAV } };
		for ( int i = 0; i < 3; i++ ) {
			uses.push_back( { graph.Create( "test big", BIG ), access::UAV, 0 } );
		}
		graph.AddPass( "big", pass::COMPUTE, uses, []( idD3D12GraphContext & ) {} );
	};
	graph.BeginFrame( {} );
	fixture.Bind();
	const d3d12GraphResource_t k = graph.Create( "test k", K );
	graph.AddPass( "fill k", pass::COMPUTE, { { k, access::UAV } }, dispatch( fill, k, std::nullopt, nullptr ) );
	graph.Keep( k, kept );
	big();
	graph.Execute();
	graph.EndFrame();
	pool.EndFrame();
	const ID3D12Heap * retired = ( kept.pooled != nullptr ) ? kept.pooled->heap : nullptr;
	Check( pool.Consolidations() == 1 && pool.Heaps() == 1 && retired != nullptr && kept.pooled->inUse,
		va( "heaps: given up for one, k's retires (%d consolidations, %d heaps)", pool.Consolidations(), pool.Heaps() ) );

	graph.BeginFrame( {} );
	fixture.Bind();
	const d3d12GraphResource_t before = graph.Adopt( "test k before", kept );
	const d3d12GraphResource_t kOut = graph.Import( "test out", { outputs[0].Get(), &outputStates[0], {}, outputUavs[0], {}, 16, 16 } );
	graph.AddPass( "k out", pass::COMPUTE, { { before, access::SRV }, { kOut, access::UAV } }, dispatch( add, kOut, before, nullptr ) );
	big();
	graph.Execute();
	graph.EndFrame();
	const int heapsBefore = pool.Heaps();
	pool.EndFrame();
	Check( filled( 0, 1.0f ), "heaps: k read from the retired heap as frame 1 filled it" );
	Check( heapsBefore == 2 && pool.Heaps() == 1 && pool.HeapBytes() == ( 52ull << 20 ) && kept.pooled == nullptr,
		va( "heaps: the big ones in a new one of 52 MB, the retired one gone after k (%d heaps, then %d of %.0f MB)", heapsBefore, pool.Heaps(),
			pool.HeapBytes() / 1048576.0 ) );
	CheckNoLayerErrors( gpu );
	gpu.WaitIdle();
	for ( const d3d12Descriptor_t uav : outputUavs ) {
		gpu.srvPool.Free( uav );
	}
}

/*
	RG7: a run of parallel passes recorded by three threads into three lists gives the bytes of one list:
	  fill    t0 = ( x, y, 1.5, 1 ), twice, a UAV barrier between
	  chain   t1 = t0 + 1 ... t11 = t10 + 1        t(i + 2) may take t(i)'s resource or memory
	  clear   r = ( 2, 3, 4, 5 ), its declared target's clear, no draw
	  out     out0 = t11 + 1, out1 = r + 1
	Passes added outside an idD3D12ParallelPasses scope record as ever.
*/
void GraphRuns( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = textureDesc.Height = 16;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const std::array<idComPtr<ID3D12Resource>, 2> outputs = { GraphTarget( gpu, textureDesc ), GraphTarget( gpu, textureDesc ) };
	if ( !Check( computeRoot.Get() && fill && add && outputs[0] && outputs[1], "the pipelines and the outputs" ) ) {
		return;
	}
	std::array<d3d12ResourceState_t, 2> outputStates;
	std::array<d3d12Descriptor_t, 2> outputUavs;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = FLOAT4;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	for ( int i = 0; i < 2; i++ ) {
		outputUavs[i] = gpu.srvPool.Allocate();
		gpu.srvPool.CreateUav( outputUavs[i], *outputs[i].Get(), uavDesc );
	}
	gpu.opened = [&fixture, &gpu]( ID3D12GraphicsCommandList4 & list ) {
		ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
		list.SetDescriptorHeaps( 2, heaps );
		list.SetGraphicsRootSignature( fixture.root.Get() );
	};
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	graph.SetJobs( []( std::span<const d3d12Job_t> jobs ) {
		std::vector<std::thread> threads;
		for ( size_t i = 1; i < jobs.size(); i++ ) {
			threads.emplace_back( jobs[i].run, jobs[i].data );
		}
		jobs[0].run( jobs[0].data );
		for ( std::thread & thread : threads ) {
			thread.join();
		}
	} );
	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;
	constexpr int CHAIN = 12;
	constexpr int PASSES = CHAIN + 3;
	const auto dispatch = [&]( const d3d12ComputePipeline_t & pipeline, d3d12GraphResource_t target, std::optional<d3d12GraphResource_t> source ) {
		return [&pipeline, target, source]( idD3D12GraphContext & context ) {
			const std::array<uint32, 4> parms = { context.Uav( target ), source ? context.Srv( *source ) : 0, 16, 16 };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, 16, 16 );
		};
	};
	const auto frame = [&]( int lists, bool scoped ) {
		graph.BeginFrame( { .passLists = lists } );
		fixture.Bind();
		std::optional<idD3D12ParallelPasses> parallel;
		if ( scoped ) {
			parallel.emplace( graph );
		}
		constexpr d3d12PoolDesc_t T = { .format = FLOAT4, .width = 16, .height = 16, .unorderedAccess = true };
		std::array<d3d12GraphResource_t, CHAIN> chain;
		chain[0] = graph.Create( "test t0", T );
		graph.AddPass( "fill twice", pass::COMPUTE, { { chain[0], access::UAV } }, [t0 = chain[0], once = dispatch( fill, chain[0], std::nullopt )]( idD3D12GraphContext & context ) {
			once( context );
			context.UavBarrier( t0 );
			once( context );
		} );
		for ( int i = 1; i < CHAIN; i++ ) {
			chain[i] = graph.Create( "test t", T );
			graph.AddPass( "chain", pass::COMPUTE, { { chain[i - 1], access::SRV }, { chain[i], access::UAV } }, dispatch( add, chain[i], chain[i - 1] ) );
		}
		const d3d12GraphResource_t r = graph.Create( "test r", { .format = FLOAT4, .width = 16, .height = 16, .renderTarget = true } );
		d3d12GraphTargets_t cleared;
		cleared.color[0] = { r, 0, false, d3d12GraphLoad_t::CLEAR, { 2.0f, 3.0f, 4.0f, 5.0f } };
		cleared.numColor = 1;
		graph.AddPass( "clear r", cleared, std::span<const d3d12GraphUse_t>(), []( idD3D12GraphContext & ) {} );
		std::array<d3d12GraphResource_t, 2> out;
		for ( int i = 0; i < 2; i++ ) {
			out[i] = graph.Import( "test out", { outputs[i].Get(), &outputStates[i], {}, outputUavs[i], {}, 16, 16 } );
		}
		graph.AddPass( "out0", pass::COMPUTE, { { chain[CHAIN - 1], access::SRV }, { out[0], access::UAV } }, dispatch( add, out[0], chain[CHAIN - 1] ) );
		graph.AddPass( "out1", pass::COMPUTE, { { r, access::SRV }, { out[1], access::UAV } }, dispatch( add, out[1], r ) );
		parallel.reset();
		graph.Execute();
		const idD3D12RenderGraph::stats_t stats = graph.LastStats();
		graph.EndFrame();
		pool.EndFrame();
		const bool run = scoped && lists > 1;
		Check( stats.passes == PASSES && stats.runs == ( run ? 1 : 0 ) && stats.runPasses == ( run ? PASSES : 0 ) && stats.clears == 1,
			va( "%d lists%s: %d passes, %d in %d runs, %d clears", lists, scoped ? "" : ", no scope", stats.passes, stats.runPasses, stats.runs, stats.clears ) );
		return std::make_pair( ReadTexels<idVec4>( gpu, *outputs[0].Get(), outputStates[0] ), ReadTexels<idVec4>( gpu, *outputs[1].Get(), outputStates[1] ) );
	};
	const auto one = frame( 1, true );
	const auto three = frame( 3, true );
	const auto unscoped = frame( 3, false );
	int wrong = ( one.first.size() == 256 && one.second.size() == 256 ) ? 0 : 1;
	for ( int y = 0; y < 16 && wrong == 0; y++ ) {
		for ( int x = 0; x < 16; x++ ) {
			wrong += ( one.first[y * 16 + x] != idVec4( x + CHAIN, y + CHAIN, 1.5f + CHAIN, 1.0f + CHAIN ) ) ? 1 : 0;
			wrong += ( one.second[y * 16 + x] != idVec4( 3.0f, 4.0f, 5.0f, 6.0f ) ) ? 1 : 0;
		}
	}
	Check( wrong == 0, va( "one list: the chain and the clear, %d texels wrong", wrong ) );
	Check( three == one && unscoped == one, "three lists at once, and the passes outside a scope, give the bytes of one" );
	gpu.opened = nullptr;
	CheckNoLayerErrors( gpu );
	gpu.WaitIdle();
	for ( const d3d12Descriptor_t uav : outputUavs ) {
		gpu.srvPool.Free( uav );
	}
}

/*
	Split transitions (RG4): one begun after a pass ends at the next Transition of the resource, or when its list is
	submitted; a decaying resource the list has not used, one already in the state and one with a transition queued
	get none. One begun and ended in the same batch is a plain transition.
*/
void BarrierSplits( idTestGpu & gpu ) {
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = desc.Height = 16;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	idComPtr<ID3D12Resource> texture;
	const idComPtr<ID3D12Resource> buffer = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COMMON, L"test split buffer" );
	d3d12ResourceState_t state;
	state.current = D3D12_CreatedTextureState( gpu.device, D3D12_RESOURCE_STATE_RENDER_TARGET );
	if ( !Check( SUCCEEDED( gpu.device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, state.current, nullptr, IID_PPV_ARGS( &texture ) ) )
				 && buffer,
			 "the texture and the buffer" ) ) {
		return;
	}
	using states = D3D12_RESOURCE_STATES;
	constexpr states SRV = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	constexpr states COPY = D3D12_RESOURCE_STATE_COPY_SOURCE;
	constexpr states TARGET = D3D12_RESOURCE_STATE_RENDER_TARGET;
	idD3D12Barriers & barriers = gpu.barriers;
	d3d12ResourceState_t decaying;
	decaying.decays = true;

	Check( barriers.BeginSplit( *texture.Get(), state, SRV ) && barriers.OpenSplits() == 1 && state.current == SRV, "begun" );
	Check( !barriers.BeginSplit( *texture.Get(), state, COPY ), "one open split per resource" );
	barriers.Flush();
	barriers.Transition( *texture.Get(), state, SRV );
	Check( barriers.OpenSplits() == 0 && state.split < 0 && state.pending < 0, "the next transition ends it and adds none" );
	barriers.Transition( *texture.Get(), state, COPY );
	barriers.Flush();
	Check( !barriers.BeginSplit( *texture.Get(), state, COPY ), "none to the state it is in" );
	barriers.Transition( *texture.Get(), state, SRV );
	Check( !barriers.BeginSplit( *texture.Get(), state, COPY ), "none over a queued transition" );
	barriers.Flush();
	Check( barriers.BeginSplit( *texture.Get(), state, COPY ), "begun in a batch" );
	barriers.Transition( *texture.Get(), state, TARGET );
	Check( barriers.OpenSplits() == 0 && state.split < 0 && state.pending >= 0 && state.current == TARGET,
		"ended in the same batch: one plain transition, the next one folded in" );
	barriers.Flush();
	Check( !barriers.BeginSplit( *buffer.Get(), decaying, D3D12_RESOURCE_STATE_COPY_SOURCE ), "none for a decaying resource not used yet" );
	Check( barriers.BeginSplit( *texture.Get(), state, SRV ), "begun again" );
	barriers.Flush();
	gpu.SubmitChunk();
	Check( barriers.OpenSplits() == 0 && state.split < 0 && state.current == SRV, "the submit ends it" );
	barriers.Transition( *texture.Get(), state, TARGET );
	barriers.Transition( *buffer.Get(), decaying, D3D12_RESOURCE_STATE_COPY_SOURCE );
	barriers.Flush();
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// RG0: transitions are counted by the source of the scope that asked for them; one that cancels or merges adds none.
void BarrierSources( idTestGpu & gpu ) {
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = desc.Height = 16;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	const D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
	idComPtr<ID3D12Resource> texture;
	d3d12ResourceState_t state;
	state.current = D3D12_CreatedTextureState( gpu.device, D3D12_RESOURCE_STATE_RENDER_TARGET );
	if ( !Check( SUCCEEDED( gpu.device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, state.current, nullptr, IID_PPV_ARGS( &texture ) ) ),
			 "the texture" ) ) {
		return;
	}
	constexpr D3D12_RESOURCE_STATES SRV = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	constexpr D3D12_RESOURCE_STATES COPY = D3D12_RESOURCE_STATE_COPY_SOURCE;
	constexpr D3D12_RESOURCE_STATES TARGET = D3D12_RESOURCE_STATE_RENDER_TARGET;
	idD3D12Barriers & barriers = gpu.barriers;
	const auto queued = [&barriers]( d3d12BarrierSource_t source ) { return barriers.QueuedThisFrame()[static_cast<size_t>( source )]; };
	barriers.Transition( *texture.Get(), state, TARGET ); // enhanced: a texture may be created in COMMON
	barriers.Flush();
	barriers.ResetFrameCounters();

	barriers.Transition( *texture.Get(), state, SRV );
	barriers.Transition( *texture.Get(), state, TARGET );
	Check( queued( d3d12BarrierSource_t::CONTEXT ) == 1 && state.pending < 0, "a pair that cancels out counts once, for the context" );
	barriers.Transition( *texture.Get(), state, SRV );
	barriers.Flush();
	{
		const idD3D12BarrierSource graph( barriers, d3d12BarrierSource_t::GRAPH );
		barriers.Transition( *texture.Get(), state, COPY );
		barriers.Transition( *texture.Get(), state, TARGET );
		{
			const idD3D12BarrierSource recorder( barriers, d3d12BarrierSource_t::RECORDER );
			barriers.Flush();
			barriers.Transition( *texture.Get(), state, SRV );
		}
		Check( barriers.Source() == d3d12BarrierSource_t::GRAPH, "the inner scope gives the outer one back" );
		barriers.Flush();
		Check( barriers.BeginSplit( *texture.Get(), state, COPY ), "a split begun" );
		barriers.Flush();
	}
	Check( barriers.Source() == d3d12BarrierSource_t::CONTEXT, "the context again after the scopes" );
	{
		const idD3D12BarrierSource copies( barriers, d3d12BarrierSource_t::COPIES );
		barriers.Transition( *texture.Get(), state, TARGET ); // ends the split, then a new one
	}
	barriers.Flush();
	Check( queued( d3d12BarrierSource_t::CONTEXT ) == 2 && queued( d3d12BarrierSource_t::GRAPH ) == 2 && queued( d3d12BarrierSource_t::RECORDER ) == 1
			&& queued( d3d12BarrierSource_t::COPIES ) == 1,
		"context 2, graph 2 (one merged, one split), recorder 1, copies 1" );
	barriers.ResetFrameCounters();
	Check( queued( d3d12BarrierSource_t::CONTEXT ) == 0 && queued( d3d12BarrierSource_t::GRAPH ) == 0, "zero for the next frame" );
	gpu.SubmitChunk();
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	RG6: async passes on the compute queue beside the direct one, against the same graph on the direct queue alone:

	  fill a     a = fill                  direct, before the fork
	  early d    d = fill (imported)       concurrent: no async pass needs it, though it comes before them
	  async b    b = a + 1                 the first async pass; a goes to a state the compute queue reads
	  copy c     c = a + 1 (imported)      concurrent: reads a with the async pass, which neither changes
	  fill e     e = fill                  hoisted before the fork: async g reads it
	  async f    f = b + 1
	  async g    g = e + 1
	  join       out = f + 1 (imported)    reads what an async pass wrote: after the join, on the direct queue
	  after      out2 = g + 1 (imported)   after the join too
	  late k     k = e + 1 (imported)      concurrent: depends on nothing after the join, though it comes after it
*/
void RenderGraphAsync( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	// the direct lists after the fork are new ones, bound as the context binds every list
	const auto bind = [&gpu]( ID3D12GraphicsCommandList4 & list ) {
		ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
		list.SetDescriptorHeaps( 2, heaps );
	};
	gpu.opened = bind;
	gpu.computeQueue.Barriers().SetEnhanced( gpu.barriers.Enhanced() );
	gpu.computeQueue.SetBindings( bind );
	graph.SetComputeQueue( &gpu.computeQueue );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	constexpr uint32 SIZE = 16;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = textureDesc.Height = SIZE;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	struct output_t {
		idComPtr<ID3D12Resource> resource;
		d3d12ResourceState_t state;
		d3d12Descriptor_t uav;
	};
	std::array<output_t, 5> outputs; // c, out, out2, d, k
	for ( output_t & output : outputs ) {
		output.resource = GraphTarget( gpu, textureDesc );
		if ( !output.resource ) {
			break;
		}
		output.uav = gpu.srvPool.Allocate();
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = FLOAT4;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		gpu.srvPool.CreateUav( output.uav, *output.resource.Get(), uavDesc );
	}
	if ( !Check( computeRoot.Get() && fill && add && outputs.back().resource, "the pipelines and the outputs" ) ) {
		gpu.opened = nullptr;
		return;
	}
	constexpr d3d12PoolDesc_t PLAIN = { .format = FLOAT4, .width = SIZE, .height = SIZE, .unorderedAccess = true };
	const auto dispatch = [&]( const d3d12ComputePipeline_t & pipeline, d3d12GraphResource_t target, std::optional<d3d12GraphResource_t> source ) {
		return [&pipeline, target, source]( idD3D12GraphContext & context ) {
			const std::array<uint32, 4> parms = { context.Uav( target ), source ? context.Srv( *source ) : 0, SIZE, SIZE };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, SIZE, SIZE );
		};
	};
	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;
	// where the last frame's dump says the pass ran
	const auto placed = [&graph]( const char * name, const char * where ) {
		const idStr & dump = graph.FrameDump();
		const int at = dump.Find( va( "\"name\": \"%s\"", name ) );
		return at >= 0 && idStr( dump.c_str() + at ).Find( va( "\"placed\": \"%s\"", where ) ) == idStr( dump.c_str() + at ).Find( "\"placed\"" );
	};

	std::array<std::array<std::vector<idVec4>, 5>, 2> read;
	for ( const bool async : { false, true } ) {
		const char * mode = async ? "async" : "direct";
		graph.BeginFrame( { false, async, nullptr, false, false, async } );
		gpu.computeQueue.ResetFrameCounters();
		fixture.Bind();
		std::array<d3d12GraphResource_t, 5> imported;
		for ( size_t i = 0; i < outputs.size(); i++ ) {
			imported[i] = graph.Import( "test output", { outputs[i].resource.Get(), &outputs[i].state, {}, outputs[i].uav, {}, SIZE, SIZE } );
		}
		const d3d12GraphResource_t a = graph.Create( "test a", PLAIN );
		const d3d12GraphResource_t b = graph.Create( "test b", PLAIN );
		const d3d12GraphResource_t e = graph.Create( "test e", PLAIN );
		const d3d12GraphResource_t f = graph.Create( "test f", PLAIN );
		const d3d12GraphResource_t g = graph.Create( "test g", PLAIN );
		graph.AddPass( "fill a", pass::COMPUTE, { { a, access::UAV } }, dispatch( fill, a, std::nullopt ) );
		graph.AddPass( "early d", pass::COMPUTE, { { imported[3], access::UAV } }, dispatch( fill, imported[3], std::nullopt ) );
		graph.AddPass( "async b", pass::ASYNC_COMPUTE, { { a, access::SRV }, { b, access::UAV } }, dispatch( add, b, a ) );
		graph.AddPass( "copy c", pass::COMPUTE, { { a, access::SRV }, { imported[0], access::UAV } }, dispatch( add, imported[0], a ) );
		graph.AddPass( "fill e", pass::COMPUTE, { { e, access::UAV } }, dispatch( fill, e, std::nullopt ) );
		graph.AddPass( "async f", pass::ASYNC_COMPUTE, { { b, access::SRV }, { f, access::UAV } }, dispatch( add, f, b ) );
		graph.AddPass( "async g", pass::ASYNC_COMPUTE, { { e, access::SRV }, { g, access::UAV } }, dispatch( add, g, e ) );
		graph.AddPass( "join", pass::COMPUTE, { { f, access::SRV }, { imported[1], access::UAV } }, dispatch( add, imported[1], f ) );
		graph.AddPass( "after", pass::COMPUTE, { { g, access::SRV }, { imported[2], access::UAV } }, dispatch( add, imported[2], g ) );
		graph.AddPass( "late k", pass::COMPUTE, { { e, access::SRV }, { imported[4], access::UAV } }, dispatch( add, imported[4], e ) );
		graph.Execute();
		const idD3D12RenderGraph::stats_t stats = graph.LastStats();
		Check( stats.passes == 10 && stats.forks == ( async ? 1 : 0 ) && stats.asyncPasses == ( async ? 3 : 0 ) && stats.concurrent == ( async ? 3 : 0 )
				&& gpu.computeQueue.ListsThisFrame() == ( async ? 1 : 0 ),
			va( "%s: %d passes, %d forks, %d async, %d concurrent, %d compute lists", mode, stats.passes, stats.forks, stats.asyncPasses, stats.concurrent,
				gpu.computeQueue.ListsThisFrame() ) );
		graph.EndFrame();
		if ( async ) {
			Check( placed( "fill a", "before" ) && placed( "early d", "concurrent" ) && placed( "async b", "async" ) && placed( "copy c", "concurrent" )
					&& placed( "fill e", "hoisted" ) && placed( "join", "after" ) && placed( "after", "after" ) && placed( "late k", "concurrent" ),
				"the dump says where each pass ran" );
		}
		pool.EndFrame();
		for ( size_t i = 0; i < outputs.size(); i++ ) {
			read[async ? 1 : 0][i] = ReadTexels<idVec4>( gpu, *outputs[i].resource.Get(), outputs[i].state );
		}
	}
	constexpr float ADDED[] = { 1.0f, 3.0f, 2.0f, 0.0f, 1.0f }; // c, out, out2, d, k over the fill
	int wrong = 0;
	for ( size_t i = 0; i < outputs.size(); i++ ) {
		for ( uint32 y = 0; y < SIZE; y++ ) {
			for ( uint32 x = 0; x < SIZE; x++ ) {
				const idVec4 expected( x + ADDED[i], y + ADDED[i], 1.5f + ADDED[i], 1.0f + ADDED[i] );
				wrong += ( read[0][i].size() != SIZE * SIZE || read[0][i][y * SIZE + x] != expected ) ? 1 : 0;
			}
		}
	}
	Check( wrong == 0 && read[0] == read[1], va( "%d of 1280 texels wrong; the compute queue gives the same bytes: %s", wrong, ( read[0] == read[1] ) ? "yes" : "no" ) );

	// A fence: d is a texture passes sample unnamed (the texture store's), and a pass writes it. Before the first async
	// pass it holds what was added before it ahead of the fork; after it, it and what follows wait for the join.
	outputs[3].state.sampledUnnamed = true;
	for ( const bool early : { true, false } ) {
		graph.BeginFrame( { false, true, nullptr, false, false, true } );
		fixture.Bind();
		std::array<d3d12GraphResource_t, 5> imported;
		for ( size_t i = 0; i < outputs.size(); i++ ) {
			imported[i] = graph.Import( "test output", { outputs[i].resource.Get(), &outputs[i].state, {}, outputs[i].uav, {}, SIZE, SIZE } );
		}
		const d3d12GraphResource_t a = graph.Create( "test a", PLAIN );
		const d3d12GraphResource_t b = graph.Create( "test b", PLAIN );
		const auto fence = [&] { graph.AddPass( "fence d", pass::COMPUTE, { { imported[3], access::UAV } }, dispatch( fill, imported[3], std::nullopt ) ); };
		graph.AddPass( "fill a", pass::COMPUTE, { { a, access::UAV } }, dispatch( fill, a, std::nullopt ) );
		graph.AddPass( "free c", pass::COMPUTE, { { imported[0], access::UAV } }, dispatch( fill, imported[0], std::nullopt ) );
		if ( early ) {
			fence();
		}
		graph.AddPass( "async b", pass::ASYNC_COMPUTE, { { a, access::SRV }, { b, access::UAV } }, dispatch( add, b, a ) );
		if ( !early ) {
			fence();
		}
		graph.AddPass( "late k", pass::COMPUTE, { { a, access::SRV }, { imported[4], access::UAV } }, dispatch( add, imported[4], a ) );
		graph.AddPass( "join", pass::COMPUTE, { { b, access::SRV }, { imported[1], access::UAV } }, dispatch( add, imported[1], b ) );
		graph.Execute();
		const int forks = graph.LastStats().forks;
		graph.EndFrame();
		pool.EndFrame();
		Check( forks == 1 && placed( "fill a", "before" ) && placed( "async b", "async" ) && placed( "join", "after" )
				&& placed( "free c", early ? "before" : "concurrent" ) && placed( "fence d", early ? "before" : "after" )
				&& placed( "late k", early ? "concurrent" : "after" ),
			va( "a fence %s the first async pass keeps its place (%d forks)", early ? "before" : "after", forks ) );
	}
	outputs[3].state.sampledUnnamed = false;
	gpu.WaitIdle();
	gpu.opened = nullptr;
	CheckNoLayerErrors( gpu );
}

/*
	The frame's graph across its Executes, in both modes:

	  batch 1   held = fill                       held: its writer stays, it outlives the Execute
	  batch 2   output = held + 1                 its last use: back to the pool, the handle gone
	  batch 3   other = fill, output = other + 1  other takes held's pooled resource
	  unused    a transient nobody reads          culled, but recorded in immediate mode

	Then the imports: one node per resource while the views agree, and the dump of a frame.
*/
void RenderGraphFrame( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	const d3d12ComputePipeline_t fill = GraphCompute( fixture, computeRoot, "FILL" );
	const d3d12ComputePipeline_t add = GraphCompute( fixture, computeRoot, "ADD" );
	constexpr DXGI_FORMAT FLOAT4 = DXGI_FORMAT_R32G32B32A32_FLOAT;
	constexpr uint32 SIZE = 16;
	D3D12_RESOURCE_DESC textureDesc = {};
	textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	textureDesc.Width = textureDesc.Height = SIZE;
	textureDesc.DepthOrArraySize = 1;
	textureDesc.MipLevels = 1;
	textureDesc.Format = FLOAT4;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const idComPtr<ID3D12Resource> output = GraphTarget( gpu, textureDesc );
	if ( !Check( computeRoot.Get() && fill && add && output, "the pipelines and the output" ) ) {
		return;
	}
	d3d12ResourceState_t outputState;
	const d3d12Descriptor_t outputUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = FLOAT4;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	gpu.srvPool.CreateUav( outputUav, *output.Get(), uavDesc );

	constexpr d3d12PoolDesc_t PLAIN = { .format = FLOAT4, .width = SIZE, .height = SIZE, .unorderedAccess = true };
	const auto dispatch = [&]( const d3d12ComputePipeline_t & pipeline, d3d12GraphResource_t target, std::optional<d3d12GraphResource_t> source ) {
		return [&pipeline, target, source]( idD3D12GraphContext & context ) {
			const std::array<uint32, 4> parms = { context.Uav( target ), source ? context.Srv( *source ) : 0, SIZE, SIZE };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, SIZE, SIZE );
		};
	};
	using access = d3d12GraphAccess_t;
	using pass = d3d12GraphPass_t;

	std::array<std::vector<idVec4>, 2> outputs;
	for ( const bool immediate : { false, true } ) {
		const char * mode = immediate ? "immediate" : "deferred";
		bool unusedRecorded = false;
		graph.BeginFrame( { immediate, false, nullptr } );
		const uint64 generation = graph.Generation();
		fixture.Bind();
		// a batch before the frame's end keeps its transients, and their writers: a later batch may read them
		const d3d12GraphResource_t held = graph.Create( "test held", PLAIN );
		graph.AddPass( "fill held", pass::COMPUTE, { { held, access::UAV } }, dispatch( fill, held, std::nullopt ) );
		graph.Execute( nullptr, true );
		Check( graph.LastStats().passes == 1 && graph.LastStats().culled == 0,
			va( "%s, batch 1: %d passes, %d culled", mode, graph.LastStats().passes, graph.LastStats().culled ) );

		const d3d12GraphResource_t outputs1 = graph.Import( "test output", { output.Get(), &outputState, {}, outputUav, {}, SIZE, SIZE } );
		graph.AddPass( "add", pass::COMPUTE, { { held, access::SRV }, { outputs1, access::UAV } }, dispatch( add, outputs1, held ) );
		graph.Execute( nullptr, true );
		Check( graph.LastStats().passes == 1 && graph.Generation() == generation,
			va( "%s, batch 2: the kept one read, %d passes, the same frame", mode, graph.LastStats().passes ) );
		outputs[immediate ? 1 : 0] = ReadTexels<idVec4>( gpu, *output.Get(), outputState );

		// the frame's last batch culls what nothing reads
		fixture.Bind();
		const d3d12GraphResource_t other = graph.Create( "test other", PLAIN );
		const d3d12GraphResource_t unused = graph.Create( "test unused", PLAIN );
		const d3d12GraphResource_t outputs3 = graph.Import( "test output", { output.Get(), &outputState, {}, outputUav, {}, SIZE, SIZE } );
		graph.AddPass( "fill other", pass::COMPUTE, { { other, access::UAV } }, dispatch( fill, other, std::nullopt ) );
		graph.AddPass( "add other", pass::COMPUTE, { { other, access::SRV }, { outputs3, access::UAV } }, dispatch( add, outputs3, other ) );
		graph.AddPass( "unused", pass::COMPUTE, { { unused, access::UAV } }, [&unusedRecorded]( idD3D12GraphContext & ) {
			unusedRecorded = true;
		} );
		graph.Execute();
		Check( outputs3 == outputs1, va( "%s: an import of the frame's resource gives its node", mode ) );
		Check( graph.LastStats().culled == ( immediate ? 0 : 1 ) && unusedRecorded == immediate,
			va( "%s, the last batch: %d culled; the unread pass %s", mode, graph.LastStats().culled, unusedRecorded ? "recorded" : "not recorded" ) );
		// the kept one is still taken; immediate: the unread pass ran, and its transient took a resource of its own
		Check( pool.Num() == ( immediate ? 3 : 2 ), va( "%s: %d pooled resources", mode, pool.Num() ) );
		graph.EndFrame();
		Check( graph.Generation() == generation + 1, va( "%s: EndFrame ends the generation", mode ) );
		pool.EndFrame();
	}
	int wrong = 0;
	for ( uint32 y = 0; y < SIZE; y++ ) {
		for ( uint32 x = 0; x < SIZE; x++ ) {
			const idVec4 expected( x + 1.0f, y + 1.0f, 2.5f, 2.0f );
			wrong += ( outputs[0].size() != SIZE * SIZE || outputs[0][y * SIZE + x] != expected ) ? 1 : 0;
		}
	}
	Check( wrong == 0 && outputs[0] == outputs[1], va( "%d of 256 texels of batch 2 wrong; immediate gives the same bytes: %s", wrong, ( outputs[0] == outputs[1] ) ? "yes" : "no" ) );

	// a batch without a later one frees a transient at its last use, so the next batch's takes it
	for ( const bool last : { false, true } ) {
		const d3d12PoolDesc_t taller = { .format = FLOAT4, .width = SIZE, .height = SIZE + ( last ? 2u : 1u ), .unorderedAccess = true };
		graph.BeginFrame( { false, false, nullptr } );
		fixture.Bind();
		const int before = pool.Num();
		const d3d12GraphResource_t first = graph.Create( "test first", taller );
		const d3d12GraphResource_t sum = graph.Import( "test output", { output.Get(), &outputState, {}, outputUav, {}, SIZE, SIZE } );
		graph.AddPass( "fill first", pass::COMPUTE, { { first, access::UAV } }, dispatch( fill, first, std::nullopt ) );
		graph.AddPass( "add first", pass::COMPUTE, { { first, access::SRV }, { sum, access::UAV } }, dispatch( add, sum, first ) );
		graph.Execute( nullptr, !last );
		fixture.Bind();
		const d3d12GraphResource_t second = graph.Create( "test second", taller );
		graph.AddPass( "fill second", pass::COMPUTE, { { second, access::UAV } }, dispatch( fill, second, std::nullopt ) );
		graph.AddPass( "add second", pass::COMPUTE, { { second, access::SRV }, { sum, access::UAV } }, dispatch( add, sum, second ) );
		graph.Execute();
		Check( pool.Num() - before == ( last ? 1 : 2 ), va( "%s: %d resources for two batches", last ? "freed" : "kept", pool.Num() - before ) );
		graph.EndFrame();
		pool.EndFrame();
	}

	// one node per resource while the views agree: a missing view is taken, another state or view makes a new one
	d3d12ResourceState_t otherState;
	const D3D12_CPU_DESCRIPTOR_HANDLE someRtv = { 0x1000 }; // never bound
	graph.BeginFrame( { false, true, nullptr } );
	const d3d12GraphResource_t first = graph.Import( "test first", { output.Get(), &outputState, {}, outputUav, {}, SIZE, SIZE } );
	const d3d12GraphResource_t withSrv = graph.Import( "test with srv", { output.Get(), &outputState, d3d12Descriptor_t{ 7 }, {}, {}, SIZE, SIZE } );
	const d3d12GraphResource_t withRtv = graph.Import( "test with rtv", { output.Get(), &outputState, {}, outputUav, someRtv, SIZE, SIZE } );
	const d3d12GraphResource_t otherSrv = graph.Import( "test other srv", { output.Get(), &outputState, d3d12Descriptor_t{ 8 }, {}, {}, SIZE, SIZE } );
	const d3d12GraphResource_t moved = graph.Import( "test moved", { output.Get(), &otherState, {}, outputUav, {}, SIZE, SIZE } );
	const d3d12GraphResource_t latest = graph.Import( "test latest", { output.Get(), &otherState, {}, {}, {}, SIZE, SIZE } );
	Check( withSrv == first && withRtv == first, "a view the node lacks joins it" );
	Check( otherSrv != first && moved != otherSrv && latest == moved, "another view or state makes a node, the latest one is matched" );
	fixture.Bind();
	const d3d12GraphResource_t dumped = graph.Create( "test dumped", PLAIN );
	graph.AddPass( "dump fill", pass::COMPUTE, { { dumped, access::UAV } }, dispatch( fill, dumped, std::nullopt ) );
	graph.AddPass( "dump add", pass::COMPUTE, { { dumped, access::SRV }, { first, access::UAV } }, dispatch( add, first, dumped ) );
	graph.Execute();
	graph.EndFrame();
	const idStr & dump = graph.FrameDump();
	Check( dump.Find( "\"name\": \"dump fill\"" ) >= 0 && dump.Find( "\"name\": \"test dumped\"" ) >= 0 && dump.Find( "\"DEPTH" ) < 0
			&& dump.Find( "\"batch\": 0" ) >= 0 && dump[0] == '{' && dump[dump.Length() - 2] == '}',
		va( "the dump of the frame, %d bytes", dump.Length() ) );

	for ( uint64 frame = 0; frame <= idD3D12ResourcePool::UNUSED_FRAMES; frame++ ) {
		pool.EndFrame();
	}
	gpu.WaitIdle();
	gpu.srvPool.Free( outputUav );
	CheckNoLayerErrors( gpu );
}

/*
	The same clears and draws by the recorder alone and as passes of a frame graph, deferred, deferred to a sync point
	(RG3) and immediate, in a scene pass (R29) whose name both of the graph's passes take; from FRAME buffers read in
	place, then from STAGED ones, which the graph's passes read as their uses. Each also with a list submitted before
	every draw but the first: by the recorder itself, else in the middle of the graph's pass:

	  clear white, depth 1         a full clear: the first command of the first pass
	  red quad on the left         new parms
	  the same quad, R7            the parms of the draw before
	  red and blue of the bottom   a masked clear: an internal pass, so the graph's pass ends before it
	  blue added on the right      a blend in the second pass: LOAD keeps what the first one wrote
*/
void DrawCommandsFrom( idTestGpu & gpu, d3d12BufferPlacement_t placement ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	idTestRecorder fixture( gpu, placement );
	const bool staged = ( placement == d3d12BufferPlacement_t::STAGED );
	printf( "  %s\n", D3D12_PlacementName( placement ) );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t program = fixture.Program( "color" );
	if ( !Check( fixture.shaders.FindProgram( program ) != nullptr, "color links" ) ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );

	std::array<idDrawVert, 8> verts; // the left half, then the right
	constexpr float CORNERS[4][2] = { { 0.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz.Set( CORNERS[i % 4][0] - ( ( i < 4 ) ? 1.0f : 0.0f ), CORNERS[i % 4][1], 0.0f );
	}
	constexpr std::array<triIndex_t, 12> INDEXES = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };
	fixture.NewList();
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( INDEXES ) ), INDEXES.data() );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE, "the buffers" ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f; // the identity: the positions are GL clip space
	}

	gpu.opened = [&fixture, &gpu]( ID3D12GraphicsCommandList4 & list ) {
		ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
		list.SetDescriptorHeaps( 2, heaps );
		list.SetGraphicsRootSignature( fixture.root.Get() );
		fixture.recorder.NewList();
	};
	const auto draw = [&]( idD3D12RenderGraph * frameGraph, bool immediate, bool flushPoints, int chunkDraws ) {
		if ( frameGraph != nullptr ) {
			frameGraph->BeginFrame( { immediate, true, nullptr, flushPoints } );
		}
		fixture.recorder.BeginFrame( chunkDraws );
		const int submits = gpu.submits;
		fixture.recorder.SetGraph( frameGraph, nullptr );
		fixture.recorder.BeginScenePass( "test scene pass", d3d12PassTarget_t::COLOR );
		renderLatch_t latch;
		latch.viewport = { 0, 0, SIZE, SIZE };
		latch.scissor = latch.viewport;
		latch.program = program;
		clearDesc_t clear = {};
		clear.rect = latch.viewport;
		clear.color = clear.depth = clear.stencil = true;
		clear.colorWriteMask = 0xF;
		std::fill( std::begin( clear.rgba ), std::end( clear.rgba ), 1.0f );
		fixture.recorder.Clear( latch, clear ); // stateBits 0: glClear writes depth

		latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		drawCall_t dc = {};
		dc.vertexBuffer = vertexBuffer;
		dc.indexBuffer = indexBuffer;
		dc.numIndexes = 6;
		dc.layout = LAYOUT_DRAW_VERT;
		dc.topology = primitive_t::TRIANGLES;
		dc.parms = parms.data();
		parms[RENDERPARM_COLOR].Set( 1.0f, 0.0f, 0.0f, 1.0f );
		fixture.recorder.Draw( latch, key, dc );
		dc.reuseParms = true;
		parms[RENDERPARM_COLOR].Set( 0.0f, 1.0f, 0.0f, 1.0f ); // not read: R7 keeps the red
		fixture.recorder.Draw( latch, key, dc );

		clearDesc_t masked = {};
		masked.rect = { 0, 0, SIZE, SIZE / 2 };
		masked.color = true;
		masked.colorWriteMask = 0x5; // red and blue
		fixture.recorder.Clear( latch, masked );

		latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		dc.reuseParms = false;
		dc.indexOffset = 6 * static_cast<int>( sizeof( triIndex_t ) );
		parms[RENDERPARM_COLOR].Set( 0.0f, 0.0f, 1.0f, 0.0f );
		fixture.recorder.Draw( latch, key, dc );
		fixture.recorder.EndScenePass();
		if ( frameGraph != nullptr ) {
			const char * mode = va( "%s%s", immediate ? "immediate" : ( flushPoints ? "deferred" : "to a sync point" ), chunkDraws > 0 ? ", chunks" : "" );
			if ( !flushPoints ) {
				Check( frameGraph->Pending(), "without flush points the passes wait" );
				frameGraph->Execute();
			}
			// the masked clear binds its own target: the second scene pass binds the targets again
			const idD3D12RenderGraph::stats_t frame = frameGraph->TakeFrameStats();
			Check( frame.passes == 3 && frame.executes == ( flushPoints ? 3 : 1 ) && frame.merged == 0,
				va( "%s: %d passes in %d executes, %d merged, the masked clear a pass between", mode, frame.passes, frame.executes, frame.merged ) );
			frameGraph->EndFrame();
			const idStr & dump = frameGraph->FrameDump();
			Check( dump.Find( "\"name\": \"masked clear\"" ) >= 0, "the masked clear's pass" );
			const int first = dump.Find( "\"name\": \"test scene pass\"" );
			Check( first >= 0 && dump.Find( "\"name\": \"test scene pass\"", true, first + 1 ) > first, "both passes have the scene pass's name" );
			const bool reads = dump.Find( "\"name\": \"staged vertices\"" ) >= 0 && dump.Find( "\"name\": \"staged indexes\"" ) >= 0;
			Check( reads == staged, staged ? "the passes use the staged buffers" : "buffers read in place are no uses" );
		}
		fixture.recorder.SetGraph( nullptr, nullptr );
		const d3d12DrawStats_t stats = fixture.recorder.TakeStats();
		Check( stats.draws == 3 && stats.skipped == 0, va( "three draws (%d, %d skipped)", stats.draws, stats.skipped ) );
		const int chunks = ( chunkDraws > 0 ) ? 2 : 0;
		Check( stats.chunkSubmits == chunks && gpu.submits - submits == chunks,
			va( "%d chunks, %d lists submitted, not %d", stats.chunkSubmits, gpu.submits - submits, chunks ) );
		std::vector<uint32> texels = fixture.ReadColor();
		fixture.NewList();
		return texels;
	};

	const std::vector<uint32> direct = draw( nullptr, false, true, 0 );
	const std::vector<uint32> deferred = draw( &graph, false, true, 0 );
	const std::vector<uint32> synced = draw( &graph, false, false, 0 );
	const std::vector<uint32> immediate = draw( &graph, true, true, 0 );
	const std::vector<uint32> directChunks = draw( nullptr, false, true, 1 );
	const std::vector<uint32> deferredChunks = draw( &graph, false, true, 1 );
	const std::vector<uint32> syncedChunks = draw( &graph, false, false, 1 );
	const std::vector<uint32> immediateChunks = draw( &graph, true, true, 1 );
	gpu.opened = nullptr;
	if ( Check( direct.size() == static_cast<size_t>( SIZE ) * SIZE, "the scene is read" ) ) {
		int wrong = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const bool left = column < SIZE / 2;
				const bool bottom = row < SIZE / 2; // GL rows, as the clear's rectangle
				uint32 expected = left ? 0xFF0000FFu : 0xFFFFFFFFu;
				expected &= bottom ? 0xFF00FF00u : 0xFFFFFFFFu;
				expected |= left ? 0u : 0x00FF0000u;
				const uint32 texel = direct[static_cast<size_t>( row ) * SIZE + column];
				if ( texel != expected && wrong++ == 0 ) {
					first = va( "(%d, %d) %08X, not %08X", column, row, texel, expected );
				}
			}
		}
		Check( wrong == 0, va( "without a graph: %d pixels wrong, first %s", wrong, first.c_str() ) );
	}
	Check( deferred == direct, "the graph's passes give the bytes of the recorder alone" );
	Check( synced == direct, "so do they executed at a sync point" );
	Check( directChunks == direct && deferredChunks == direct && syncedChunks == direct && immediateChunks == direct,
		"and with a list submitted before each draw, by the recorder or in the middle of a pass" );
	Check( immediate == direct, "so does the graph's immediate mode" );

	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	CheckNoLayerErrors( gpu );
}

void DrawCommands( idTestGpu & gpu ) {
	DrawCommandsFrom( gpu, d3d12BufferPlacement_t::UPLOAD );
	DrawCommandsFrom( gpu, d3d12BufferPlacement_t::STAGED );
}

/*
	RG7: a pass of 480 one-row draws, each row drawn in every chunk, and a clear near the end; recorded in three
	lists at once (two on threads of their own) it gives the bytes of one list.
*/
void DrawParallel( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int DRAWS = 480;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t program = fixture.Program( "color" );
	if ( !Check( fixture.shaders.FindProgram( program ) != nullptr, "color links" ) ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	std::array<idDrawVert, 4> verts; // the whole target
	constexpr float CORNERS[4][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz.Set( CORNERS[i][0], CORNERS[i][1], 0.0f );
	}
	constexpr std::array<triIndex_t, 6> INDEXES = { 0, 1, 2, 0, 2, 3 };
	fixture.NewList();
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( INDEXES ) ), INDEXES.data() );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE, "the buffers" ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	gpu.opened = [&fixture, &gpu]( ID3D12GraphicsCommandList4 & list ) {
		ID3D12DescriptorHeap * heaps[] = { gpu.srvPool.ShaderVisibleHeap(), gpu.samplers.Heap() };
		list.SetDescriptorHeaps( 2, heaps );
		list.SetGraphicsRootSignature( fixture.root.Get() );
	};
	fixture.recorder.SetJobs( []( std::span<const d3d12Job_t> jobs ) {
		std::vector<std::thread> threads;
		for ( size_t i = 1; i < jobs.size(); i++ ) {
			threads.emplace_back( jobs[i].run, jobs[i].data );
		}
		jobs[0].run( jobs[0].data );
		for ( std::thread & thread : threads ) {
			thread.join();
		}
	} );
	const auto draw = [&]( int lists ) {
		graph.BeginFrame( { false, false, nullptr } );
		fixture.recorder.BeginFrame( 0 );
		fixture.recorder.SetParallelLists( lists );
		fixture.recorder.SetGraph( &graph, nullptr );
		fixture.recorder.BeginScenePass( "test parallel pass", d3d12PassTarget_t::COLOR );
		renderLatch_t latch;
		latch.viewport = { 0, 0, SIZE, SIZE };
		latch.scissor = latch.viewport;
		latch.program = program;
		clearDesc_t clear = {};
		clear.rect = latch.viewport;
		clear.color = clear.depth = clear.stencil = true;
		clear.colorWriteMask = 0xF;
		std::fill( std::begin( clear.rgba ), std::end( clear.rgba ), 1.0f );
		fixture.recorder.Clear( latch, clear );
		latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		drawCall_t dc = {};
		dc.vertexBuffer = vertexBuffer;
		dc.indexBuffer = indexBuffer;
		dc.numIndexes = 6;
		dc.layout = LAYOUT_DRAW_VERT;
		dc.topology = primitive_t::TRIANGLES;
		dc.parms = parms.data();
		for ( int i = 0; i < DRAWS; i++ ) {
			if ( i == DRAWS - 20 ) {
				clearDesc_t part = {};
				part.rect = { 0, 0, SIZE / 2, SIZE };
				part.color = true;
				part.colorWriteMask = 0xF;
				part.rgba[1] = part.rgba[3] = 1.0f;
				latch.scissor = latch.viewport;
				fixture.recorder.Clear( latch, part );
			}
			latch.scissor = { 0, i % SIZE, SIZE, 1 };
			parms[RENDERPARM_COLOR].Set( static_cast<float>( i ) / DRAWS, static_cast<float>( i % 7 ) / 7.0f, 1.0f - static_cast<float>( i ) / DRAWS, 1.0f );
			fixture.recorder.Draw( latch, key, dc );
		}
		fixture.recorder.EndScenePass();
		graph.Execute();
		graph.EndFrame();
		fixture.recorder.SetGraph( nullptr, nullptr );
		const d3d12DrawStats_t stats = fixture.recorder.TakeStats();
		Check( stats.draws == DRAWS && stats.parallelLists == lists - 1, va( "%d lists: %d draws, %d lists beside", lists, stats.draws, stats.parallelLists ) );
		std::vector<uint32> texels = fixture.ReadColor();
		fixture.NewList();
		return texels;
	};
	const std::vector<uint32> one = draw( 1 );
	const std::vector<uint32> three = draw( 3 );
	gpu.opened = nullptr;
	fixture.recorder.SetJobs( nullptr );
	const std::set<uint32> colours( one.begin(), one.end() );
	Check( one.size() == static_cast<size_t>( SIZE ) * SIZE && colours.size() > SIZE, va( "the rows and the clear, %zu colours", colours.size() ) );
	Check( three == one, "three lists at once give the bytes of one" );
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	CheckNoLayerErrors( gpu );
}

/*
	Frame memory without waits:
	  pages      a full page adds one, a span bigger than a page gets one of its size; the explicit wait frees
	             them, and the empty ones go after IDLE_FRAMES frames
	  staging    in a frame, uploads past a page add one instead of waiting
	  constants  a frame's draws past the recorder's page, as graph passes: another page, no wait, the last colour
*/
void FrameMemory( idTestGpu & gpu ) {
	constexpr uint64 PAGE = 64 << 10;
	constexpr uint64 ALIGN = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	{
		idD3D12UploadPages pages( gpu.device, PAGE, L"test page" );
		const std::optional<d3d12UploadSpan_t> whole = pages.Allocate( PAGE, ALIGN );
		const std::optional<d3d12UploadSpan_t> more = pages.Allocate( ALIGN, ALIGN );
		Check( whole && more && whole->buffer != more->buffer && pages.Pages() == 2 && pages.AddedThisFrame() == 1, "a full page adds one" );
		const std::optional<d3d12UploadSpan_t> big = pages.Allocate( 3 * PAGE, ALIGN );
		Check( big && big->offset == 0 && pages.Pages() == 3 && pages.Size() == 5 * PAGE, "a span bigger than a page gets one of its size" );
		Check( pages.PeakThisFrame() == 4 * PAGE + ALIGN, va( "the peak, %llu bytes", static_cast<unsigned long long>( pages.PeakThisFrame() ) ) );
		static_cast<void>( gpu.List() );
		const uint64 fence = gpu.SubmitChunk();
		pages.CloseChunk( fence );
		gpu.FinishUnwaited();
		pages.Retire( gpu.queue.Waited() );
		Check( !pages.TryAllocate( PAGE, ALIGN ) && pages.Pages() == 3, "the GPU is done, nobody waited: every page taken" );
		gpu.WaitFor( fence );
		pages.Retire( gpu.queue.Waited() );
		Check( pages.Used() == 0, "the wait frees them" );
		for ( int frame = 0; frame < idD3D12UploadPages::IDLE_FRAMES; frame++ ) {
			pages.EndFrame();
		}
		Check( pages.Pages() == 1 && pages.Size() == PAGE && pages.PeakThisFrame() == 0, "the empty pages go, the first stays" );
	}

	constexpr int STAGED = 12 << 20; // three of them past the 16 MB page of OnWarp
	const int waits = gpu.waits;
	gpu.uploader.SetInFrame( true );
	std::array<bufferHandle_t, 3> handles;
	std::array<std::vector<byte>, 3> datas;
	for ( size_t i = 0; i < handles.size(); i++ ) {
		datas[i] = Pattern( STAGED, static_cast<int>( 20 + i ) );
		handles[i] = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, STAGED, datas[i].data() );
	}
	gpu.uploader.SetInFrame( false );
	Check( gpu.waits == waits && gpu.staging.Pages() == 3, va( "in a frame: %d waits, %d pages", gpu.waits - waits, gpu.staging.Pages() ) );
	gpu.WaitIdle();
	for ( size_t i = 0; i < handles.size(); i++ ) {
		d3d12ResourceState_t state;
		state.decays = true;
		Check( gpu.Read( *gpu.buffers.Get( handles[i] ).resource.Get(), &state, 0, STAGED ) == datas[i], va( "buffer %d reached the GPU", static_cast<int>( i ) ) );
		gpu.buffers.Destroy( handles[i] );
	}

	constexpr int SIZE = idTestRecorder::SIZE;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	const programHandle_t program = fixture.Ready() ? fixture.Program( "color" ) : programHandle_t::NONE;
	if ( !Check( fixture.shaders.FindProgram( program ) != nullptr, "color links" ) ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	std::array<idDrawVert, 4> verts;
	constexpr float CORNERS[4][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz.Set( CORNERS[i][0], CORNERS[i][1], 0.0f );
	}
	constexpr std::array<triIndex_t, 6> INDEXES = { 0, 1, 2, 0, 2, 3 };
	fixture.NewList();
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( INDEXES ) ), INDEXES.data() );
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	graph.BeginFrame( { false, false, nullptr } );
	fixture.recorder.SetGraph( &graph, nullptr );
	fixture.recorder.BeginScenePass( "test many draws", d3d12PassTarget_t::COLOR );
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	latch.program = program;
	latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK;
	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = LAYOUT_DRAW_VERT;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const int recorderWaits = gpu.waits;
	int draws = 0;
	for ( ; draws < 20000 && ( fixture.constants.Pages() == 1 || draws % 2 == 1 ); draws++ ) {
		parms[RENDERPARM_COLOR].Set( ( draws % 2 == 0 ) ? 1.0f : 0.0f, ( draws % 2 == 0 ) ? 0.0f : 1.0f, 0.0f, 1.0f ); // green last
		fixture.recorder.Draw( latch, key, dc );
	}
	fixture.recorder.EndScenePass();
	const idD3D12RenderGraph::stats_t frame = graph.TakeFrameStats();
	graph.EndFrame();
	fixture.recorder.SetGraph( nullptr, nullptr );
	Check( fixture.constants.Pages() == 2 && gpu.waits == recorderWaits && fixture.recorder.TakeStats().draws == draws,
		va( "%d draws in %d passes: %d pages, %d waits", draws, frame.passes, fixture.constants.Pages(), gpu.waits - recorderWaits ) );
	const std::vector<uint32> texels = fixture.ReadColor();
	Check( !texels.empty() && std::ranges::all_of( texels, []( uint32 texel ) { return texel == 0xFF00FF00u; } ), "the last draw's green" );
	fixture.NewList();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	for ( uint64 frames = 0; frames <= idD3D12ResourcePool::UNUSED_FRAMES; frames++ ) {
		pool.EndFrame();
	}
	CheckNoLayerErrors( gpu );
}

/*
	RG2b-1: in a frame with a graph an upload is a COPY pass, executed at once:
	  buffer   a STAGED buffer's data and an unmapped range, each one pass, left in the buffer's read state
	  texture  a level's rows, one pass; sampled after
	  record   what a pass uploads while it records goes into the list, no pass of its own
*/
void GraphUploads( idTestGpu & gpu ) {
	idTestSampler sampler( gpu );
	if ( !sampler.Ready() ) {
		return;
	}
	idD3D12UploadPages constants( gpu.device, 1 << 20, L"test constants page" );
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, constants, computeRoot );
	graph.BeginFrame( { false, false, nullptr } );
	gpu.uploader.SetInFrame( true, &graph, nullptr );

	constexpr int BYTES = 4096;
	std::vector<byte> data = Pattern( BYTES, 31 );
	const bufferHandle_t handle = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, BYTES, data.data() );
	const idD3D12RenderGraph::stats_t created = graph.TakeFrameStats();
	gpu.barriers.Flush();
	const d3d12Buffer_t & buffer = gpu.buffers.Get( handle );
	Check( created.passes == 1 && created.executes == 1 && buffer.state.current == ( D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE ),
		va( "Create: %d passes in %d executes, state %x", created.passes, created.executes, static_cast<uint32>( buffer.state.current ) ) );
	byte * mapped = static_cast<byte *>( gpu.buffers.Map( handle ) );
	for ( int i = 100; i < 300; i++ ) {
		data[i] = mapped[i] = static_cast<byte>( 255 - i );
	}
	gpu.buffers.Unmap( handle, 100, 200 );
	Check( graph.TakeFrameStats().passes == 1, "Unmap: one pass" );
	mapped[0] = data[0] = 7;
	graph.AddPass( "uploads", d3d12GraphPass_t::COPY, {}, [&gpu, handle]( idD3D12GraphContext & ) { gpu.buffers.Unmap( handle, 0, 1 ); }, true );
	graph.Execute();
	Check( graph.TakeFrameStats().passes == 1, "an upload while a pass records: no pass of its own" );

	const textureHandle_t texture = gpu.textures.Create( Opts( FMT_RGBA8, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test graph upload" );
	const std::vector<byte> texels = TexelData( FMT_RGBA8, 16, 33 );
	gpu.textures.Upload( texture, 0, 0, 4, 4, texels.data(), 0 );
	Check( graph.TakeFrameStats().passes == 1, "a texture level: one pass" );
	gpu.uploader.SetInFrame( false );
	graph.EndFrame();

	gpu.textures.MakeReadable( texture );
	const std::vector<idVec4> points = TexelCentres4x4();
	const std::vector<idVec4> sampled = sampler.Sample( gpu.textures.SampledView( texture, textureKind_t::TEX_2D ), textureKind_t::TEX_2D,
		SamplerOf( samplerFilter_t::NEAREST, samplerAddress_t::CLAMP ), points );
	int wrong = 0;
	for ( size_t i = 0; i < sampled.size(); i++ ) {
		wrong += Near( sampled[i], GlTexel( FMT_RGBA8, texels.data() + i * 4 ), 0.5f / 255.0f ) ? 0 : 1;
	}
	Check( sampled.size() == 16 && wrong == 0, va( "the texture: %d of 16 texels wrong", wrong ) );
	gpu.WaitIdle();
	d3d12ResourceState_t state;
	state.decays = true;
	Check( gpu.Read( *buffer.resource.Get(), &state, 0, BYTES ) == data, "the buffer holds the data and both updates" );
	gpu.textures.Destroy( texture );
	gpu.buffers.Destroy( handle );
	CheckNoLayerErrors( gpu );
}

/*
	RG2c: markers (debug groups, timestamps) keep their place among the passes.

	  nothing waits    a marker records at once
	  passes wait      it records at Execute after the passes added before it, a culled one too
	  immediate        at once, as the passes
	  groups           a pass inside an open group gets its own; one opened after it does not cover it
*/
void GraphMarkers( idTestGpu & gpu ) {
	idD3D12UploadPages constants( gpu.device, 1 << 20, L"test constants page" );
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, constants, computeRoot );
	idD3D12DebugGroups groups;
	idD3D12EventLog log;
	groups.SetLog( &log );
	std::vector<std::string> trace;
	const auto pass = [&graph, &trace]( const char * name, bool neverCull = true ) {
		graph.AddPass( name, d3d12GraphPass_t::COPY, {}, [&trace, name]( idD3D12GraphContext & ) { trace.emplace_back( name ); }, neverCull );
	};
	const auto marker = [&graph, &trace]( const char * name ) { graph.AddMarker( [&trace, name] { trace.emplace_back( name ); } ); };

	graph.BeginFrame( { false, false, &groups } );
	marker( "m0" );
	Check( trace == std::vector<std::string>{ "m0" }, "nothing waits: at once" );
	pass( "a" );
	marker( "m1" );
	pass( "culled", false );
	marker( "m2" );
	pass( "b" );
	marker( "m3" );
	Check( trace.size() == 1, "passes wait: so do the markers" );
	graph.Execute();
	Check( trace == std::vector<std::string>{ "m0", "a", "m1", "m2", "b", "m3" }, "in the order they were added, around a culled pass" );
	graph.EndFrame();

	trace.clear();
	graph.BeginFrame( { true, false, &groups } );
	pass( "a" );
	marker( "m" );
	Check( trace == std::vector<std::string>{ "a", "m" }, "immediate: at once" );
	graph.Execute();
	graph.EndFrame();

	trace.clear();
	log.NewList();
	graph.BeginFrame( { false, false, &groups } );
	pass( "before" );
	graph.AddMarker( [&gpu, &groups] { groups.Push( gpu.List(), "scope" ); } );
	pass( "inside" );
	graph.AddMarker( [&gpu, &groups] { groups.Pop( &gpu.List() ); } );
	pass( "after" );
	Check( groups.Depth() == 0, "the group waits with the passes" );
	graph.Execute( &groups );
	graph.EndFrame();
	const std::vector<std::string> * events = log.Find( 2 );
	Check( events != nullptr && *events == std::vector<std::string>{ "scope", "inside" } && groups.Depth() == 0,
		"one group around the pass inside it, and that pass's own" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	Where a frame's passes execute (RG3):

	  outside a frame          a flush point executes
	  a frame without them     a flush point leaves the passes waiting; the frame's end (or a sync point
	                           before it) executes them in one batch, each pass once
	  a frame with them        a flush point executes
	  after EndFrame           a flush point executes again
	  a frame abandoned        its waiting passes are dropped: a sync point records none, the next frame its own
*/
void GraphSyncPoints( idTestGpu & gpu ) {
	idD3D12UploadPages constants( gpu.device, 1 << 20, L"test constants page" );
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, constants, computeRoot );
	std::vector<std::string> trace;
	const auto pass = [&graph, &trace]( const char * name ) {
		graph.AddPass( name, d3d12GraphPass_t::COPY, {}, [&trace, name]( idD3D12GraphContext & ) { trace.emplace_back( name ); }, true );
	};

	pass( "outside" );
	graph.FlushPoint();
	Check( !graph.Pending() && trace == std::vector<std::string>{ "outside" }, "outside a frame a flush point executes" );

	graph.BeginFrame( { false, false, nullptr, false } );
	pass( "a" );
	graph.FlushPoint();
	pass( "b" );
	graph.FlushPoint();
	Check( graph.Pending() && trace.size() == 1, "a frame without flush points: the passes wait" );
	graph.Execute();
	Check( !graph.Pending() && trace == std::vector<std::string>{ "outside", "a", "b" } && graph.LastStats().passes == 2,
		"the frame's end executes them in one batch, each once" );
	graph.EndFrame();

	graph.BeginFrame( { false, false, nullptr, true } );
	pass( "c" );
	graph.FlushPoint();
	Check( !graph.Pending() && trace.back() == "c", "a frame with flush points: one executes" );
	graph.EndFrame();

	pass( "after" );
	graph.FlushPoint();
	Check( !graph.Pending() && trace.back() == "after", "after EndFrame a flush point executes again" );

	graph.BeginFrame( { false, false, nullptr, false } );
	pass( "dropped" );
	graph.FlushPoint();
	graph.Abandon();
	Check( !graph.Pending(), "abandoned: nothing waits" );
	graph.Execute(); // as the shutdown's wait would
	Check( trace.back() == "after", "and a sync point records none of the dropped passes" );
	graph.BeginFrame( { false, false, nullptr, false } );
	pass( "next" );
	graph.Execute();
	Check( trace.back() == "next" && graph.LastStats().passes == 1, "the frame after records its own" );
	graph.EndFrame();
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	RG3: a resource dies while a waiting pass names it. The graveyard tells the graph, whose nodes take a copy of
	the state the owner's record held; the record then serves a new resource, which the passes after name. A
	texture is a read of a pass while one names it or it is out of ALL_SHADER_RESOURCE.
*/
void GraphRetire( idTestGpu & gpu ) {
	idD3D12UploadPages constants( gpu.device, 1 << 20, L"test constants page" );
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, constants, computeRoot );
	gpu.graveyard.SetBuried( [&graph]( const ID3D12Pageable & object ) { graph.Retire( object ); } );
	using access = d3d12GraphAccess_t;
	const auto make = [&gpu]( const wchar_t * name ) { return D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COMMON, name ); };
	idComPtr<ID3D12Resource> buffer = make( L"test retired" );
	idComPtr<ID3D12Resource> next = make( L"test next" );
	ID3D12Resource * const first = buffer.Get();
	d3d12ResourceState_t record; // the owner's

	graph.BeginFrame( { false, false, nullptr, false } );
	const d3d12ResourceState_t * firstState = nullptr;
	const d3d12GraphResource_t written = graph.Import( "test retired", { first, &record } );
	graph.AddPass( "first", d3d12GraphPass_t::COPY, { { written, access::COPY_DEST } }, [&firstState, written]( idD3D12GraphContext & context ) { firstState = &context.State( written ); }, true );
	Check( graph.Names( *first ), "a waiting pass names it" );
	gpu.graveyard.Bury( std::move( buffer ) );
	Check( !graph.Names( *first ), "buried: named no more" );
	record = d3d12ResourceState_t();
	const d3d12GraphResource_t read = graph.Import( "test next", { next.Get(), &record } );
	graph.AddPass( "next", d3d12GraphPass_t::COPY, { { read, access::COPY_SOURCE } }, []( idD3D12GraphContext & ) {}, true );
	graph.Execute();
	Check( firstState != nullptr && firstState != &record && firstState->current == D3D12_RESOURCE_STATE_COPY_DEST
			&& record.current == D3D12_RESOURCE_STATE_COPY_SOURCE,
		"the dead one's pass transitions a copy of its state; the record holds the next one's alone" );
	graph.EndFrame();

	gpu.textures.SetGraph( &graph );
	const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test read" );
	if ( Check( handle != textureHandle_t::NONE, "the texture" ) ) {
		Check( gpu.textures.Read( handle ).has_value(), "a new texture, in COPY_DEST, is a read" );
		gpu.textures.MakeReadable( handle );
		gpu.barriers.Flush();
		graph.BeginFrame( { false, false, nullptr, false } );
		Check( !gpu.textures.Read( handle ), "a readable one no pass names is none" );
		d3d12TextureSurface_t & surface = gpu.textures.Find( handle )->surface;
		ID3D12Resource * const resource = surface.resource.Get();
		const d3d12GraphResource_t copied = graph.Import( "test copied", { resource, &surface.state } );
		graph.AddPass( "copy into it", d3d12GraphPass_t::COPY, { { copied, access::COPY_DEST } }, []( idD3D12GraphContext & ) {}, true );
		const std::optional<d3d12GraphRead_t> named = gpu.textures.Read( handle );
		Check( named && named->import.resource == resource && named->import.state == &surface.state, "one a waiting pass names is a read" );
		gpu.textures.Destroy( handle );
		Check( !graph.Names( *resource ), "destroyed: named no more" );
		graph.Execute();
		graph.EndFrame();
	}
	gpu.textures.SetGraph( nullptr );
	gpu.graveyard.SetBuried( nullptr );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	Draws into the HDR scene with preExposure 0.5, four stripes of 16 columns, cleared to 0:

	  0  ONE ONE: colour 2 twice           radiance 4 → 2 in the scene, alpha max( 1, 1 ) = 1
	  1  ONE ONE: colour 1, then -1        the negative adds nothing: 0.5
	  2  ONE ONE: colour 1, alpha 0.75 x2  alpha by MAX: 0.75, where a UNORM target would clamp the sum at 1
	  3  ONE ZERO 1, then DST_COLOR ZERO   a factor of 0.5 multiplies the scene and is no radiance: 0.25
	  then stripe 0 copied into a float texture and drawn over stripe 3 by texture.vfp: SceneColor and
	  SceneOutput give back the 2 the scene held
*/
void HdrScene( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPES = 4;
	constexpr int STRIPE = SIZE / STRIPES;
	constexpr float PRE_EXPOSURE = 0.5f;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t color = fixture.Program( "color" );
	const programHandle_t texture = fixture.Program( "texture" );
	const d3d12Program_t * colorProgram = fixture.shaders.FindProgram( color );
	if ( !Check( colorProgram != nullptr && fixture.shaders.FindProgram( texture ) != nullptr, "color and texture" )
		|| !Check( colorProgram->colorConstants && colorProgram->info.samplerMask == 0, "color reads the colour constants of b3, no slot" ) ) {
		return;
	}
	std::array<idDrawVert, 4 * STRIPES> verts;
	std::array<triIndex_t, 6 * STRIPES> indexes;
	for ( int stripe = 0; stripe < STRIPES; stripe++ ) {
		const float left = -1.0f + 2.0f * stripe / STRIPES;
		const float right = left + 2.0f / STRIPES;
		const float corners[4][2] = { { left, -1.0f }, { right, -1.0f }, { right, 1.0f }, { left, 1.0f } };
		for ( int i = 0; i < 4; i++ ) {
			idDrawVert & vert = verts[stripe * 4 + i];
			vert.Clear();
			vert.xyz.Set( corners[i][0], corners[i][1], 0.0f );
			vert.SetTexCoord( 0.5f, 0.5f );
		}
		constexpr triIndex_t QUAD[6] = { 0, 1, 2, 0, 2, 3 };
		for ( int i = 0; i < 6; i++ ) {
			indexes[stripe * 6 + i] = static_cast<triIndex_t>( stripe * 4 + QUAD[i] );
		}
	}
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( fixture.scene.Color( true ).resource != nullptr, "the HDR scene" ) ) {
		return;
	}
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( verts ) ), verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( indexes ) ), indexes.data() );
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	parms[RENDERPARM_TEXTUREMATRIX_S].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_TEXTUREMATRIX_T].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const auto draw = [&]( int stripe, programHandle_t program, uint64 blend, const idVec4 & rgba ) {
		latch.program = program;
		latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | blend;
		parms[RENDERPARM_COLOR] = rgba;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		fixture.recorder.Draw( latch, key, dc );
	};

	fixture.recorder.SetHdr( true, PRE_EXPOSURE );
	clearDesc_t clear = {};
	clear.rect = latch.viewport;
	clear.color = true;
	clear.colorWriteMask = 0xF;
	renderLatch_t clearLatch = latch;
	clearLatch.stateBits = 0;
	fixture.recorder.Clear( clearLatch, clear );
	constexpr uint64 ADD = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	draw( 0, color, ADD, idVec4( 2.0f, 2.0f, 2.0f, 1.0f ) );
	draw( 0, color, ADD, idVec4( 2.0f, 2.0f, 2.0f, 1.0f ) );
	draw( 1, color, ADD, idVec4( 1.0f, 1.0f, 1.0f, 1.0f ) );
	draw( 1, color, ADD, idVec4( -1.0f, -1.0f, -1.0f, 1.0f ) );
	draw( 2, color, ADD, idVec4( 1.0f, 1.0f, 1.0f, 0.75f ) );
	draw( 2, color, ADD, idVec4( 1.0f, 1.0f, 1.0f, 0.75f ) );
	draw( 3, color, GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO, idVec4( 1.0f, 1.0f, 1.0f, 1.0f ) );
	draw( 3, color, GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO, idVec4( 0.5f, 0.5f, 0.5f, 1.0f ) );

	const auto readScene = [&]() {
		fixture.recorder.EndPass();
		idD3D12SceneTarget::surface_t & hdr = fixture.scene.Color( true );
		const std::vector<uint64> raw = ReadTexels<uint64>( gpu, *hdr.resource.Get(), hdr.state );
		std::vector<idVec4> texels;
		for ( uint64 texel : raw ) {
			texels.push_back( HalfTexel( texel ) );
		}
		fixture.NewList();
		return texels;
	};
	const auto checkStripe = [&]( const std::vector<idVec4> & texels, int stripe, const idVec4 & expected, const char * what ) {
		int wrong = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = stripe * STRIPE; column < ( stripe + 1 ) * STRIPE; column++ ) {
				wrong += texels[static_cast<size_t>( row ) * SIZE + column].Compare( expected, 1e-3f ) ? 0 : 1;
			}
		}
		const idVec4 & first = texels[static_cast<size_t>( stripe ) * STRIPE];
		Check( wrong == 0, va( "%s: %d pixels unlike %s (%s)", what, wrong, expected.ToString( 3 ), first.ToString( 3 ) ) );
	};
	std::vector<idVec4> texels = readScene();
	if ( Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the HDR scene is read" ) ) {
		checkStripe( texels, 0, idVec4( 2.0f, 2.0f, 2.0f, 1.0f ), "2 + 2 = 4 times 0.5" );
		checkStripe( texels, 1, idVec4( 0.5f, 0.5f, 0.5f, 1.0f ), "a negative output adds nothing" );
		checkStripe( texels, 2, idVec4( 1.0f, 1.0f, 1.0f, 0.75f ), "alpha by MAX" );
		checkStripe( texels, 3, idVec4( 0.25f, 0.25f, 0.25f, 1.0f ), "a factor is no radiance" );
	}

	const textureHandle_t copy = gpu.textures.Create( Opts( FMT_RGBA8, STRIPE, SIZE, 1 ), textureRole_t::COLOR_COPY, POINT_CLAMP, "test hdr copy" );
	idD3D12ScreenCopies copies( gpu, gpu.barriers, fixture.scene, gpu.textures, fixture.passes, gpu.rtvPool );
	fixture.recorder.EndPass();
	copies.Color( copy, 0, 0, STRIPE, SIZE, true );
	Check( gpu.textures.IsLinear( copy ), "a copy of the HDR scene is linear" );
	latch.textures[0][static_cast<size_t>( textureKind_t::TEX_2D )] = copy;
	draw( 3, texture, GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO, idVec4( 1.0f, 1.0f, 1.0f, 1.0f ) );
	texels = readScene();
	if ( !texels.empty() ) {
		checkStripe( texels, 3, idVec4( 2.0f, 2.0f, 2.0f, 1.0f ), "copy, SceneColor, SceneOutput: the scene's value again" );
	}

	// the gamma composite, preExposure 0.5: the clear is enc( 0.5 * dec( c ) ), an alpha blend mixes in gamma,
	// a factor is not exposed
	fixture.recorder.SetHdrGamma( true );
	clear.rgba[0] = clear.rgba[1] = clear.rgba[2] = 0.5f;
	clear.rgba[3] = 1.0f;
	fixture.recorder.Clear( clearLatch, clear );
	draw( 0, color, GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA, idVec4( 1.0f, 1.0f, 1.0f, 0.25f ) );
	draw( 1, color, GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO, idVec4( 0.5f, 0.5f, 0.5f, 1.0f ) );
	texels = readScene();
	const float cleared = R_LinearToSRGB( R_SRGBToLinear( 0.5f ) * PRE_EXPOSURE );
	const float white = R_LinearToSRGB( PRE_EXPOSURE );
	if ( !texels.empty() ) {
		const float mixed = 0.25f * white + 0.75f * cleared;
		checkStripe( texels, 0, idVec4( mixed, mixed, mixed, 0.8125f ), "an alpha blend in gamma" );
		checkStripe( texels, 1, idVec4( 0.5f * cleared, 0.5f * cleared, 0.5f * cleared, 1.0f ), "a factor in gamma is not exposed" );
		checkStripe( texels, 2, idVec4( cleared, cleared, cleared, 1.0f ), "a clear in gamma" );
	}
	fixture.recorder.SetHdr( false, PRE_EXPOSURE );
	Check( !fixture.recorder.HdrGamma(), "the end of the HDR scene ends the gamma composite" );
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	gpu.textures.Destroy( copy );
	CheckNoLayerErrors( gpu );
}

// ---- the thin G-buffer (R14) ----------------------------------------------------------------------------------

// The G-buffer of a test scene, level 0 of each target as 32-bit texels; ends the pass and opens a new list.
struct gbufferTexels_t {
	std::vector<uint32> normal;	  // two SNORM16
	std::vector<uint32> material; // RGBA8, rgb sRGB
	std::vector<uint32> motion;	  // two halfs
	std::vector<uint32> albedo;	  // RGBA8, rgb sRGB; a what was drawn
	std::vector<uint32> id;		  // a record + 1 and GBUFFER_ID_*
};

[[nodiscard]] gbufferTexels_t ReadGBuffer( idTestGpu & gpu, idTestRecorder & fixture ) {
	fixture.recorder.EndPass();
	gbufferTexels_t texels;
	std::vector<uint32> * const targets[] = { &texels.normal, &texels.material, &texels.motion, &texels.albedo, &texels.id };
	static_assert( idD3D12SceneTarget::GBUFFER_ID == 4 );
	static_assert( std::size( targets ) == idD3D12SceneTarget::GBUFFER_TARGETS );
	for ( size_t i = 0; i < std::size( targets ); i++ ) {
		idD3D12SceneTarget::surface_t & surface = fixture.scene.GBuffer( i );
		*targets[i] = ReadTexels( gpu, *surface.resource.Get(), surface.state );
	}
	fixture.NewList();
	return texels;
}

[[nodiscard]] idVec2 Snorm16Pair( uint32 texel ) {
	return idVec2( Max( -1.0f, static_cast<int16>( texel & 0xFFFF ) / 32767.0f ), Max( -1.0f, static_cast<int16>( texel >> 16 ) / 32767.0f ) );
}

[[nodiscard]] idVec2 HalfPair( uint32 texel ) {
	return idVec2( HalfToFloat( static_cast<uint16>( texel ) ), HalfToFloat( static_cast<uint16>( texel >> 16 ) ) );
}

// include/gbuffer.hlsli's EncodeOctahedral
[[nodiscard]] idVec2 OctahedralRef( idVec3 n ) {
	n /= idMath::Fabs( n.x ) + idMath::Fabs( n.y ) + idMath::Fabs( n.z );
	if ( n.z >= 0.0f ) {
		return idVec2( n.x, n.y );
	}
	return idVec2( ( 1.0f - idMath::Fabs( n.y ) ) * ( n.x >= 0.0f ? 1.0f : -1.0f ), ( 1.0f - idMath::Fabs( n.x ) ) * ( n.y >= 0.0f ? 1.0f : -1.0f ) );
}

// A vertex attribute as the program reads it: UNORM bytes, * 2 - 1.
[[nodiscard]] idVec4 VertexDirection( const byte bytes[4] ) {
	return idVec4( bytes[0] / 255.0f * 2.0f - 1.0f, bytes[1] / 255.0f * 2.0f - 1.0f, bytes[2] / 255.0f * 2.0f - 1.0f, bytes[3] / 255.0f * 2.0f - 1.0f );
}

// The opening of the G-buffer as idD3D12Context::BeginGBuffer does it, over the whole test scene.
[[nodiscard]] bool BeginTestGBuffer( idTestGpu & gpu, idTestRecorder & fixture ) {
	fixture.recorder.EndPass();
	if ( !Check( fixture.scene.EnsureGBuffer(), "the G-buffer's surfaces" ) ) {
		return false;
	}
	fixture.scene.ClearGBuffer( gpu.barriers, gpu.List(), { 0, 0, idTestRecorder::SIZE, idTestRecorder::SIZE } );
	fixture.recorder.BeginScenePass( "gbuffer", d3d12PassTarget_t::GBUFFER );
	return true;
}

// Quads over stripes of a quarter of the scene each, at z = 0, with a normal, a tangent and a joint (0, weight 1).
struct gbufferQuads_t {
	static constexpr int STRIPES = 4;
	std::array<idDrawVert, 4 * STRIPES> verts;
	std::array<triIndex_t, 6 * STRIPES> indexes;

	gbufferQuads_t() {
		for ( int stripe = 0; stripe < STRIPES; stripe++ ) {
			const float left = -1.0f + 2.0f * stripe / STRIPES;
			const float right = left + 2.0f / STRIPES;
			const float corners[4][2] = { { left, -1.0f }, { right, -1.0f }, { right, 1.0f }, { left, 1.0f } };
			for ( int i = 0; i < 4; i++ ) {
				idDrawVert & vert = verts[stripe * 4 + i];
				vert.Clear();
				vert.xyz.Set( corners[i][0], corners[i][1], 0.0f );
				vert.SetTexCoord( 0.5f, 0.5f );
				vert.SetNormal( 0.0f, 0.0f, 1.0f );
				vert.SetTangent( 1.0f, 0.0f, 0.0f );
				vert.SetBiTangentSign( 1.0f );
				vert.color2[0] = 255;
			}
			constexpr triIndex_t QUAD[6] = { 0, 1, 2, 0, 2, 3 };
			for ( int i = 0; i < 6; i++ ) {
				indexes[stripe * 6 + i] = static_cast<triIndex_t>( stripe * 4 + QUAD[i] );
			}
		}
	}
};

/*
	gbuffer.vfp, depth-equal over the depth of depth.vfp, in the HDR scene's linear phase; stripes of 16 columns:

	  0  a bump texel tilted along the tangent, a model matrix turned 90 degrees about z, a specular map of sRGB
	     128 times ( 1, 0.5, 0.25 ), gloss 1.2, a YCoCg diffuse texel times ( 0.5, 1, 0.25 ): the world normal, F0,
	     roughness and albedo, drawn 1, id 0; the previous MVP is this one
	  1  the same, but the weapon: it must not reflect (its own F0, roughness 1, id GBUFFER_ID_NO_REFLECT) and is
	     drawn 0.5; the previous MVP a quarter of clip space to the left: 8 pixels of motion to the right
	  2  drawn by the G-buffer only: no depth of its own, so depth-equal leaves the cleared zeros, the id's too
	  3  stripe 0 again, lit by the forward path only: id GBUFFER_ID_FORWARD
*/
void GBuffer( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPE = SIZE / gbufferQuads_t::STRIPES;
	constexpr float GLOSS = 1.2f;
	constexpr byte BUMP[4] = { 0, 128, 0, 204 }; // wy: x 0.3 and y about 0 in tangent space
	constexpr byte SPECULAR[4] = { 128, 128, 128, 255 };
	constexpr byte DIFFUSE[4] = { 160, 112, 0, 200 }; // Co, Cg, the scale, Y: a light red
	const idVec4 specularModifier( 1.0f, 0.5f, 0.25f, 1.0f );
	const idVec4 diffuseModifier( 0.5f, 1.0f, 0.25f, 1.0f );
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t depth = fixture.Program( "depth" );
	const programHandle_t gbuffer = fixture.Program( "gbuffer" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( gbuffer );
	if ( !Check( linked != nullptr && fixture.shaders.FindProgram( depth ) != nullptr, "depth and gbuffer" )
		|| !Check( linked->info.samplerMask == 7, "gbuffer samples slots 0, 1 and 2" ) ) {
		return;
	}
	const auto texture = [&]( const byte texel[4], const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		gpu.textures.Upload( handle, 0, 0, 1, 1, texel, 0 );
		return handle;
	};
	const textureHandle_t bump = texture( BUMP, "test bump" );
	const textureHandle_t specular = texture( SPECULAR, "test specular" );
	const textureHandle_t diffuse = texture( DIFFUSE, "test diffuse" );

	const gbufferQuads_t quads;
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.verts ) ),
		quads.verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.indexes ) ),
		quads.indexes.data() );
	if ( !Check( fixture.scene.Color( true ).resource != nullptr && vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE,
			 "the HDR scene and the quads" ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
		parms[RENDERPARM_PREVMVPMATRIX_X + row][row] = 1.0f;
	}
	parms[RENDERPARM_MODELMATRIX_X].Set( 0.0f, -1.0f, 0.0f, 0.0f ); // 90 degrees about z
	parms[RENDERPARM_MODELMATRIX_Y].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_MODELMATRIX_Z].Set( 0.0f, 0.0f, 1.0f, 0.0f );
	parms[RENDERPARM_BUMPMATRIX_S].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_BUMPMATRIX_T].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	parms[RENDERPARM_SPECULARMATRIX_S] = parms[RENDERPARM_BUMPMATRIX_S];
	parms[RENDERPARM_SPECULARMATRIX_T] = parms[RENDERPARM_BUMPMATRIX_T];
	parms[RENDERPARM_DIFFUSEMATRIX_S] = parms[RENDERPARM_BUMPMATRIX_S];
	parms[RENDERPARM_DIFFUSEMATRIX_T] = parms[RENDERPARM_BUMPMATRIX_T];
	parms[RENDERPARM_GLOBALEYEPOS].Set( 0.0f, 0.0f, 10.0f, 1.0f );
	parms[RENDERPARM_SPECULARMODIFIER] = specularModifier;
	parms[RENDERPARM_DIFFUSEMODIFIER] = diffuseModifier;
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	latch.textures[0][static_cast<size_t>( textureKind_t::TEX_2D )] = bump;
	latch.textures[1][static_cast<size_t>( textureKind_t::TEX_2D )] = specular;
	latch.textures[2][static_cast<size_t>( textureKind_t::TEX_2D )] = diffuse;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const auto draw = [&]( int stripe, programHandle_t program, uint64 stateBits ) {
		latch.program = program;
		latch.stateBits = stateBits;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		fixture.recorder.Draw( latch, key, dc );
	};

	fixture.recorder.SetHdr( true, 1.0f );
	clearDesc_t clear = {};
	clear.rect = latch.viewport;
	clear.color = clear.depth = clear.stencil = true;
	clear.colorWriteMask = 0xF;
	renderLatch_t clearLatch = latch;
	clearLatch.stateBits = 0;
	fixture.recorder.Clear( clearLatch, clear );
	draw( 0, depth, GLS_DEFAULT );
	draw( 1, depth, GLS_DEFAULT );
	draw( 3, depth, GLS_DEFAULT );
	if ( !BeginTestGBuffer( gpu, fixture ) ) {
		return;
	}
	constexpr uint64 EQUAL = GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL;
	const float halfSize = SIZE * 0.5f;
	parms[RENDERPARM_GBUFFER].Set( GLOSS, 1.0f, halfSize, halfSize );
	draw( 0, gbuffer, EQUAL );
	parms[RENDERPARM_GBUFFER].Set( GLOSS, 1.0f + 8.0f, halfSize, halfSize );
	draw( 3, gbuffer, EQUAL );
	parms[RENDERPARM_GBUFFER].Set( GLOSS, 4.0f, halfSize, halfSize );
	parms[RENDERPARM_PREVMVPMATRIX_X].Set( 1.0f, 0.0f, 0.0f, -0.25f );
	draw( 1, gbuffer, EQUAL );
	draw( 2, gbuffer, EQUAL );
	fixture.recorder.EndScenePass();
	const d3d12DrawStats_t stats = fixture.recorder.TakeStats();
	Check( stats.draws == 7 && stats.skipped == 0 && stats.unboundSlots == 0, va( "%d draws, %d skipped, %d unbound", stats.draws, stats.skipped, stats.unboundSlots ) );

	// the expected values, as the program computes them
	const idVec4 vNormal = VertexDirection( quads.verts[0].normal );
	const idVec4 vTangent = VertexDirection( quads.verts[0].tangent );
	const idVec3 vBinormal = vNormal.ToVec3().Cross( vTangent.ToVec3() ) * vTangent.w;
	idVec3 local( BUMP[3] / 255.0f - 0.5f, BUMP[1] / 255.0f - 0.5f, 0.0f );
	local.z = idMath::Sqrt( idMath::Fabs( local.x * local.x + local.y * local.y - 0.25f ) );
	local.Normalize();
	const idVec3 model = vTangent.ToVec3() * local.x + vBinormal * local.y + vNormal.ToVec3() * local.z;
	idVec3 world( -model.y, model.x, model.z );
	world.Normalize();
	const idVec2 normal = OctahedralRef( world );
	idVec3 f0;
	for ( int i = 0; i < 3; i++ ) {
		f0[i] = idMath::ClampFloat( 0.0f, 1.0f, R_SRGBToLinear( SPECULAR[i] / 255.0f ) * specularModifier[i] );
	}
	const float gloss = idMath::ClampFloat( 0.0f, 1.0f, idMath::Sqrt( f0.x * 0.2126f + f0.y * 0.7152f + f0.z * 0.0722f ) * GLOSS );
	const auto encode = [&]( float linear ) { return static_cast<int>( idMath::Floor( R_LinearToSRGB( linear ) * 255.0f + 0.5f ) ); };
	const std::array<int, 4> material = { encode( f0.x ), encode( f0.y ), encode( f0.z ),
		static_cast<int>( idMath::Floor( ( 1.0f - gloss ) * 255.0f + 0.5f ) ) };
	// include/ycocg.hlsli's ConvertYCoCgToRGB
	const float chromaScale = 1.0f / ( DIFFUSE[2] / 255.0f * 31.875f + 1.0f );
	const idVec4 ycocg( DIFFUSE[0] / 255.0f * chromaScale, DIFFUSE[1] / 255.0f * chromaScale, chromaScale, DIFFUSE[3] / 255.0f );
	const idVec3 diffuseRgb( ycocg.x - ycocg.y + ycocg.w, ycocg.y - 0.50196078f * ycocg.z + ycocg.w,
		-ycocg.x - ycocg.y + 1.00392156f * ycocg.z + ycocg.w );
	std::array<int, 4> albedo = { 0, 0, 0, 255 };
	for ( int i = 0; i < 3; i++ ) {
		albedo[i] = encode( idMath::ClampFloat( 0.0f, 1.0f, R_SRGBToLinear( diffuseRgb[i] ) * diffuseModifier[i] ) );
	}
	const std::array<int, 4> weaponAlbedo = { albedo[0], albedo[1], albedo[2], 128 };

	const gbufferTexels_t texels = ReadGBuffer( gpu, fixture );
	if ( !Check( texels.normal.size() == static_cast<size_t>( SIZE ) * SIZE && texels.material.size() == texels.normal.size()
				 && texels.motion.size() == texels.normal.size() && texels.albedo.size() == texels.normal.size() && texels.id.size() == texels.normal.size(),
			 "the G-buffer is read" ) ) {
		return;
	}
	const auto byteNear = []( uint32 texel, const std::array<int, 4> & expected ) {
		for ( int channel = 0; channel < 4; channel++ ) {
			if ( std::abs( static_cast<int>( ( texel >> ( channel * 8 ) ) & 0xFF ) - expected[channel] ) > 1 ) {
				return false;
			}
		}
		return true;
	};
	struct stripe_t {
		const char * what;
		bool surface;
		std::array<int, 4> material;
		idVec2 motion;
		std::array<int, 4> albedo;
		uint32 id;
	};
	// the weapon keeps its F0; its roughness is that of nothing reflected
	const std::array<int, 4> weaponMaterial = { material[0], material[1], material[2], 255 };
	const std::array<stripe_t, gbufferQuads_t::STRIPES> expected = { {
		{ "a still reflecting surface", true, material, idVec2( 0.0f, 0.0f ), albedo, 0 },
		{ "the moving weapon, which does not reflect", true, weaponMaterial, idVec2( 8.0f, 0.0f ), weaponAlbedo, GBUFFER_ID_NO_REFLECT },
		{ "no depth of its own", false, { 0, 0, 0, 0 }, idVec2( 0.0f, 0.0f ), { 0, 0, 0, 0 }, 0 },
		{ "lit by the forward path only", true, material, idVec2( 0.0f, 0.0f ), albedo, GBUFFER_ID_FORWARD },
	} };
	Check( material[0] > 0 && material[3] < 255, va( "the test's F0 and roughness tell a weapon: %d and %d", material[0], material[3] ) );
	for ( int stripe = 0; stripe < gbufferQuads_t::STRIPES; stripe++ ) {
		const stripe_t & want = expected[stripe];
		int wrongNormal = 0;
		int wrongMaterial = 0;
		int wrongMotion = 0;
		int wrongAlbedo = 0;
		int wrongId = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = stripe * STRIPE; column < ( stripe + 1 ) * STRIPE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				wrongId += ( texels.id[at] == want.id ) ? 0 : 1;
				wrongNormal += ( want.surface ? Snorm16Pair( texels.normal[at] ).Compare( normal, 2e-4f ) : texels.normal[at] == 0 ) ? 0 : 1;
				wrongMaterial += byteNear( texels.material[at], want.material ) ? 0 : 1;
				// what was not drawn is zero to the bit: a consumer tells a hole by it
				wrongAlbedo += ( want.surface ? byteNear( texels.albedo[at], want.albedo ) : texels.albedo[at] == 0 ) ? 0 : 1;
				// the motion of a still surface is zero to the bit
				wrongMotion += ( want.motion.x == 0.0f ? texels.motion[at] == 0 : HalfPair( texels.motion[at] ).Compare( want.motion, 1e-2f ) ) ? 0 : 1;
			}
		}
		const size_t first = static_cast<size_t>( stripe ) * STRIPE;
		Check( wrongNormal == 0, va( "stripe %d, %s: %d normals wrong (%s, not %s)", stripe, want.what, wrongNormal, Snorm16Pair( texels.normal[first] ).ToString( 4 ), want.surface ? normal.ToString( 4 ) : "zero" ) );
		Check( wrongMaterial == 0, va( "stripe %d, %s: %d F0 and roughness wrong (%08x, not %02x%02x%02x%02x)", stripe, want.what, wrongMaterial, texels.material[first], want.material[3], want.material[2], want.material[1], want.material[0] ) );
		Check( wrongMotion == 0, va( "stripe %d, %s: %d motions wrong (%s, not %s)", stripe, want.what, wrongMotion, HalfPair( texels.motion[first] ).ToString( 3 ), want.motion.ToString( 3 ) ) );
		Check( wrongAlbedo == 0, va( "stripe %d, %s: %d albedos wrong (%08x, not %02x%02x%02x%02x)", stripe, want.what, wrongAlbedo, texels.albedo[first], want.albedo[3], want.albedo[2], want.albedo[1], want.albedo[0] ) );
		Check( wrongId == 0, va( "stripe %d, %s: %d ids wrong (%08x, not %08x)", stripe, want.what, wrongId, texels.id[first], want.id ) );
	}
	fixture.recorder.SetHdr( false, 1.0f );
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	gpu.textures.Destroy( bump );
	gpu.textures.Destroy( specular );
	gpu.textures.Destroy( diffuse );
	CheckNoLayerErrors( gpu );
}

// gbuffer_pbr against gbuffer: without a map it writes the same texels; with a roughness, a metalness and an
// occlusion map the roughness is the map's, F0 the albedo, the albedo black and its alpha the occlusion's.
void GBufferPbr( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPE = SIZE / gbufferQuads_t::STRIPES;
	constexpr byte BUMP[4] = { 0, 128, 0, 204 };
	constexpr byte SPECULAR[4] = { 128, 128, 128, 255 };
	constexpr byte DIFFUSE[4] = { 160, 112, 0, 200 };
	constexpr byte ROUGHNESS[4] = { 0, 64, 0, 255 };
	constexpr byte METALNESS[4] = { 0, 255, 0, 255 };
	constexpr byte OCCLUSION[4] = { 0, 128, 0, 255 };
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t depth = fixture.Program( "depth" );
	const programHandle_t plain = fixture.Program( "gbuffer" );
	const programHandle_t pbr = fixture.Program( "gbuffer_pbr" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( pbr );
	if ( !Check( linked != nullptr && fixture.shaders.FindProgram( plain ) != nullptr && fixture.shaders.FindProgram( depth ) != nullptr, "the programs" )
		|| !Check( linked->info.samplerMask == 0x7F, va( "gbuffer_pbr samples slots 0 to 6, not %04x", linked->info.samplerMask ) ) ) {
		return;
	}
	std::vector<textureHandle_t> made;
	const auto texture = [&]( const byte texel[4], const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		gpu.textures.Upload( handle, 0, 0, 1, 1, texel, 0 );
		made.push_back( handle );
		return handle;
	};
	const gbufferQuads_t quads;
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.verts ) ),
		quads.verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.indexes ) ),
		quads.indexes.data() );
	if ( !Check( fixture.scene.Color( true ).resource != nullptr && vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE,
			 "the HDR scene and the quads" ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
		parms[RENDERPARM_PREVMVPMATRIX_X + row][row] = 1.0f;
		parms[RENDERPARM_MODELMATRIX_X + Min( row, 2 )][Min( row, 2 )] = 1.0f;
	}
	parms[RENDERPARM_BUMPMATRIX_S].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_BUMPMATRIX_T].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	parms[RENDERPARM_SPECULARMATRIX_S] = parms[RENDERPARM_BUMPMATRIX_S];
	parms[RENDERPARM_SPECULARMATRIX_T] = parms[RENDERPARM_BUMPMATRIX_T];
	parms[RENDERPARM_DIFFUSEMATRIX_S] = parms[RENDERPARM_BUMPMATRIX_S];
	parms[RENDERPARM_DIFFUSEMATRIX_T] = parms[RENDERPARM_BUMPMATRIX_T];
	parms[RENDERPARM_GLOBALEYEPOS].Set( 0.0f, 0.0f, 10.0f, 1.0f );
	parms[RENDERPARM_SPECULARMODIFIER].Set( 1.0f, 0.5f, 0.25f, 1.0f );
	parms[RENDERPARM_DIFFUSEMODIFIER].Set( 0.5f, 1.0f, 0.25f, 1.0f );
	const float halfSize = SIZE * 0.5f;
	parms[RENDERPARM_GBUFFER].Set( 1.2f, 1.0f, halfSize, halfSize );
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	const textureHandle_t images[7] = { texture( BUMP, "test bump" ), texture( SPECULAR, "test specular" ), texture( DIFFUSE, "test diffuse" ),
		texture( ROUGHNESS, "test roughness" ), texture( METALNESS, "test metalness" ), texture( OCCLUSION, "test occlusion" ),
		texture( OCCLUSION, "test height" ) };
	for ( int slot = 0; slot < 7; slot++ ) {
		latch.textures[slot][static_cast<size_t>( textureKind_t::TEX_2D )] = images[slot];
	}
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const auto draw = [&]( int stripe, programHandle_t program, uint64 stateBits ) {
		latch.program = program;
		latch.stateBits = stateBits;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		fixture.recorder.Draw( latch, key, dc );
	};
	fixture.recorder.SetHdr( true, 1.0f );
	clearDesc_t clear = {};
	clear.rect = latch.viewport;
	clear.color = clear.depth = clear.stencil = true;
	clear.colorWriteMask = 0xF;
	renderLatch_t clearLatch = latch;
	clearLatch.stateBits = 0;
	fixture.recorder.Clear( clearLatch, clear );
	for ( int stripe = 0; stripe < 3; stripe++ ) {
		draw( stripe, depth, GLS_DEFAULT );
	}
	if ( !BeginTestGBuffer( gpu, fixture ) ) {
		return;
	}
	constexpr uint64 EQUAL = GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL;
	draw( 0, plain, EQUAL );
	draw( 1, pbr, EQUAL ); // rpPbrParms 0: no map
	parms[RENDERPARM_PBR].Set( 8.0f + 16.0f + 32.0f, 0.0f, 0.0f, 0.0f );
	draw( 2, pbr, EQUAL );
	fixture.recorder.EndScenePass();

	const gbufferTexels_t texels = ReadGBuffer( gpu, fixture );
	if ( !Check( texels.material.size() == static_cast<size_t>( SIZE ) * SIZE && texels.albedo.size() == texels.material.size(), "the G-buffer is read" ) ) {
		return;
	}
	const auto channel = []( uint32 texel, int index ) { return static_cast<int>( ( texel >> ( index * 8 ) ) & 0xFF ); };
	const size_t middle = static_cast<size_t>( SIZE / 2 ) * SIZE + STRIPE / 2;
	const uint32 plainMaterial = texels.material[middle];
	const uint32 plainAlbedo = texels.albedo[middle];
	Check( channel( plainAlbedo, 3 ) == 255 && ( plainAlbedo & 0xFFFFFF ) != 0 && ( plainMaterial & 0xFFFFFF ) != 0, va( "gbuffer drew: %08x %08x", plainMaterial, plainAlbedo ) );
	Check( texels.material[middle + STRIPE] == plainMaterial && texels.albedo[middle + STRIPE] == plainAlbedo
			&& texels.normal[middle + STRIPE] == texels.normal[middle],
		va( "gbuffer_pbr without a map: %08x %08x, not gbuffer's %08x %08x", texels.material[middle + STRIPE], texels.albedo[middle + STRIPE],
			plainMaterial, plainAlbedo ) );
	const uint32 material = texels.material[middle + 2 * STRIPE];
	const uint32 albedo = texels.albedo[middle + 2 * STRIPE];
	Check( std::abs( channel( material, 3 ) - ROUGHNESS[1] ) <= 1, va( "the roughness is the map's %d, not %d", ROUGHNESS[1], channel( material, 3 ) ) );
	for ( int i = 0; i < 3; i++ ) {
		Check( std::abs( channel( material, i ) - channel( plainAlbedo, i ) ) <= 1, va( "a metal's F0 is its albedo: channel %d is %d, not %d", i, channel( material, i ), channel( plainAlbedo, i ) ) );
	}
	Check( ( albedo & 0xFFFFFF ) == 0, va( "a metal scatters nothing: %06x", albedo & 0xFFFFFF ) );
	const int occluded = static_cast<int>( idMath::Floor( ( 1.0f - 0.1875f * ( 1.0f - OCCLUSION[1] / 255.0f ) ) * 255.0f + 0.5f ) );
	Check( std::abs( channel( albedo, 3 ) - occluded ) <= 1, va( "the alpha holds the occlusion: %d, not %d", channel( albedo, 3 ), occluded ) );

	fixture.recorder.SetHdr( false, 1.0f );
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	for ( const textureHandle_t handle : made ) {
		gpu.textures.Destroy( handle );
	}
	CheckNoLayerErrors( gpu );
}

/*
	R26: the quads skinned once (idD3D12Skinning), drawn by depth and by gbuffer_skinned depth-equal over it. Two
	blocks of the same joints, laid out as the front end does (R_JointMotionLayout): the current ones (the identity),
	then the previous ones, the last of them a quarter of clip space to the left. Every vertex takes that joint.
	Stripe 0 from block 0 with the previous joints' row: 8 pixels of motion to the right; stripe 1 from block 1
	with row 0: none. Again with TAA's jitter in both MVPs, as RB_SetGBufferSpace gives them: the same motion, none
	to the bit. A draw of joints no job named is skipped.
*/
void MotionVectors( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPE = SIZE / gbufferQuads_t::STRIPES;
	constexpr int JOINTS = 136;
	constexpr jointMotionLayout_t LAYOUT = R_JointMotionLayout( JOINTS, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT );
	constexpr int PREVIOUS_ROW = LAYOUT.motionRow;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t depth = fixture.Program( "depth" );
	const programHandle_t gbuffer = fixture.Program( "gbuffer_skinned" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( gbuffer );
	if ( !Check( linked != nullptr && fixture.shaders.FindProgram( depth ) != nullptr, "depth and gbuffer_skinned" ) ) {
		return;
	}
	gbufferQuads_t quads;
	for ( idDrawVert & vertex : quads.verts ) {
		vertex.color[0] = JOINTS - 1;
	}
	std::vector<idVec4> joints( 2 * LAYOUT.bytes / sizeof( idVec4 ), vec4_zero );
	for ( int block = 0; block < 4; block++ ) {
		for ( int joint = 0; joint < JOINTS; joint++ ) {
			idVec4 * rows = &joints[( block / 2 ) * ( LAYOUT.bytes / sizeof( idVec4 ) ) + ( block % 2 ) * PREVIOUS_ROW + joint * 3];
			rows[0].Set( 1.0f, 0.0f, 0.0f, ( block % 2 == 1 && joint == JOINTS - 1 ) ? -0.25f : 0.0f );
			rows[1].Set( 0.0f, 1.0f, 0.0f, 0.0f );
			rows[2].Set( 0.0f, 0.0f, 1.0f, 0.0f );
		}
	}
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.verts ) ),
		quads.verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.indexes ) ),
		quads.indexes.data() );
	const bufferHandle_t jointBuffer = fixture.buffers.Create( bufferType_t::JOINT, bufferUsage_t::FRAME, 2 * LAYOUT.bytes, joints.data() );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && jointBuffer != bufferHandle_t::NONE, "the buffers" ) ) {
		return;
	}
	// as idD3D12Context::SkinVertices
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12Skinning skinning( gpu.device, computeRoot, fixture.passes, gpu.graveyard, gpu.barriers, gpu.srvPool, fixture.buffers );
	const int numVerts = static_cast<int>( quads.verts.size() );
	const std::array<skinJob_t, 2> jobs = { skinJob_t{ vertexBuffer, 0, numVerts, jointBuffer, 0, PREVIOUS_ROW },
		skinJob_t{ vertexBuffer, 0, numVerts, jointBuffer, LAYOUT.bytes, 0 } };
	fixture.recorder.EndPass();
	const bool skinned = skinning.Begin( graph, jobs, nullptr );
	fixture.recorder.Invalidate();
	fixture.recorder.SetSkinning( &skinning );
	if ( !Check( skinned && skinning.NumVerts() == 2 * numVerts && skinning.Find( vertexBuffer, 0, jointBuffer, LAYOUT.bytes ) == static_cast<uint32>( numVerts ),
			 "both blocks skinned, the second after the first" ) ) {
		fixture.recorder.SetSkinning( nullptr );
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 3; row++ ) {
		parms[RENDERPARM_MODELMATRIX_X + row][row] = 1.0f;
	}
	parms[RENDERPARM_GBUFFER].Set( 1.0f, 1.0f, SIZE * 0.5f, SIZE * 0.5f );
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.jointBuffer = jointBuffer;
	dc.numJoints = JOINTS;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_SKINNED_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	// stripe 0 from block 0, stripe 1 from block 1
	const auto draw = [&]( int stripe, programHandle_t program, uint64 stateBits, int block ) {
		latch.program = program;
		latch.stateBits = stateBits;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_SKINNED_VERT;
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		dc.jointOffset = block * LAYOUT.bytes;
		fixture.recorder.Draw( latch, key, dc );
	};

	for ( const std::array<float, 2> & jitter : { std::array<float, 2>{ 0.0f, 0.0f }, R_TaaJitter( 2, 8 ) } ) {
		const std::array<float, 2> clip = R_TaaJitterClip( jitter, SIZE, SIZE );
		idRenderMatrix jittered;
		idRenderMatrix::Jitter( renderMatrix_identity, clip[0], clip[1], jittered );
		for ( int row = 0; row < 4; row++ ) {
			parms[RENDERPARM_MVPMATRIX_X + row].Set( jittered[row][0], jittered[row][1], jittered[row][2], jittered[row][3] );
			parms[RENDERPARM_PREVMVPMATRIX_X + row] = parms[RENDERPARM_MVPMATRIX_X + row];
		}
		fixture.recorder.SetHdr( true, 1.0f );
		clearDesc_t clear = {};
		clear.rect = latch.viewport;
		clear.color = clear.depth = clear.stencil = true;
		clear.colorWriteMask = 0xF;
		renderLatch_t clearLatch = latch;
		clearLatch.stateBits = 0;
		fixture.recorder.Clear( clearLatch, clear );
		draw( 0, depth, GLS_DEFAULT, 0 );
		draw( 1, depth, GLS_DEFAULT, 1 );
		if ( !BeginTestGBuffer( gpu, fixture ) ) {
			fixture.recorder.SetSkinning( nullptr );
			return;
		}
		draw( 0, gbuffer, GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL, 0 );
		draw( 1, gbuffer, GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL, 1 );
		draw( 2, gbuffer, GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL, 2 );
		fixture.recorder.EndScenePass();
		const d3d12DrawStats_t stats = fixture.recorder.TakeStats();
		Check( stats.draws == 4 && stats.skipped == 1 && stats.unskinned == 1, va( "%d draws, %d skipped, %d unskinned: not 4, 1, 1", stats.draws, stats.skipped, stats.unskinned ) );

		const gbufferTexels_t texels = ReadGBuffer( gpu, fixture );
		if ( Check( texels.motion.size() == static_cast<size_t>( SIZE ) * SIZE && texels.normal.size() == texels.motion.size(), "the G-buffer is read" ) ) {
			const std::array<idVec2, 2> expected = { idVec2( 8.0f, 0.0f ), idVec2( 0.0f, 0.0f ) };
			for ( int stripe = 0; stripe < 2; stripe++ ) {
				int uncovered = 0;
				int wrong = 0;
				for ( int row = 0; row < SIZE; row++ ) {
					for ( int column = stripe * STRIPE; column < ( stripe + 1 ) * STRIPE; column++ ) {
						const size_t at = static_cast<size_t>( row ) * SIZE + column;
						uncovered += ( texels.normal[at] == 0 ) ? 1 : 0;
						wrong += ( stripe == 1 ? texels.motion[at] == 0 : HalfPair( texels.motion[at] ).Compare( expected[stripe], 1e-2f ) ) ? 0 : 1;
					}
				}
				const size_t first = static_cast<size_t>( stripe ) * STRIPE;
				Check( uncovered == 0, va( "jitter %g %g, stripe %d: %d texels failed depth-equal against depth", jitter[0], jitter[1], stripe, uncovered ) );
				Check( wrong == 0, va( "jitter %g %g, stripe %d: %d motions wrong (%s, not %s)", jitter[0], jitter[1], stripe, wrong, HalfPair( texels.motion[first] ).ToString( 3 ), expected[stripe].ToString( 3 ) ) );
			}
		}
		fixture.recorder.SetHdr( false, 1.0f );
		fixture.recorder.EndPass();
	}
	fixture.recorder.SetSkinning( nullptr );
	gpu.WaitIdle();
	skinning.End();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	fixture.buffers.Destroy( jointBuffer );
	CheckNoLayerErrors( gpu );
}

/*
================================================================================================

the GPU scene (R15)

================================================================================================
*/

// First fit, merging of the neighbours on both sides, and growth that takes a free range at the end along.
void Test_GpuSceneRanges() {
	idGpuSceneRanges ranges;
	Check( ranges.Allocate( 10 ) == 0 && ranges.Capacity() == 1024, "the first range at 0, the capacity 1024" );
	Check( ranges.Allocate( 20 ) == 10, "the next after it" );
	Check( ranges.Allocate( 30 ) == 30, "and the next" );
	ranges.Free( 10, 20 );
	Check( ranges.Allocate( 15 ) == 10, "first fit takes the hole" );
	Check( ranges.Allocate( 6 ) == 60, "6 does not fit the 5 left of the hole" );
	Check( ranges.Allocate( 5 ) == 25, "5 fills it" );
	ranges.Free( 0, 10 );
	ranges.Free( 25, 5 );
	ranges.Free( 10, 15 );
	Check( ranges.NumFreeRanges() == 2, va( "0..30 merged into one free range before the end: %d ranges", ranges.NumFreeRanges() ) );
	Check( ranges.Allocate( 30 ) == 0, "the merged range" );
	Check( ranges.Used() == 66, va( "66 used, not %d", ranges.Used() ) );
	const int big = ranges.Allocate( 2000 );
	Check( big == 66 && ranges.Capacity() == 2066, va( "growth takes the free end along: at %d, capacity %d", big, ranges.Capacity() ) );
	ranges.Free( 0, 66 );
	ranges.Free( 66, 2000 );
	Check( ranges.Used() == 0 && ranges.NumFreeRanges() == 1, "all free: one range" );
	ranges.Clear();
	Check( ranges.Capacity() == 0 && ranges.Allocate( 1 ) == 0, "Clear starts over" );
}

// A slot's records are ordered by group, the side and then MF_NOSELFSHADOW, each group an instance of its own: its
// skinned vertices count from 0, its BLAS key is of its own records and its mask says whose shadow rays meet it.
void Test_GpuSceneSides() {
	constexpr uint32 TWO_SIDED = gpuSceneGeometry_t::GEO_TWO_SIDED;
	constexpr uint32 SKINNED = gpuSceneGeometry_t::GEO_SKINNED;
	constexpr uint32 OPAQUE_BIT = gpuSceneGeometry_t::GEO_OPAQUE;
	constexpr uint32 LOCAL = gpuSceneGeometry_t::GEO_NO_SELF_SHADOW;
	struct surface_t {
		uint32 flags;
		uint32 numVerts;
	};
	const std::array<surface_t, 8> surfaces = { { { SKINNED, 10 }, { SKINNED | TWO_SIDED, 7 }, { SKINNED | LOCAL, 3 }, { SKINNED, 5 },
		{ TWO_SIDED | OPAQUE_BIT, 100 }, { OPAQUE_BIT, 40 }, { SKINNED | TWO_SIDED | LOCAL, 9 }, { SKINNED | LOCAL, 6 } } };
	std::array<gpuSceneWrite_t, 8> writes;
	memset( writes.data(), 0, sizeof( writes ) );
	for ( size_t i = 0; i < writes.size(); i++ ) {
		writes[i].record.vertexOffset = static_cast<uint32>( i * 1000 );
		writes[i].record.numIndexes = 6;
		writes[i].record.numVerts = surfaces[i].numVerts;
		writes[i].record.flags = surfaces[i].flags;
		writes[i].record.skinnedOffset = 0xdead;
	}
	const gpuSceneGroups_t groups = GpuScene_OrderByGroup( writes );
	Check( groups.count[0] == 3 && groups.count[1] == 2 && groups.count[2] == 2 && groups.count[3] == 1,
		va( "3 one-sided, 2 of them local besides, 2 two-sided, 1 local: %d, %d, %d, %d", groups.count[0], groups.count[1], groups.count[2], groups.count[3] ) );
	Check( groups.skinnedVerts[0] == 15 && groups.skinnedVerts[1] == 9 && groups.skinnedVerts[2] == 7 && groups.skinnedVerts[3] == 9,
		va( "their skinned vertices 15, 9, 7, 9: %d, %d, %d, %d", groups.skinnedVerts[0], groups.skinnedVerts[1], groups.skinnedVerts[2], groups.skinnedVerts[3] ) );
	// surfaces 0, 3, 5, then 2, 7, then 1, 4, then 6: each group keeps its order
	const std::array<uint32, 8> order = { 0, 3000, 5000, 2000, 7000, 1000, 4000, 6000 };
	const std::array<uint32, 8> offsets = { 0, 10, 15, 0, 3, 0, 7, 0 };
	const std::array<int, 8> group = { 0, 0, 0, 1, 1, 2, 2, 3 };
	for ( size_t i = 0; i < writes.size(); i++ ) {
		const gpuSceneGeometry_t & record = writes[i].record;
		Check( record.vertexOffset == order[i] && record.skinnedOffset == offsets[i] * SKINNED_VERT_BYTES && GpuScene_Group( record.flags ) == group[i],
			va( "record %d: surface %u at skinned vertex %u of group %d", static_cast<int>( i ), record.vertexOffset / 1000,
				record.skinnedOffset / static_cast<uint32>( SKINNED_VERT_BYTES ), GpuScene_Group( record.flags ) ) );
	}

	const std::span<const gpuSceneWrite_t> all( writes );
	const std::array<uint64, 4> keys = { GpuScene_BlasKey( all.first( 3 ) ), GpuScene_BlasKey( all.subspan( 3, 2 ) ), GpuScene_BlasKey( all.subspan( 5, 2 ) ),
		GpuScene_BlasKey( all.subspan( 7 ) ) };
	bool distinct = GpuScene_BlasKey( {} ) != 0;
	for ( size_t i = 0; i < keys.size(); i++ ) {
		distinct &= ( keys[i] & 1 ) != 0;
		for ( size_t k = i + 1; k < keys.size(); k++ ) {
			distinct &= keys[i] != keys[k];
		}
	}
	Check( distinct, "a key per group, none 0" );
	std::array<gpuSceneWrite_t, 2> other = { writes[5], writes[6] };
	other[0].record.material = 77;
	other[0].record.flags ^= TWO_SIDED | LOCAL; // how an instance culls and whose rays meet it is not the BLAS's
	Check( GpuScene_BlasKey( std::span<const gpuSceneWrite_t>( other ).first( 1 ) ) == GpuScene_BlasKey( all.subspan( 5, 1 ) ), "the key is of the geometry alone" );
	other[0].record.flags ^= OPAQUE_BIT;
	Check( GpuScene_BlasKey( std::span<const gpuSceneWrite_t>( other ).first( 1 ) ) != GpuScene_BlasKey( all.subspan( 5, 1 ) ), "and of what the BLAS holds opaque" );
	other[1].record.indexOffset += 2;
	Check( GpuScene_BlasKey( std::span<const gpuSceneWrite_t>( other ).subspan( 1 ) ) != GpuScene_BlasKey( all.subspan( 6, 1 ) ), "other indexes, another key" );

	// nothing two-sided or local: one instance, the order as it was
	const gpuSceneGroups_t plain = GpuScene_OrderByGroup( std::span( writes ).first( 3 ) );
	Check( plain.count[0] == 3 && plain.count[1] == 0 && plain.count[2] == 0 && plain.count[3] == 0 && plain.skinnedVerts[0] == 15
			&& writes[0].record.vertexOffset == 0 && writes[1].record.vertexOffset == 3000 && writes[2].record.vertexOffset == 5000,
		"a slot of one group" );

	// what only casts (a hull) comes after what is drawn, in groups of its own by side and MF_NOSELFSHADOW
	constexpr uint32 HULL = gpuSceneGeometry_t::GEO_SHADOW_ONLY;
	const std::array<uint32, 4> castingFlags = { HULL | OPAQUE_BIT | LOCAL, OPAQUE_BIT, HULL | OPAQUE_BIT, OPAQUE_BIT | TWO_SIDED };
	std::array<gpuSceneWrite_t, 4> casting;
	memset( casting.data(), 0, sizeof( casting ) );
	for ( size_t i = 0; i < casting.size(); i++ ) {
		casting[i].record.vertexOffset = static_cast<uint32>( i * 1000 );
		casting[i].record.numIndexes = 6;
		casting[i].record.numVerts = 4;
		casting[i].record.flags = castingFlags[i];
	}
	const gpuSceneGroups_t hulls = GpuScene_OrderByGroup( casting );
	Check( hulls.count[0] == 1 && hulls.count[2] == 1 && hulls.count[4] == 1 && hulls.count[5] == 1 && hulls.count[1] + hulls.count[3] + hulls.count[6] + hulls.count[7] == 0, va( "a drawn one-sided, a drawn two-sided, a hull and a local hull: %d, %d, %d, %d", hulls.count[0], hulls.count[2], hulls.count[4], hulls.count[5] ) );
	Check( casting[0].record.vertexOffset == 1000 && casting[1].record.vertexOffset == 3000 && casting[2].record.vertexOffset == 2000
			&& casting[3].record.vertexOffset == 0,
		"the hulls last, the local one after the other" );
	std::array<gpuSceneWrite_t, 1> drawn = { casting[2] };
	drawn[0].record.flags ^= HULL;
	Check( GpuScene_BlasKey( drawn ) == GpuScene_BlasKey( std::span<const gpuSceneWrite_t>( casting ).subspan( 2, 1 ) ), "a hull's BLAS is its geometry's" );

	// every drawn group is seen; a local one's shadow does not fall on local surfaces, a noShadow entity's on none
	constexpr uint32 VISIBLE = gpuSceneInstance_t::MASK_VISIBLE;
	constexpr uint32 SHADOW = gpuSceneInstance_t::MASK_SHADOW;
	constexpr uint32 GLOBAL = gpuSceneInstance_t::MASK_SHADOW_GLOBAL;
	Check( GpuScene_InstanceMask( 0, true, true ) == ( VISIBLE | SHADOW | GLOBAL ) && GpuScene_InstanceMask( 2, true, true ) == ( VISIBLE | SHADOW | GLOBAL ),
		"a caster that is not local meets every shadow ray" );
	Check( GpuScene_InstanceMask( 1, true, true ) == ( VISIBLE | SHADOW ) && GpuScene_InstanceMask( 3, true, true ) == ( VISIBLE | SHADOW ),
		"a local caster not the shadow rays of local surfaces" );
	Check( GpuScene_InstanceMask( 0, false, true ) == VISIBLE && GpuScene_InstanceMask( 3, false, true ) == VISIBLE, "a noShadow entity no shadow ray" );
	// what only casts meets shadow rays alone, and so does all of an entity the view does not draw (the player's body)
	Check( GpuScene_InstanceMask( 4, true, true ) == ( SHADOW | GLOBAL ) && GpuScene_InstanceMask( 6, true, true ) == ( SHADOW | GLOBAL )
			&& GpuScene_InstanceMask( 5, true, true ) == SHADOW && GpuScene_InstanceMask( 7, true, true ) == SHADOW,
		"a hull no ray but a shadow ray" );
	Check( GpuScene_InstanceMask( 0, true, false ) == ( SHADOW | GLOBAL ) && GpuScene_InstanceMask( 1, true, false ) == SHADOW
			&& GpuScene_InstanceMask( 4, true, false ) == ( SHADOW | GLOBAL ),
		"an entity the view does not draw casts" );
	Check( GpuScene_InstanceMask( 4, false, true ) == 0 && GpuScene_InstanceMask( 0, false, false ) == 0 && GpuScene_InstanceMask( 7, false, false ) == 0,
		"what neither is seen nor casts is no instance" );
}

// A portal sky's or a far camera's casters join the frame's update under the aux masks, which no ray of the main
// view takes; an entity both views hold stays one instance.
void Test_GpuSceneAuxMerge() {
	constexpr uint32 VISIBLE = gpuSceneInstance_t::MASK_VISIBLE;
	constexpr uint32 SHADOW = gpuSceneInstance_t::MASK_SHADOW;
	constexpr uint32 GLOBAL = gpuSceneInstance_t::MASK_SHADOW_GLOBAL;
	constexpr uint32 AUX = gpuSceneInstance_t::MASK_AUX_SHADOW;
	constexpr uint32 AUX_GLOBAL = gpuSceneInstance_t::MASK_AUX_SHADOW_GLOBAL;
	constexpr uint32 DRAWN = gpuSceneInstance_t::INST_DRAWN;
	const auto instance = []( uint32 firstGeometry, uint32 mask, uint32 flags ) {
		gpuSceneInstance_t made = {};
		made.firstGeometry = firstGeometry;
		made.numGeometries = 1;
		made.mask = mask;
		made.flags = flags;
		return made;
	};
	Check( ( ( VISIBLE | SHADOW | GLOBAL ) & ( AUX | AUX_GLOBAL ) ) == 0 && ( AUX | AUX_GLOBAL ) <= 0xFF, "the aux bits are bits of their own in the TLAS's 8" );

	idList<gpuSceneInstance_t> frame;
	frame.Append( instance( 0, VISIBLE | SHADOW | GLOBAL, DRAWN ) ); // both views hold it
	frame.Append( instance( 10, 0, DRAWN ) );						 // the weapon
	const std::array<gpuSceneInstance_t, 4> sky = {
		instance( 0, SHADOW | GLOBAL, DRAWN ),
		instance( 20, VISIBLE | SHADOW, DRAWN | gpuSceneInstance_t::INST_LOCAL ),
		instance( 30, VISIBLE | SHADOW | GLOBAL, DRAWN ),
		instance( 40, VISIBLE, DRAWN ), // casts nothing
	};
	Check( GpuScene_MergeAux( frame, sky ) == 3 && frame.Num() == 4, va( "three changed, two joined: %d instances", frame.Num() ) );
	Check( frame[0].mask == ( VISIBLE | SHADOW | GLOBAL | AUX | AUX_GLOBAL ) && frame[0].flags == DRAWN, "one both hold takes the aux bits and stays drawn" );
	Check( frame[1].mask == 0, "the weapon keeps no mask" );
	Check( frame[2].firstGeometry == 20 && frame[2].mask == AUX && frame[2].flags == gpuSceneInstance_t::INST_LOCAL,
		"a local caster of the sky's meets its local rays only, and the frame does not draw it" );
	Check( frame[3].firstGeometry == 30 && frame[3].mask == ( AUX | AUX_GLOBAL ) && frame[3].flags == 0, "a caster of the sky's meets its rays only" );
	Check( GpuScene_MergeAux( frame, sky ) == 0 && frame.Num() == 4, "a second merge of the same view changes nothing" );
}

// A view of the frame's world after its main one traces hard shadows where that one traces; a view after the main
// one (R13) has none.
void Test_GpuSceneShadowSettings() {
	rtShadowSettings_t shadow;
	Check( !shadow.Traced(), "by default a view traces nothing" );
	shadow.enabled = true;
	rtShadowSettings_t sub = shadow;
	sub.TraceHard();
	Check( !sub.enabled && sub.hard && sub.Traced(), "a mirror traces hard shadows" );
	sub.TraceHard();
	Check( !sub.enabled && sub.hard, "and so does a mirror in it" );
	sub.Untraced();
	Check( !sub.Traced(), "a view after the main one has no shadows" );
	rtShadowSettings_t untraced;
	untraced.TraceHard();
	Check( !untraced.Traced(), "a subview of a view that traces nothing traces nothing" );
	rtShadowSettings_t cleared;
	memset( &cleared, 0, sizeof( cleared ) );
	Check( !cleared.Traced(), "a cleared view (a GUI's) asks for nothing" );

	// the frame's main view as the front end marks it (R13): not a second view of a world, none after a GUI view that drew
	rtMainViewForecast_t forecast;
	const int worldA = 0, worldB = 0; // two worlds, by address
	Check( forecast.MayBeMain( 0, &worldA ), "the first view of a frame may be the main one" );
	forecast.AddView( 0, false, true, &worldA );
	Check( !forecast.MayBeMain( 0, &worldA ), "not a second view of its world: the wipe's second Draw" );
	Check( forecast.MayBeMain( 0, &worldB ), "another world's may" );
	forecast.AddView( 0, false, true, nullptr );
	forecast.AddView( 0, true, false, nullptr );
	Check( forecast.MayBeMain( 0, &worldB ), "a marked view, a subview and a GUI view that draws nothing end nothing" );
	forecast.AddView( 0, true, true, nullptr );
	Check( !forecast.MayBeMain( 0, &worldB ), "none after a GUI view that drew" );
	forecast.BeginFrame();
	Check( forecast.MayBeMain( 0, &worldA ), "the next frame starts anew" );
	forecast.AddView( 0, false, false, &worldA );
	Check( forecast.MayBeMain( 0, &worldA ), "a view that draws nothing is no main view: the next of its world may be" );
	// stereo: the left eye's view and HUD, then the right eye's
	forecast.BeginFrame();
	forecast.AddView( -1, false, true, &worldA );
	Check( !forecast.MayBeMain( -1, &worldA ) && forecast.MayBeMain( 1, &worldA ), "each eye has its own main view" );
	forecast.AddView( 0, true, true, nullptr );
	Check( !forecast.MayBeMain( -1, &worldB ) && forecast.MayBeMain( 1, &worldA ), "a GUI view among the left eye's views ends the left eye's only" );
	forecast.AddView( 1, false, true, &worldA );
	forecast.AddView( 0, true, true, nullptr );
	Check( !forecast.MayBeMain( 1, &worldB ), "and the right eye's after its own" );
	forecast.BeginFrame();
	forecast.AddView( 1, true, true, nullptr );
	Check( forecast.MayBeMain( -1, &worldA ) && !forecast.MayBeMain( 1, &worldA ), "a GUI view of one eye" );
}

// The lights an update holds: not the one whose own area the view is not connected to. A light's emitter is its
// light_size, else 2 % of its reach within 2 .. 10 units, times r_rtLightSize.
void Test_GpuSceneLights() {
	const bool connected[3] = { true, false, true };
	Check( GpuScene_LightReaches( 0, connected ) && GpuScene_LightReaches( 2, connected ), "a light of a connected area" );
	Check( !GpuScene_LightReaches( 1, connected ), "a light behind a closed door" );
	Check( GpuScene_LightReaches( -1, connected ), "a light whose centre lies in no area" );
	Check( GpuScene_LightReaches( 1, nullptr ), "a view without areas" );

	Check( GpuScene_EmitterRadius( 0.0f, 300.0f, 1.0f ) == 6.0f, "2 % of the reach" );
	Check( GpuScene_EmitterRadius( 0.0f, 50.0f, 1.0f ) == 2.0f && GpuScene_EmitterRadius( 0.0f, 2000.0f, 1.0f ) == 10.0f, "kept within 2 .. 10 units" );
	Check( GpuScene_EmitterRadius( 32.0f, 300.0f, 1.0f ) == 32.0f && GpuScene_EmitterRadius( 0.125f, 300.0f, 1.0f ) == 0.125f, "a light_size is taken as it is" );
	Check( GpuScene_EmitterRadius( 0.0f, 300.0f, 0.0f ) == 0.0f && GpuScene_EmitterRadius( 32.0f, 300.0f, 0.5f ) == 16.0f, "the scale: 0 makes points" );
}

// A refused delta asks for a full update once; the deltas the front end gathered before it saw that are refused
// without asking again, a refused full update asks again.
void Test_GpuSceneRecovery() {
	gpuSceneRecovery_t recovery;
	Check( !recovery.Asks( 7, true, true ) && !recovery.Asks( 7, false, true ), "applied updates ask for nothing" );
	Check( recovery.Asks( 7, false, false ), "the first refused delta asks" );
	Check( !recovery.Asks( 7, false, false ) && !recovery.Asks( 7, false, false ), "the deltas gathered before the full one do not" );
	Check( !recovery.Asks( 7, true, true ) && recovery.awaiting == 0, "the full update ends the wait" );
	Check( recovery.Asks( 7, false, false ), "a later refusal asks again" );
	Check( recovery.Asks( 7, true, false ), "a refused full update asks again" );
	Check( recovery.Asks( 8, false, false ) && recovery.awaiting == 8, "another scene's refusal is its own" );
	Check( !recovery.Asks( 7, true, true ) && recovery.awaiting == 8, "which another scene's full update does not end" );
}

// What a full update could not build keeps the frames from tracing for LIMIT gathers at most, and the first one past
// that says so once; a later full update starts again.
void Test_GpuSceneSettle() {
	using state_t = gpuSceneSettle_t::state_t;
	gpuSceneSettle_t settle;
	Check( settle.After( 10, true, 0 ) == state_t::TRACES && settle.After( 11, false, 0 ) == state_t::TRACES, "nothing lacking traces" );
	Check( settle.After( 20, true, 2 ) == state_t::WAITS && settle.After( 21, false, 1 ) == state_t::WAITS, "what the full update lacks waits" );
	Check( settle.After( 22, false, 0 ) == state_t::TRACES, "until it is built" );
	Check( settle.After( 30, true, 1 ) == state_t::WAITS && settle.After( 30 + gpuSceneSettle_t::LIMIT - 1, false, 1 ) == state_t::WAITS,
		"for LIMIT gathers" );
	Check( settle.After( 30 + gpuSceneSettle_t::LIMIT + 1, false, 1 ) == state_t::GIVES_UP, "the first past them gives up" );
	Check( settle.After( 30 + gpuSceneSettle_t::LIMIT + 2, false, 1 ) == state_t::TRACES, "once" );
	Check( settle.After( 0xFFFFFFF0u, true, 1 ) == state_t::WAITS && settle.After( 4, false, 1 ) == state_t::WAITS, "a new full update, across the wrap" );
	Check( settle.After( gpuSceneSettle_t::LIMIT - 16, false, 1 ) == state_t::GIVES_UP, "gives up again" ); // 0xFFFFFFF0 + LIMIT
}

// The joint block of the G-buffer's motion: the previous joints right after the drawn ones, which R26's skinning
// reads by their row.
void Test_JointMotionLayout() {
	constexpr int maxJoints = 256; // a vertex names its joints in bytes
	int wrong = 0;
	for ( const int alignment : { 16, 64, 256 } ) {
		for ( int joints = 1; joints <= maxJoints; joints++ ) {
			const jointMotionLayout_t layout = R_JointMotionLayout( joints, alignment );
			wrong += ( layout.jointBytes == joints * static_cast<int>( sizeof( idJointMat ) ) && layout.bytes >= layout.jointBytes * 2
						 && layout.bytes % alignment == 0 && layout.bytes - layout.jointBytes * 2 < alignment
						 && layout.motionRow * static_cast<int>( sizeof( idVec4 ) ) == layout.jointBytes )
				? 0
				: 1;
		}
	}
	Check( wrong == 0, va( "%d layouts are not two copies and the alignment's padding", wrong ) );
}

// A geometry record of a test with a material record of its own, at the geometry's index.
struct gpuSceneTestWrite_t {
	int index;
	gpuSceneGeometry_t record;
	gpuSceneMaterial_t material;
	textureHandle_t textures[GPU_SCENE_IMAGES];
};

// A test frame's writes as an update sends them: the geometries and the materials apart, both in index order.
struct gpuSceneTestWrites_t {
	std::vector<gpuSceneWrite_t> geometries;
	std::vector<gpuSceneMaterialWrite_t> materials;

	void Into( gpuSceneFrame_t & frame, std::span<const gpuSceneTestWrite_t> writes ) {
		geometries.clear();
		materials.clear();
		for ( const gpuSceneTestWrite_t & write : writes ) {
			gpuSceneWrite_t & geometry = geometries.emplace_back();
			geometry.index = write.index;
			geometry.record = write.record;
			geometry.record.material = static_cast<uint32>( write.index );
			gpuSceneMaterialWrite_t & material = materials.emplace_back();
			memset( &material, 0, sizeof( material ) );
			material.index = write.index;
			material.record = write.material;
			memcpy( material.textures, write.textures, sizeof( material.textures ) );
		}
		frame.writes = geometries.data();
		frame.numWrites = static_cast<int>( geometries.size() );
		frame.materialWrites = materials.data();
		frame.numMaterialWrites = static_cast<int>( materials.size() );
		frame.numMaterials = frame.numMaterialWrites;
	}
};

struct gpuSceneTestFrame_t {
	std::vector<gpuSceneTestWrite_t> writes;
	gpuSceneTestWrites_t sent;
	std::vector<gpuSceneInstance_t> instances;
	gpuSceneFrame_t frame = {};

	// One gather a frame: its writes follow the update before. It does not trace, as a view without ray tracing.
	gpuSceneTestFrame_t( uint32 sceneId, uint32 sequence, bool full, int capacity ) {
		frame.sceneId = sceneId;
		frame.sequence = sequence;
		frame.base = sequence - 1;
		frame.full = full;
		frame.staticGeneration = 1;
		frame.geometryCapacity = capacity;
		frame.materialCapacity = capacity;
	}
	// A record whose bytes say its index and this frame's sequence.
	void Write( int index, textureHandle_t diffuse, textureHandle_t bump ) {
		gpuSceneTestWrite_t & write = writes.emplace_back();
		memset( &write, 0, sizeof( write ) );
		write.index = index;
		write.record.vertexOffset = static_cast<uint32>( index * 32 );
		write.record.numIndexes = frame.sequence;
		write.record.flags = gpuSceneGeometry_t::GEO_OPAQUE;
		write.material.spectrum = static_cast<int32>( frame.sequence );
		write.material.colors[0].Set( static_cast<float>( index ), 0.5f, 0.25f, 1.0f );
		write.textures[static_cast<int>( gpuSceneTexture_t::DIFFUSE )] = diffuse;
		write.textures[static_cast<int>( gpuSceneTexture_t::BUMP )] = bump;
	}
	// An instance whose every field says its number.
	void Instance( int number ) {
		gpuSceneInstance_t & instance = instances.emplace_back();
		memset( &instance, 0, sizeof( instance ) );
		const float base = static_cast<float>( number * 100 );
		for ( int i = 0; i < 12; i++ ) {
			instance.transform[i / 4][i % 4] = base + static_cast<float>( i );
			instance.previous[i / 4][i % 4] = base + 20.0f + static_cast<float>( i );
		}
		for ( int i = 0; i < 3; i++ ) {
			instance.boundsMin[i] = base + 40.0f + static_cast<float>( i );
			instance.boundsMax[i] = base + 50.0f + static_cast<float>( i );
		}
		instance.flags = gpuSceneInstance_t::INST_DRAWN | ( ( number & 1 ) != 0 ? gpuSceneInstance_t::INST_DEPTH_HACK : gpuSceneInstance_t::INST_TWO_SIDED );
		instance.depthHack = base + 60.0f;
		instance.firstGeometry = static_cast<uint32>( number * 3 );
		instance.numGeometries = static_cast<uint32>( number + 1 );
		instance.mask = ( number & 1 ) != 0 ? 0 : gpuSceneInstance_t::MASK_VISIBLE;
	}
	gpuSceneUpdate_t Update() {
		sent.Into( frame, writes );
		if ( instances.empty() ) {
			gpuSceneInstance_t & instance = instances.emplace_back();
			memset( &instance, 0, sizeof( instance ) );
			instance.numGeometries = 1;
		}
		frame.instances = instances.data();
		frame.numInstances = static_cast<int>( instances.size() );
		return { &frame, bufferHandle_t::NONE, bufferHandle_t::NONE };
	}
};

// Writes in runs, a geometry's material with the views of SAMPLED textures and their samplers (the fallbacks for the
// rest), growth by a GPU copy, the instance table, the same update again as a no-op, a frame's later gather, and the
// refusals of R15: a gap, an older update, another scene, a destroyed texture a held record views; a full one recovers.
void GpuScene( idTestGpu & gpu ) {
	constexpr int DIFFUSE = static_cast<int>( gpuSceneTexture_t::DIFFUSE );
	constexpr int BUMP = static_cast<int>( gpuSceneTexture_t::BUMP );
	constexpr samplerDesc_t LINEAR_REPEAT = { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::REPEAT, 1.0f, 0.0f };
	const textureHandle_t sampled = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test scene a" );
	const textureHandle_t doomed = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, LINEAR_REPEAT, "test scene b" );
	const textureHandle_t copy = gpu.textures.Create( Opts( FMT_RGBA8, 4, 4, 1 ), textureRole_t::COLOR_COPY, POINT_CLAMP, "test scene copy" );
	const uint32 sampledView = gpu.textures.SampledView( sampled, textureKind_t::TEX_2D ).index;
	const uint32 doomedView = gpu.textures.SampledView( doomed, textureKind_t::TEX_2D ).index;
	const uint32 fallback = gpu.textures.Fallback( textureKind_t::TEX_2D ).index;
	// a record's sampler is its texture's, by the view it holds
	const uint32 sampledSlot = gpu.textures.Find( sampled )->samplerSlot;
	const uint32 doomedSlot = gpu.textures.Find( doomed )->samplerSlot;
	const uint32 fallbackSlot = gpu.samplers.FallbackSlot();
	Check( sampledSlot != doomedSlot && sampledSlot != fallbackSlot && doomedSlot != fallbackSlot, "a sampler slot per texture, none the fallback's" );
	const auto slotOf = [&]( uint32 view ) {
		return ( view == sampledView ) ? sampledSlot : ( ( view == doomedView ) ? doomedSlot : fallbackSlot );
	};

	idD3D12GpuScene scene( gpu.device, gpu, gpu.graveyard, gpu.srvPool, gpu.barriers, gpu.uploader, gpu.textures, gpu.samplers );
	// a record of a table as the GPU holds it; zeroes when it cannot be read
	const auto read = [&]( auto & record, ID3D12Resource * buffer, d3d12ResourceState_t & state, int index ) {
		memset( &record, 0, sizeof( record ) );
		if ( buffer != nullptr ) {
			const std::vector<byte> bytes = gpu.Read( *buffer, &state, static_cast<uint64>( index ) * sizeof( record ), sizeof( record ) );
			if ( bytes.size() == sizeof( record ) ) {
				memcpy( &record, bytes.data(), sizeof( record ) );
			}
		}
	};
	auto matches = [&]( int index, uint32 sequence, uint32 diffuseView, uint32 bumpView ) {
		gpuSceneGeometry_t record;
		read( record, scene.Buffer(), scene.BufferState(), index );
		const bool geometry = record.vertexOffset == static_cast<uint32>( index * 32 ) && record.numIndexes == sequence
			&& record.material == static_cast<uint32>( index ) && memcmp( &record, &scene.Geometries()[static_cast<size_t>( index )], sizeof( record ) ) == 0;
		Check( geometry, va( "record %d: offset %u, sequence %u, material %u", index, record.vertexOffset, record.numIndexes, record.material ) );
		idD3D12GpuScene::table_t & table = scene.MaterialTable();
		gpuSceneMaterial_t material;
		read( material, table.buffer.Get(), table.state, index );
		bool ok = material.spectrum == static_cast<int32>( sequence ) && material.colors[0].x == static_cast<float>( index )
			&& static_cast<size_t>( index ) < scene.Materials().size() && memcmp( &material, &scene.Materials()[static_cast<size_t>( index )], sizeof( material ) ) == 0;
		// every image has a view and a sampler: the fallbacks where the material has none
		for ( int t = 0; t < GPU_SCENE_IMAGES; t++ ) {
			const uint32 view = ( t == DIFFUSE ) ? diffuseView : ( ( t == BUMP ) ? bumpView : fallback );
			ok &= material.textures[t] == view && material.samplers[t] == slotOf( view );
		}
		return Check( ok, va( "material %d: sequence %d, views %u %u (want %u %u), samplers %u %u (want %u %u)", index, material.spectrum, material.textures[DIFFUSE], material.textures[BUMP], diffuseView, bumpView, material.samplers[DIFFUSE], material.samplers[BUMP], slotOf( diffuseView ), slotOf( bumpView ) ) );
	};

	gpuSceneTestFrame_t first( 7, 1, true, 4 );
	first.Write( 0, sampled, copy );
	first.Write( 1, doomed, textureHandle_t::NONE );
	first.Write( 3, sampled, sampled );
	Check( scene.Update( first.Update() ) && scene.Valid(), "a full update applies" );
	Check( scene.LastStats().copies == 2 && scene.LastStats().writes == 3, va( "two runs, %d copies", scene.LastStats().copies ) );
	Check( scene.LastStats().materials == 3 && scene.LastStats().bytes == 3 * sizeof( gpuSceneGeometry_t ),
		va( "three materials beside them, %d; the bytes are the geometries', %llu", scene.LastStats().materials, scene.LastStats().bytes ) );
	Check( scene.Instances().size() == 1 && scene.InstanceTable().capacity >= 1, "the frame's instance" );
	Check( !scene.Traces(), "an update of a view that does not trace asks for no structures" );
	matches( 0, 1, sampledView, fallback );
	matches( 1, 1, doomedView, fallback );
	matches( 3, 1, sampledView, sampledView );
	Check( scene.Update( first.Update() ), "the same update again (the second eye) is a no-op" );

	gpuSceneTestFrame_t second( 7, 2, false, 2048 );
	second.frame.trace = true;
	second.Write( 1, sampled, sampled );
	second.Write( 1500, doomed, doomed );
	for ( int i = 0; i < 3; i++ ) {
		second.Instance( i );
	}
	Check( scene.Update( second.Update() ) && scene.Capacity() >= 2048, va( "the next one grows the buffer to %d", scene.Capacity() ) );
	Check( scene.MaterialTable().capacity >= 2048 && scene.LastStats().materials == 2 && scene.LastStats().writes == 2,
		va( "and the materials' to %d, for its 2 (%d)", scene.MaterialTable().capacity, scene.LastStats().materials ) );
	Check( scene.Traces(), "an update of a view that traces" );
	matches( 0, 1, sampledView, fallback );
	matches( 1, 2, sampledView, sampledView );
	matches( 3, 1, sampledView, sampledView );
	matches( 1500, 2, doomedView, doomedView );
	// the instance table: the frame's instances in their order, the one no ray meets among them
	Check( scene.Instances().size() == 3 && scene.InstanceTable().capacity >= 3, "the frame's three instances" );
	for ( int i = 0; i < 3; i++ ) {
		idD3D12GpuScene::table_t & table = scene.InstanceTable();
		gpuSceneInstanceRecord_t got;
		read( got, table.buffer.Get(), table.state, i );
		const gpuSceneInstanceRecord_t want = GpuScene_InstanceRecord( second.instances[static_cast<size_t>( i )] );
		Check( memcmp( &got, &want, sizeof( got ) ) == 0 && want.firstGeometry == static_cast<uint32>( i * 3 ) && want.depthHack == i * 100.0f + 60.0f,
			va( "instance %d on the GPU: first %u, %u geometries, flags %u, depth hack %g, transform %g, previous %g, bounds %g .. %g", i, got.firstGeometry,
				got.numGeometries, got.flags, got.depthHack, got.transform[0][0], got.previous[0][0], got.boundsMin[0], got.boundsMax[0] ) );
	}

	gpuSceneTestFrame_t gap( 7, 4, false, 2048 );
	Check( !scene.Update( gap.Update() ) && !scene.Valid() && scene.Instances().empty(), "a gap is refused and nothing is traced" );
	Check( scene.Refusal() == gpuSceneRefusal_t::GAP, "and says why" );
	Check( !scene.Update( gap.Update() ) && scene.Refusal() == gpuSceneRefusal_t::NOTHING_HELD, "a delta after it: no scene is held" );
	gpuSceneTestFrame_t recover( 7, 5, true, 2048 );
	recover.Write( 2, sampled, sampled );
	Check( scene.Update( recover.Update() ) && scene.Valid(), "a full update recovers" );
	matches( 1500, 2, doomedView, doomedView );
	gpuSceneTestFrame_t other( 8, 6, false, 2048 );
	Check( !scene.Update( other.Update() ) && scene.Refusal() == gpuSceneRefusal_t::OTHER_SCENE, "a delta of another scene is refused" );
	gpuSceneTestFrame_t again( 8, 6, true, 2048 );
	again.Write( 0, sampled, sampled );
	again.Write( 1500, doomed, sampled );
	Check( scene.Update( again.Update() ), "its full one applies" );

	// a frame of three gathers (a portal sky's view, then an eye each): every one holds the frame's writes since 6
	gpuSceneTestFrame_t firstEye( 8, 8, false, 2048 );
	firstEye.frame.base = 6;
	firstEye.Write( 2, sampled, sampled );
	Check( scene.Update( firstEye.Update() ) && scene.Valid(), "the second gather of a frame applies without the first" );
	matches( 2, 8, sampledView, sampledView );
	gpuSceneTestFrame_t secondEye( 8, 9, false, 2048 );
	secondEye.frame.base = 6;
	secondEye.Write( 2, sampled, sampled );
	secondEye.Write( 3, sampled, sampled );
	Check( scene.Update( secondEye.Update() ) && scene.Valid(), "and the third after the second" );
	matches( 2, 9, sampledView, sampledView );
	matches( 3, 9, sampledView, sampledView );
	Check( !scene.Update( firstEye.Update() ) && !scene.Valid() && scene.Refusal() == gpuSceneRefusal_t::GAP, "an update older than the one applied is refused" );
	gpuSceneTestFrame_t afterOlder( 8, 10, true, 2048 );
	afterOlder.Write( 0, sampled, sampled );
	afterOlder.Write( 1500, doomed, sampled );
	Check( scene.Update( afterOlder.Update() ), "the full update after it applies" );

	// only a texture that a held record views ends the scene
	const textureHandle_t unrelated = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test scene c" );
	gpu.textures.Destroy( unrelated );
	gpuSceneTestFrame_t afterUnrelated( 8, 11, false, 2048 );
	Check( scene.Update( afterUnrelated.Update() ) && scene.Valid(), "a destroyed SAMPLED texture that no record views changes nothing" );
	gpu.textures.Destroy( doomed );
	gpuSceneTestFrame_t afterDestroy( 8, 12, false, 2048 );
	Check( !scene.Update( afterDestroy.Update() ) && !scene.Valid() && scene.Refusal() == gpuSceneRefusal_t::TEXTURE_DESTROYED, "one that a record views is refused" );
	gpuSceneTestFrame_t rebuilt( 8, 13, true, 2048 );
	rebuilt.Write( 1500, doomed, sampled );
	Check( scene.Update( rebuilt.Update() ), "the full update after it applies" );
	matches( 1500, 13, fallback, sampledView );

	// a full update forgets what the records it does not write viewed: they are of no live slot
	const textureHandle_t stale = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test scene d" );
	gpuSceneTestFrame_t holds( 8, 14, false, 2048 );
	holds.Write( 5, stale, stale );
	gpuSceneTestFrame_t fresh( 8, 15, true, 2048 );
	fresh.Write( 0, sampled, sampled );
	Check( scene.Update( holds.Update() ) && scene.Update( fresh.Update() ), "a record of a texture, then a full update without it" );
	gpu.textures.Destroy( stale );
	gpuSceneTestFrame_t afterStale( 8, 16, false, 2048 );
	Check( scene.Update( afterStale.Update() ) && scene.Valid(), "its texture destroyed is none of the scene's" );

	gpu.WaitIdle();
	gpu.textures.Destroy( sampled );
	gpu.textures.Destroy( copy );
	CheckNoLayerErrors( gpu );
}

// R21: the table of view entities is written whole every time, grows without keeping what it held and has a view.
void GpuSceneSpaces( idTestGpu & gpu ) {
	idD3D12GpuScene scene( gpu.device, gpu, gpu.graveyard, gpu.srvPool, gpu.barriers, gpu.uploader, gpu.textures, gpu.samplers );
	// spaces whose every float says the write and its place
	const auto make = []( int count, float write ) {
		std::vector<gpuSceneSpace_t> spaces( static_cast<size_t>( count ) );
		for ( int i = 0; i < count; i++ ) {
			gpuSceneSpace_t & space = spaces[static_cast<size_t>( i )];
			memset( &space, 0, sizeof( space ) );
			std::array<float, 40> values;
			for ( int v = 0; v < 40; v++ ) {
				values[static_cast<size_t>( v )] = write + static_cast<float>( i * 100 + v );
			}
			memcpy( &space, values.data(), sizeof( values ) );
			space.flags = ( i & 1 ) != 0 ? gpuSceneSpace_t::SPACE_WEAPON : 0;
		}
		return spaces;
	};
	const auto held = [&]( const std::vector<gpuSceneSpace_t> & spaces, const char * what ) {
		idD3D12GpuScene::table_t & table = scene.SpaceTable();
		if ( !Check( table.buffer != nullptr && table.srv.IsValid() && table.capacity >= static_cast<int>( spaces.size() ), va( "%s: the table and its view", what ) ) ) {
			return;
		}
		const size_t bytes = spaces.size() * sizeof( gpuSceneSpace_t );
		const std::vector<byte> read = gpu.Read( *table.buffer.Get(), &table.state, 0, bytes );
		Check( read.size() == bytes && memcmp( read.data(), spaces.data(), bytes ) == 0, va( "%s: %zu records of %zu bytes on the GPU", what, spaces.size(), sizeof( gpuSceneSpace_t ) ) );
	};
	Check( scene.SpaceTable().buffer == nullptr && scene.SpaceTable().capacity == 0 && !scene.WriteSpaces( {} ), "no table before the first spaces, none for no spaces" );
	const std::vector<gpuSceneSpace_t> first = make( 3, 1000.0f );
	Check( scene.WriteSpaces( first ), "three spaces are written" );
	held( first, "the first write" );
	const int capacity = scene.SpaceTable().capacity;
	const std::vector<gpuSceneSpace_t> fewer = make( 2, 2000.0f );
	Check( scene.WriteSpaces( fewer ) && scene.SpaceTable().capacity == capacity, "fewer keep the table" );
	held( fewer, "the second write" );
	const std::vector<gpuSceneSpace_t> more = make( capacity * 2 + 5, 3000.0f );
	Check( scene.WriteSpaces( more ) && scene.SpaceTable().capacity >= static_cast<int>( more.size() ), va( "more grow it to %d", scene.SpaceTable().capacity ) );
	held( more, "the write that grew it" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	gbuffer_scene (R21) against the passes with parms, under TAA's jitter. Every stripe of 16 columns is drawn twice:
	with parms (depth, then gbuffer or gbuffer_pbr depth-equal, all masked off the scene) and from the tables, once,
	with its depth written:

	  0  material 1 in space 1: a still reflecting surface
	  1  material 1 in space 2, the weapon's, whose previous MVP is a quarter of clip space to the left
	  2  material 3 in space 1: a roughness, a metalness and an occlusion map
	  3  from the tables only, material 4: tested at 0.3 against the alpha of a texel of 128 under one of 255, times 0.5

	Space 0 is zeros: a draw that read it would cover nothing. The id is the third record of a draw from the tables,
	with GBUFFER_ID_NO_REFLECT in the weapon's space, and the flags alone with parms.
*/
void GBufferScene( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPE = SIZE / gbufferQuads_t::STRIPES;
	constexpr int DIFFUSE_MAP = static_cast<int>( gpuSceneTexture_t::DIFFUSE );
	constexpr int BUMP_MAP = static_cast<int>( gpuSceneTexture_t::BUMP );
	constexpr int SPECULAR_MAP = static_cast<int>( gpuSceneTexture_t::SPECULAR );
	constexpr int ALPHA_MAP = static_cast<int>( gpuSceneTexture_t::ALPHA );
	constexpr float GLOSS = 1.2f;
	constexpr float REFERENCE = 0.3f;
	constexpr float ALPHA_SCALE = 0.5f;
	constexpr byte BUMP[4] = { 0, 128, 0, 204 };
	constexpr byte SPECULAR[4] = { 128, 128, 128, 255 };
	constexpr byte DIFFUSE[4] = { 160, 112, 0, 200 };
	constexpr byte ROUGHNESS[4] = { 0, 64, 0, 255 };
	constexpr byte METALNESS[4] = { 0, 128, 0, 255 };
	constexpr byte OCCLUSION[4] = { 0, 128, 0, 255 };
	constexpr byte ALPHA[2][4] = { { 255, 255, 255, 128 }, { 255, 255, 255, 255 } }; // t below a half, then above
	// in gamma, as a record holds them; the parms get them linear (RB_ColorParm)
	const idVec4 diffuseColor( 0.5f, 1.0f, 0.25f, 1.0f );
	const idVec4 specularColor( 1.0f, 0.5f, 0.25f, 1.0f );
	const auto linear = []( const idVec4 & color ) { return idVec4( R_SRGBToLinear( color.x ), R_SRGBToLinear( color.y ), R_SRGBToLinear( color.z ), color.w ); };
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t depth = fixture.Program( "depth" );
	const programHandle_t color = fixture.Program( "color" );
	const programHandle_t plain = fixture.Program( "gbuffer" );
	const programHandle_t pbr = fixture.Program( "gbuffer_pbr" );
	const programHandle_t fromScene = fixture.Program( "gbuffer_scene" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( fromScene );
	if ( !Check( linked != nullptr && fixture.shaders.FindProgram( depth ) != nullptr && fixture.shaders.FindProgram( color ) != nullptr
				 && fixture.shaders.FindProgram( plain ) != nullptr && fixture.shaders.FindProgram( pbr ) != nullptr,
			 "the programs" )
		|| !Check( linked->sceneRecords && linked->info.samplerMask == 0, "gbuffer_scene reads the records and samples no slot" ) ) {
		return;
	}
	std::vector<textureHandle_t> made;
	const auto texture = [&]( const byte * texels, int height, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, height, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		gpu.textures.Upload( handle, 0, 0, 1, height, texels, 0 );
		made.push_back( handle );
		return handle;
	};
	const textureHandle_t images[7] = { texture( BUMP, 1, "test bump" ), texture( SPECULAR, 1, "test specular" ), texture( DIFFUSE, 1, "test diffuse" ),
		texture( ROUGHNESS, 1, "test roughness" ), texture( METALNESS, 1, "test metalness" ), texture( OCCLUSION, 1, "test occlusion" ),
		texture( OCCLUSION, 1, "test height" ) };
	const textureHandle_t alpha = texture( ALPHA[0], 2, "test alpha" );

	gbufferQuads_t quads;
	for ( int i = 0; i < 4; i++ ) {
		quads.verts[3 * 4 + i].SetTexCoord( 0.5f, ( i < 2 ) ? 0.0f : 1.0f );
	}
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.verts ) ),
		quads.verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.indexes ) ),
		quads.indexes.data() );
	if ( !Check( fixture.scene.Color( true ).resource != nullptr && vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE,
			 "the HDR scene and the quads" ) ) {
		return;
	}

	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	const std::array<float, 2> jitter = R_TaaJitterClip( R_TaaJitter( 2, 8 ), SIZE, SIZE );
	idRenderMatrix jittered;
	idRenderMatrix::Jitter( renderMatrix_identity, jitter[0], jitter[1], jittered );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row].Set( jittered[row][0], jittered[row][1], jittered[row][2], jittered[row][3] );
		parms[RENDERPARM_PREVMVPMATRIX_X + row] = parms[RENDERPARM_MVPMATRIX_X + row];
	}
	parms[RENDERPARM_MODELMATRIX_X].Set( 0.0f, -1.0f, 0.0f, 0.0f ); // 90 degrees about z
	parms[RENDERPARM_MODELMATRIX_Y].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_MODELMATRIX_Z].Set( 0.0f, 0.0f, 1.0f, 0.0f );
	parms[RENDERPARM_BUMPMATRIX_S].Set( 1.0f, 0.0f, 0.0f, 0.0f );
	parms[RENDERPARM_BUMPMATRIX_T].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	parms[RENDERPARM_SPECULARMATRIX_S] = parms[RENDERPARM_BUMPMATRIX_S];
	parms[RENDERPARM_SPECULARMATRIX_T] = parms[RENDERPARM_BUMPMATRIX_T];
	parms[RENDERPARM_DIFFUSEMATRIX_S] = parms[RENDERPARM_BUMPMATRIX_S];
	parms[RENDERPARM_DIFFUSEMATRIX_T] = parms[RENDERPARM_BUMPMATRIX_T];
	parms[RENDERPARM_GLOBALEYEPOS].Set( 0.0f, 0.0f, 10.0f, 1.0f );
	parms[RENDERPARM_SPECULARMODIFIER] = linear( specularColor );
	parms[RENDERPARM_DIFFUSEMODIFIER] = linear( diffuseColor );
	idVec4 weaponPrevious = parms[RENDERPARM_PREVMVPMATRIX_X];
	weaponPrevious.w -= 0.25f;

	// the same matrices as records: space 1 still, space 2 the weapon's
	std::array<gpuSceneSpace_t, 3> spaces;
	memset( spaces.data(), 0, sizeof( spaces ) );
	for ( size_t i = 1; i < spaces.size(); i++ ) {
		for ( int row = 0; row < 4; row++ ) {
			spaces[i].mvp[row] = parms[RENDERPARM_MVPMATRIX_X + row];
		}
		for ( int row = 0; row < 3; row++ ) {
			spaces[i].model[row] = parms[RENDERPARM_MODELMATRIX_X + row];
		}
		spaces[i].prevMvp[0] = parms[RENDERPARM_PREVMVPMATRIX_X];
		spaces[i].prevMvp[1] = parms[RENDERPARM_PREVMVPMATRIX_Y];
		spaces[i].prevMvp[2] = parms[RENDERPARM_PREVMVPMATRIX_W];
	}
	spaces[2].prevMvp[0] = weaponPrevious;
	spaces[2].flags = gpuSceneSpace_t::SPACE_WEAPON;

	idD3D12GpuScene gpuScene( gpu.device, gpu, gpu.graveyard, gpu.srvPool, gpu.barriers, gpu.uploader, gpu.textures, gpu.samplers );
	gpuSceneTestFrame_t frame( 21, 1, true, 8 );
	frame.writes.reserve( 3 );
	const auto material = [&]( int index, uint32 flags ) -> gpuSceneTestWrite_t & {
		gpuSceneTestWrite_t & write = frame.writes.emplace_back();
		memset( &write, 0, sizeof( write ) );
		write.index = index;
		write.record.flags = gpuSceneGeometry_t::GEO_OPAQUE;
		write.material.flags = flags;
		write.material.colors[0] = diffuseColor;
		write.material.colors[1] = specularColor;
		for ( int t = 0; t < GPU_SCENE_TEXTURES; t++ ) {
			write.material.matrices[t][0].Set( 1.0f, 0.0f, 0.0f, 0.0f );
			write.material.matrices[t][1].Set( 0.0f, 1.0f, 0.0f, 0.0f );
		}
		write.textures[BUMP_MAP] = images[0];
		write.textures[SPECULAR_MAP] = images[1];
		write.textures[DIFFUSE_MAP] = images[2];
		return write;
	};
	material( 1, 0 );
	gpuSceneTestWrite_t & mapped = material( 3, gpuSceneMaterial_t::MAT_ROUGHNESS | gpuSceneMaterial_t::MAT_METALNESS | gpuSceneMaterial_t::MAT_OCCLUSION );
	mapped.textures[GPU_SCENE_ROUGHNESS] = images[3];
	mapped.textures[GPU_SCENE_METALNESS] = images[4];
	mapped.textures[GPU_SCENE_OCCLUSION] = images[5];
	gpuSceneTestWrite_t & tested = material( 4, gpuSceneMaterial_t::MAT_ALPHA_TEST );
	tested.textures[ALPHA_MAP] = alpha;
	tested.material.alphaTest.Set( REFERENCE, ALPHA_SCALE, 0.0f, 0.0f );
	// as UpdateGpuScene, then SetGpuSceneSpaces
	if ( !Check( gpuScene.Update( frame.Update() ) && gpuScene.WriteSpaces( spaces ), "the scene's tables" ) ) {
		return;
	}
	fixture.recorder.Invalidate();
	fixture.recorder.SetSceneUse( [&gpuScene]( uint32 record, std::vector<d3d12GraphRead_t> & reads ) { gpuScene.DrawReads( record, reads ); } );
	const idD3D12DrawRecorder::sceneTables_t tables = { gpuScene.SpaceTable().srv.index, gpuScene.MaterialTable().srv.index, gpuScene.TableReads() };
	fixture.recorder.SetSceneTables( tables );

	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	for ( int slot = 0; slot < 7; slot++ ) {
		latch.textures[slot][static_cast<size_t>( textureKind_t::TEX_2D )] = images[slot];
	}
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const auto draw = [&]( int stripe, programHandle_t program, uint64 stateBits, uint32 space = 0, uint32 record = 0, uint32 id = 0 ) {
		latch.program = program;
		latch.stateBits = stateBits;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		dc.sceneRecord[0] = space;
		dc.sceneRecord[1] = record;
		dc.sceneRecord[2] = id;
		fixture.recorder.Draw( latch, key, dc );
	};
	// the scene and the depth cleared: a colour no draw writes, so what a pass left alone is told
	const auto beginScene = [&]() {
		fixture.recorder.SetHdr( true, 1.0f );
		clearDesc_t clear = {};
		clear.rect = latch.viewport;
		clear.color = clear.depth = clear.stencil = true;
		clear.colorWriteMask = 0xF;
		clear.rgba[0] = 0.25f;
		clear.rgba[1] = 0.5f;
		clear.rgba[2] = 0.75f;
		clear.rgba[3] = 0.5f;
		renderLatch_t clearLatch = latch;
		clearLatch.stateBits = 0;
		fixture.recorder.Clear( clearLatch, clear );
	};
	const auto readScene = [&]() {
		fixture.recorder.EndPass();
		idD3D12SceneTarget::surface_t & hdr = fixture.scene.Color( true );
		const std::vector<uint64> raw = ReadTexels<uint64>( gpu, *hdr.resource.Get(), hdr.state );
		std::vector<idVec4> texels;
		texels.reserve( raw.size() );
		for ( const uint64 texel : raw ) {
			texels.push_back( HalfTexel( texel ) );
		}
		fixture.NewList();
		return texels;
	};
	constexpr uint64 MASKED = GLS_COLORMASK | GLS_ALPHAMASK;
	constexpr uint64 EQUAL = GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL;
	const float halfSize = SIZE * 0.5f;
	const size_t all = static_cast<size_t>( SIZE ) * SIZE;

	// with parms
	beginScene();
	for ( int stripe = 0; stripe < 3; stripe++ ) {
		draw( stripe, depth, MASKED );
	}
	if ( !BeginTestGBuffer( gpu, fixture ) ) {
		return;
	}
	parms[RENDERPARM_GBUFFER].Set( GLOSS, 1.0f, halfSize, halfSize );
	draw( 0, plain, EQUAL | MASKED );
	parms[RENDERPARM_GBUFFER].y = 4.0f;
	parms[RENDERPARM_PREVMVPMATRIX_X] = weaponPrevious;
	draw( 1, plain, EQUAL | MASKED );
	parms[RENDERPARM_GBUFFER].y = 1.0f;
	parms[RENDERPARM_PREVMVPMATRIX_X] = parms[RENDERPARM_MVPMATRIX_X];
	parms[RENDERPARM_PBR].Set( 8.0f + 16.0f + 32.0f, 0.0f, 0.0f, 0.0f );
	draw( 2, pbr, EQUAL | MASKED );
	fixture.recorder.EndScenePass();
	d3d12DrawStats_t stats = fixture.recorder.TakeStats();
	Check( stats.draws == 6 && stats.skipped == 0 && stats.sceneDraws == 0, va( "with parms: %d draws, %d skipped, %d from the tables", stats.draws, stats.skipped, stats.sceneDraws ) );
	const gbufferTexels_t withParms = ReadGBuffer( gpu, fixture );
	const std::vector<idVec4> sceneKept = readScene();

	// from the tables
	beginScene();
	constexpr uint64 LESS = GLS_DEPTHFUNC_LESS;
	parms[RENDERPARM_GBUFFER].Set( GLOSS, 0.0f, halfSize, halfSize );
	parms[RENDERPARM_PBR] = vec4_zero;
	int refused = 0;
#ifndef _DEBUG
	// such a draw is asserted in a debug build: outside the G-buffer, then without the tables
	draw( 0, fromScene, LESS, 1, 1 );
	refused++;
#endif
	if ( !BeginTestGBuffer( gpu, fixture ) ) {
		return;
	}
#ifndef _DEBUG
	fixture.recorder.SetSceneTables( std::nullopt );
	draw( 0, fromScene, LESS, 1, 1 );
	refused++;
	fixture.recorder.SetSceneTables( tables );
#endif
	// a record and the forward bit, the last record there is, one bit, and a record under the test
	constexpr uint32 IDS[gbufferQuads_t::STRIPES] = { 0x00ABCDEu | GBUFFER_ID_FORWARD, ( 1u << gpuSceneDraw_t::ID_RECORD_BITS ) - 1, 1, 77 };
	draw( 0, fromScene, LESS, 1, 1, IDS[0] );
	draw( 1, fromScene, LESS, 2, 1, IDS[1] );
	draw( 2, fromScene, LESS, 1, 3, IDS[2] );
	draw( 3, fromScene, LESS, 1, 4, IDS[3] );
	fixture.recorder.EndScenePass();
	stats = fixture.recorder.TakeStats();
	Check( stats.draws == 4 && stats.sceneDraws == 4 && stats.skipped == refused && stats.unboundSlots == 0,
		va( "from the tables: %d draws, %d of them counted, %d skipped (%d refused)", stats.draws, stats.sceneDraws, stats.skipped, refused ) );
	const gbufferTexels_t fromTables = ReadGBuffer( gpu, fixture );
	const std::vector<idVec4> sceneDrawn = readScene();

	// another program depth-equal over every stripe lands where the tables' draws wrote their depth
	const idVec4 landed( 1.0f, 0.5f, 0.25f, 1.0f );
	parms[RENDERPARM_COLOR] = landed;
	for ( int stripe = 0; stripe < gbufferQuads_t::STRIPES; stripe++ ) {
		draw( stripe, color, EQUAL );
	}
	const std::vector<idVec4> sceneLanded = readScene();

	if ( Check( withParms.normal.size() == all && withParms.material.size() == all && withParms.motion.size() == all && withParms.albedo.size() == all
				 && fromTables.normal.size() == all && fromTables.material.size() == all && fromTables.motion.size() == all && fromTables.albedo.size() == all
				 && withParms.id.size() == all && fromTables.id.size() == all && sceneKept.size() == all && sceneDrawn.size() == all && sceneLanded.size() == all,
			 "the G-buffers and the scenes are read" ) ) {
		const idVec4 kept = sceneKept[0];
		int touched = 0;
		for ( const idVec4 & texel : sceneKept ) {
			touched += ( texel == kept ) ? 0 : 1;
		}
		Check( touched == 0 && kept.w == 0.5f && kept.x > 0.0f && kept.z > kept.x,
			va( "masked off the scene, the passes with parms leave its clear: %d texels differ from %s", touched, kept.ToString( 3 ) ) );

		const auto channel = []( uint32 texel, int index ) { return static_cast<int>( ( texel >> ( index * 8 ) ) & 0xFF ); };
		const int occluded = static_cast<int>( idMath::Floor( ( 1.0f - 0.1875f * ( 1.0f - OCCLUSION[1] / 255.0f ) ) * 255.0f + 0.5f ) );
		const int drawnAlpha[3] = { 255, 128, occluded };
		const char * const names[3] = { "a still surface", "the moving weapon", "a material with maps of its own" };
		const uint32 parmIds[3] = { 0, GBUFFER_ID_NO_REFLECT, 0 };
		const uint32 tableIds[3] = { IDS[0], IDS[1] | GBUFFER_ID_NO_REFLECT, IDS[2] };
		const idVec4 black( 0.0f, 0.0f, 0.0f, 1.0f );
		for ( int stripe = 0; stripe < 3; stripe++ ) {
			int holes = 0;
			int normals = 0;
			int materials = 0;
			int motions = 0;
			int albedos = 0;
			int parmId = 0;
			int tableId = 0;
			int notBlack = 0;
			int notLanded = 0;
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = stripe * STRIPE; column < ( stripe + 1 ) * STRIPE; column++ ) {
					const size_t at = static_cast<size_t>( row ) * SIZE + column;
					holes += ( std::abs( channel( withParms.albedo[at], 3 ) - drawnAlpha[stripe] ) <= 1 && withParms.normal[at] != 0 ) ? 0 : 1;
					normals += ( fromTables.normal[at] == withParms.normal[at] ) ? 0 : 1;
					materials += ( fromTables.material[at] == withParms.material[at] ) ? 0 : 1;
					motions += ( fromTables.motion[at] == withParms.motion[at] ) ? 0 : 1;
					albedos += ( fromTables.albedo[at] == withParms.albedo[at] ) ? 0 : 1;
					parmId += ( withParms.id[at] == parmIds[stripe] ) ? 0 : 1;
					tableId += ( fromTables.id[at] == tableIds[stripe] ) ? 0 : 1;
					notBlack += ( sceneDrawn[at] == black ) ? 0 : 1;
					notLanded += sceneLanded[at].Compare( landed, 1e-3f ) ? 0 : 1;
				}
			}
			const size_t first = static_cast<size_t>( SIZE / 2 ) * SIZE + static_cast<size_t>( stripe ) * STRIPE;
			Check( holes == 0, va( "stripe %d, %s: the passes with parms left %d texels undrawn (albedo %08x)", stripe, names[stripe], holes, withParms.albedo[first] ) );
			Check( normals == 0, va( "stripe %d, %s: %d normals differ (%08x, with parms %08x)", stripe, names[stripe], normals, fromTables.normal[first], withParms.normal[first] ) );
			Check( materials == 0, va( "stripe %d, %s: %d F0 and roughness differ (%08x, with parms %08x)", stripe, names[stripe], materials, fromTables.material[first], withParms.material[first] ) );
			Check( motions == 0, va( "stripe %d, %s: %d motions differ (%s, with parms %s)", stripe, names[stripe], motions, HalfPair( fromTables.motion[first] ).ToString( 3 ), HalfPair( withParms.motion[first] ).ToString( 3 ) ) );
			Check( albedos == 0, va( "stripe %d, %s: %d albedos differ (%08x, with parms %08x)", stripe, names[stripe], albedos, fromTables.albedo[first], withParms.albedo[first] ) );
			Check( parmId == 0, va( "stripe %d, %s: %d ids with parms are not %08x (%08x)", stripe, names[stripe], parmId, parmIds[stripe], withParms.id[first] ) );
			Check( tableId == 0, va( "stripe %d, %s: %d ids from the tables are not %08x (%08x)", stripe, names[stripe], tableId, tableIds[stripe], fromTables.id[first] ) );
			Check( notBlack == 0, va( "stripe %d, %s: %d texels of the scene are not black with alpha 1 (%s)", stripe, names[stripe], notBlack, sceneDrawn[first].ToString( 3 ) ) );
			Check( notLanded == 0, va( "stripe %d, %s: a depth-equal draw missed %d texels (%s)", stripe, names[stripe], notLanded, sceneLanded[first].ToString( 3 ) ) );
		}
		const size_t weapon = static_cast<size_t>( SIZE / 2 ) * SIZE + STRIPE;
		// the weapon's F0 is the still surface's, its roughness 1: what the comparison above held the tables' draw to
		Check( ( withParms.material[weapon] & 0xFFFFFF ) == ( withParms.material[weapon - STRIPE] & 0xFFFFFF ) && ( withParms.material[weapon] & 0xFFFFFF ) != 0
				&& channel( withParms.material[weapon], 3 ) == 255 && channel( withParms.material[weapon - STRIPE], 3 ) < 255
				&& ( withParms.albedo[weapon] & 0xFFFFFF ) == ( withParms.albedo[weapon - STRIPE] & 0xFFFFFF ),
			va( "the weapon keeps its F0 and albedo, with a roughness of 1: %08x beside %08x", withParms.material[weapon], withParms.material[weapon - STRIPE] ) );
		Check( HalfPair( withParms.motion[weapon] ).Compare( idVec2( 8.0f, 0.0f ), 1e-2f ) && withParms.motion[weapon - STRIPE] == 0,
			va( "the weapon's space moves 8 pixels, the other none: %s", HalfPair( withParms.motion[weapon] ).ToString( 3 ) ) );

		// the perforated stripe: t counts up with the rows
		const idVec4 through( 0.0f, 0.0f, 0.0f, ALPHA[1][3] / 255.0f * ALPHA_SCALE );
		int kills = 0;
		int passes = 0;
		int depths = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			const bool passed = ( row >= SIZE / 2 );
			for ( int column = 3 * STRIPE; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				if ( passed ) {
					passes += ( fromTables.normal[at] == fromTables.normal[at - 3 * STRIPE] && fromTables.material[at] == fromTables.material[at - 3 * STRIPE]
								  && fromTables.albedo[at] == fromTables.albedo[at - 3 * STRIPE] && fromTables.motion[at] == 0 && fromTables.id[at] == IDS[3]
								  && sceneDrawn[at].Compare( through, 1e-3f ) )
						? 0
						: 1;
					depths += sceneLanded[at].Compare( landed, 1e-3f ) ? 0 : 1;
				} else {
					kills += ( fromTables.normal[at] == 0 && fromTables.material[at] == 0 && fromTables.albedo[at] == 0 && fromTables.motion[at] == 0 && fromTables.id[at] == 0
								 && sceneDrawn[at] == kept )
						? 0
						: 1;
					depths += ( sceneLanded[at] == kept ) ? 0 : 1;
				}
			}
		}
		const size_t above = static_cast<size_t>( SIZE - 1 ) * SIZE + 3 * STRIPE;
		const size_t below = static_cast<size_t>( 3 * STRIPE );
		Check( passes == 0, va( "an alpha of %g passes %g: %d texels are not stripe 0's with the scene's alpha %g (albedo %08x, scene %s)", ALPHA[1][3] / 255.0f * ALPHA_SCALE, REFERENCE, passes, through.w, fromTables.albedo[above], sceneDrawn[above].ToString( 3 ) ) );
		Check( kills == 0, va( "an alpha of %g fails %g: %d texels were written (albedo %08x, scene %s)", ALPHA[0][3] / 255.0f * ALPHA_SCALE, REFERENCE, kills, fromTables.albedo[below], sceneDrawn[below].ToString( 3 ) ) );
		Check( depths == 0, va( "%d texels of it: the depth is not written where the test passed alone (%s above, %s below)", depths, sceneLanded[above].ToString( 3 ), sceneLanded[below].ToString( 3 ) ) );
	}
	fixture.recorder.SetSceneTables( std::nullopt );
	fixture.recorder.SetHdr( false, 1.0f );
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	for ( const textureHandle_t handle : made ) {
		gpu.textures.Destroy( handle );
	}
	CheckNoLayerErrors( gpu );
}

/*
	R25: GBufferScene's stripes as one list of commands (idD3D12SceneDraws), culled and drawn with ExecuteIndirect
	as idD3D12Context does it, against the same commands drawn one by one (R21) under the same jitter:

	  command  stripe  space         material
	  0        0       1 still       1
	  1        1       2 the weapon  1
	  2        2       1             2, other colours
	  3        3       1             3, alpha-tested: half the stripe

	A culled command's geometry is on the screen, so only the cull keeps its stripe's clear. Space 3 is space 1 moved
	4 to the right in clip space: a command in it lies past x = w by its view entity alone.
*/
void SceneIndirect( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPES = gbufferQuads_t::STRIPES;
	constexpr int STRIPE = SIZE / STRIPES;
	constexpr byte BUMP[4] = { 0, 128, 0, 204 };
	constexpr byte SPECULAR[4] = { 128, 128, 128, 255 };
	constexpr byte DIFFUSE[4] = { 160, 112, 0, 200 };
	constexpr byte ALPHA[2][4] = { { 255, 255, 255, 128 }, { 255, 255, 255, 255 } }; // t below a half, then above
	constexpr uint32 IDS[STRIPES] = { 0x00ABCDEu | GBUFFER_ID_FORWARD, ( 1u << gpuSceneDraw_t::ID_RECORD_BITS ) - 1, 1, 77 };
	const size_t all = static_cast<size_t>( SIZE ) * SIZE;
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t fromScene = fixture.Program( "gbuffer_scene" );
	const d3d12Program_t * linked = fixture.shaders.FindProgram( fromScene );
	if ( !Check( linked != nullptr && linked->sceneRecords, "gbuffer_scene reads the records" ) ) {
		return;
	}
	std::vector<textureHandle_t> made;
	const auto texture = [&]( const byte * texels, int height, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, height, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		gpu.textures.Upload( handle, 0, 0, 1, height, texels, 0 );
		made.push_back( handle );
		return handle;
	};
	const textureHandle_t bump = texture( BUMP, 1, "test bump" );
	const textureHandle_t specular = texture( SPECULAR, 1, "test specular" );
	const textureHandle_t diffuse = texture( DIFFUSE, 1, "test diffuse" );
	const textureHandle_t alpha = texture( ALPHA[0], 2, "test alpha" );

	gbufferQuads_t quads;
	for ( int i = 0; i < 4; i++ ) {
		quads.verts[3 * 4 + i].SetTexCoord( 0.5f, ( i < 2 ) ? 0.0f : 1.0f );
	}
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	const auto create = [&]( bufferType_t type, const void * data, size_t bytes ) {
		return fixture.buffers.Create( type, bufferUsage_t::FRAME, static_cast<int>( bytes ), data );
	};
	const bufferHandle_t vertexBuffer = create( bufferType_t::VERTEX, quads.verts.data(), sizeof( quads.verts ) );
	const bufferHandle_t indexBuffer = create( bufferType_t::INDEX, quads.indexes.data(), sizeof( quads.indexes ) );
	// the same quads under handles the list was not begun with
	const bufferHandle_t otherVertices = create( bufferType_t::VERTEX, quads.verts.data(), sizeof( quads.verts ) );
	const bufferHandle_t otherIndexes = create( bufferType_t::INDEX, quads.indexes.data(), sizeof( quads.indexes ) );
	const std::array<bufferHandle_t, 4> buffers = { vertexBuffer, indexBuffer, otherVertices, otherIndexes };
	if ( !Check( fixture.scene.Color( true ).resource != nullptr && std::ranges::none_of( buffers, []( bufferHandle_t handle ) { return handle == bufferHandle_t::NONE; } ),
			 "the HDR scene and the buffers" ) ) {
		return;
	}

	const std::array<float, 2> jitter = R_TaaJitterClip( R_TaaJitter( 2, 8 ), SIZE, SIZE );
	idRenderMatrix jittered;
	idRenderMatrix::Jitter( renderMatrix_identity, jitter[0], jitter[1], jittered );
	std::array<gpuSceneSpace_t, 4> spaces;
	memset( spaces.data(), 0, sizeof( spaces ) );
	for ( size_t i = 1; i < spaces.size(); i++ ) {
		gpuSceneSpace_t & space = spaces[i];
		for ( int row = 0; row < 4; row++ ) {
			space.mvp[row].Set( jittered[row][0], jittered[row][1], jittered[row][2], jittered[row][3] );
		}
		for ( int row = 0; row < 3; row++ ) {
			space.model[row] = vec4_zero;
			space.model[row][row] = 1.0f;
		}
		space.prevMvp[0] = space.mvp[0];
		space.prevMvp[1] = space.mvp[1];
		space.prevMvp[2] = space.mvp[3];
	}
	spaces[2].prevMvp[0].w -= 0.25f;
	spaces[2].flags = gpuSceneSpace_t::SPACE_WEAPON;
	spaces[3].mvp[0] += spaces[3].mvp[3] * 4.0f;

	idD3D12GpuScene gpuScene( gpu.device, gpu, gpu.graveyard, gpu.srvPool, gpu.barriers, gpu.uploader, gpu.textures, gpu.samplers );
	idD3D12GpuScene bare( gpu.device, gpu, gpu.graveyard, gpu.srvPool, gpu.barriers, gpu.uploader, gpu.textures, gpu.samplers );
	gpuSceneTestFrame_t frame( 25, 1, true, 8 );
	frame.writes.reserve( 3 );
	const auto material = [&]( int index, uint32 flags, const idVec4 & diffuseColor, const idVec4 & specularColor ) -> gpuSceneTestWrite_t & {
		gpuSceneTestWrite_t & write = frame.writes.emplace_back();
		memset( &write, 0, sizeof( write ) );
		write.index = index;
		write.record.flags = gpuSceneGeometry_t::GEO_OPAQUE;
		write.material.flags = flags;
		write.material.colors[0] = diffuseColor;
		write.material.colors[1] = specularColor;
		for ( int t = 0; t < GPU_SCENE_TEXTURES; t++ ) {
			write.material.matrices[t][0].Set( 1.0f, 0.0f, 0.0f, 0.0f );
			write.material.matrices[t][1].Set( 0.0f, 1.0f, 0.0f, 0.0f );
		}
		write.textures[static_cast<int>( gpuSceneTexture_t::BUMP )] = bump;
		write.textures[static_cast<int>( gpuSceneTexture_t::SPECULAR )] = specular;
		write.textures[static_cast<int>( gpuSceneTexture_t::DIFFUSE )] = diffuse;
		return write;
	};
	material( 1, 0, idVec4( 0.5f, 1.0f, 0.25f, 1.0f ), idVec4( 1.0f, 0.5f, 0.25f, 1.0f ) );
	material( 2, 0, idVec4( 1.0f, 0.25f, 0.5f, 1.0f ), idVec4( 0.25f, 0.75f, 1.0f, 1.0f ) );
	gpuSceneTestWrite_t & tested = material( 3, gpuSceneMaterial_t::MAT_ALPHA_TEST, idVec4( 0.75f, 0.5f, 1.0f, 1.0f ), idVec4( 0.5f, 0.5f, 0.5f, 1.0f ) );
	tested.textures[static_cast<int>( gpuSceneTexture_t::ALPHA )] = alpha;
	tested.material.alphaTest.Set( 0.3f, 0.5f, 0.0f, 0.0f ); // an alpha of 128 fails, one of 255 passes
	// as UpdateGpuScene, then SetGpuSceneSpaces
	if ( !Check( gpuScene.Update( frame.Update() ) && gpuScene.WriteSpaces( spaces ), "the scene's tables" ) ) {
		return;
	}
	fixture.recorder.Invalidate();
	fixture.recorder.SetSceneUse( [&gpuScene]( uint32 record, std::vector<d3d12GraphRead_t> & reads ) { gpuScene.DrawReads( record, reads ); } );
	fixture.recorder.SetSceneTables( idD3D12DrawRecorder::sceneTables_t{ gpuScene.SpaceTable().srv.index, gpuScene.MaterialTable().srv.index, gpuScene.TableReads() } );

	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12SceneDraws sceneDraws( gpu.device, fixture.root, computeRoot, fixture.passes, gpu.graveyard, gpu.barriers, gpu.srvPool, fixture.buffers, gpu.uploader );
	// the commands die with sceneDraws, the tables with the scenes: the GPU is done with them first, on every return
	struct idle_t {
		idTestGpu & gpu;
		~idle_t() {
			if ( !gpu.device.IsLost() ) {
				gpu.WaitIdle();
			}
		}
	};
	const idle_t idle{ gpu };

	const auto bounded = []( sceneDraw_t draw, const idVec3 & lo, const idVec3 & hi ) {
		for ( int i = 0; i < 3; i++ ) {
			draw.bounds[0][i] = lo[i];
			draw.bounds[1][i] = hi[i];
		}
		return draw;
	};
	// a stripe's quad, with its own bounds
	const auto command = [&]( int stripe, uint32 space, uint32 record, uint32 id ) {
		sceneDraw_t draw;
		draw.sceneRecord[0] = space;
		draw.sceneRecord[1] = record;
		draw.sceneRecord[2] = id;
		draw.numIndexes = 6;
		draw.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		const float left = -1.0f + 2.0f * static_cast<float>( stripe ) / STRIPES;
		return bounded( draw, idVec3( left, -1.0f, 0.0f ), idVec3( left + 2.0f / STRIPES, 1.0f, 0.0f ) );
	};
	const std::array<sceneDraw_t, STRIPES> listed = { command( 0, 1, 1, IDS[0] ), command( 1, 2, 1, IDS[1] ), command( 2, 1, 2, IDS[2] ),
		command( 3, 1, 3, IDS[3] ) };

	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	parms[RENDERPARM_GLOBALEYEPOS].Set( 0.0f, 0.0f, 10.0f, 1.0f );
	parms[RENDERPARM_GBUFFER].Set( 1.2f, 0.0f, SIZE * 0.5f, SIZE * 0.5f );
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	latch.program = fromScene;
	latch.stateBits = GLS_DEPTHFUNC_LESS;
	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = LAYOUT_DRAW_VERT;
	drawCall_t dc = {};
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	// dc of a command, or of a run from it as RB_DrawSceneRun sends it
	const auto aim = [&dc]( const sceneDraw_t & draw, bufferHandle_t vertices, bufferHandle_t indexes ) {
		dc.vertexBuffer = vertices;
		dc.indexBuffer = indexes;
		dc.numIndexes = draw.numIndexes;
		dc.indexOffset = draw.indexOffset;
		dc.baseVertex = draw.baseVertex;
		memcpy( dc.sceneRecord, draw.sceneRecord, sizeof( dc.sceneRecord ) );
	};
	std::span<const sceneDraw_t> current; // the list Begin took last
	// as idD3D12Context::BeginSceneDraws past its checks of the G-buffer and the tables
	const auto begin = [&]( std::span<const sceneDraw_t> draws, idD3D12GpuScene & scene ) {
		sceneDraws.End();
		fixture.recorder.EndPass();
		const bool taken = sceneDraws.Begin( graph, scene, draws, vertexBuffer, indexBuffer, nullptr );
		fixture.recorder.Invalidate();
		current = taken ? draws : std::span<const sceneDraw_t>();
		return taken;
	};
	// as idD3D12Context::DrawSceneDraws
	const auto drawRun = [&]( int first, int count, bufferHandle_t vertices, bufferHandle_t indexes ) {
		aim( ( first >= 0 && first < static_cast<int>( current.size() ) ) ? current[static_cast<size_t>( first )] : sceneDraw_t(), vertices, indexes );
		const std::optional<d3d12SceneRun_t> run = sceneDraws.Run( first, count, dc.vertexBuffer, dc.indexBuffer );
		return run && fixture.recorder.GBuffer() && fixture.recorder.DrawScene( latch, key, dc, *run );
	};

	struct shot_t {
		gbufferTexels_t gbuffer;
		std::vector<uint64> scene;
		std::vector<uint32> depth; // its 24 bits
	};
	// the scene and the depth cleared, then the G-buffer: what a pass left alone is told
	const auto open = [&]() {
		fixture.recorder.SetHdr( true, 1.0f );
		clearDesc_t clear = {};
		clear.rect = latch.viewport;
		clear.color = clear.depth = clear.stencil = true;
		clear.colorWriteMask = 0xF;
		clear.rgba[0] = 0.25f;
		clear.rgba[1] = 0.5f;
		clear.rgba[2] = 0.75f;
		clear.rgba[3] = 0.5f;
		renderLatch_t clearLatch = latch;
		clearLatch.stateBits = 0;
		fixture.recorder.Clear( clearLatch, clear );
		return BeginTestGBuffer( gpu, fixture );
	};
	// EndGBuffer as idD3D12Context's, then every target the pass writes
	const auto shoot = [&]() {
		sceneDraws.End();
		fixture.recorder.EndScenePass();
		shot_t shot;
		shot.gbuffer = ReadGBuffer( gpu, fixture );
		idD3D12SceneTarget::surface_t & color = fixture.scene.Color( true );
		shot.scene = ReadTexels<uint64>( gpu, *color.resource.Get(), color.state );
		idD3D12SceneTarget::surface_t & depth = fixture.scene.Depth();
		shot.depth = ReadTexels( gpu, *depth.resource.Get(), depth.state );
		fixture.NewList();
		for ( uint32 & value : shot.depth ) {
			value &= 0xFFFFFFu;
		}
		std::vector<uint32> * const targets[] = { &shot.gbuffer.normal, &shot.gbuffer.material, &shot.gbuffer.motion, &shot.gbuffer.albedo, &shot.gbuffer.id, &shot.depth };
		bool read = shot.scene.size() == all;
		for ( std::vector<uint32> * target : targets ) {
			read = read && target->size() == all;
			target->resize( all );
		}
		shot.scene.resize( all );
		Check( read, "the G-buffer, the scene and the depth are read" );
		return shot;
	};
	// texels of stripes [first, last) unlike in two shots: normal, material, motion, albedo, id, scene, depth
	using unlike_t = std::array<int, 7>;
	const auto differ = [&]( const shot_t & a, const shot_t & b, int first, int last ) {
		unlike_t unlike = {};
		const std::vector<uint32> * const left[5] = { &a.gbuffer.normal, &a.gbuffer.material, &a.gbuffer.motion, &a.gbuffer.albedo, &a.gbuffer.id };
		const std::vector<uint32> * const right[5] = { &b.gbuffer.normal, &b.gbuffer.material, &b.gbuffer.motion, &b.gbuffer.albedo, &b.gbuffer.id };
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = first * STRIPE; column < last * STRIPE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				for ( size_t t = 0; t < 5; t++ ) {
					unlike[t] += ( ( *left[t] )[at] != ( *right[t] )[at] ) ? 1 : 0;
				}
				unlike[5] += ( a.scene[at] != b.scene[at] ) ? 1 : 0;
				unlike[6] += ( a.depth[at] != b.depth[at] ) ? 1 : 0;
			}
		}
		return unlike;
	};
	const auto same = []( const unlike_t & unlike ) { return std::ranges::all_of( unlike, []( int n ) { return n == 0; } ); };
	const auto told = []( const unlike_t & u ) {
		return va( "%d normals, %d materials, %d motions, %d albedos, %d ids, %d scene texels and %d depths differ", u[0], u[1], u[2], u[3], u[4], u[5], u[6] );
	};
	static_cast<void>( fixture.recorder.TakeStats() );

	if ( !open() ) {
		return;
	}
	const shot_t blank = shoot();

	// the list in one run, then in runs of 1 and 3, then the R21 path: a DrawIndexed per command
	if ( !open() ) {
		return;
	}
	const bool once = begin( listed, gpuScene ) && drawRun( 0, STRIPES, vertexBuffer, indexBuffer );
	d3d12DrawStats_t stats = fixture.recorder.TakeStats();
	Check( once && stats.draws == 1 && stats.indirect == 1 && stats.sceneDraws == STRIPES && stats.skipped == 0,
		va( "the list of 4 in one run: %d draws, %d of them indirect, %d commands counted, %d skipped", stats.draws, stats.indirect, stats.sceneDraws, stats.skipped ) );
	const shot_t oneRun = shoot();
	if ( !open() ) {
		return;
	}
	const bool twice = begin( listed, gpuScene ) && drawRun( 0, 1, vertexBuffer, indexBuffer ) && drawRun( 1, STRIPES - 1, vertexBuffer, indexBuffer );
	stats = fixture.recorder.TakeStats();
	Check( twice && stats.draws == 2 && stats.indirect == 2 && stats.sceneDraws == STRIPES && stats.skipped == 0,
		va( "in runs of 1 and 3: %d draws, %d of them indirect, %d commands counted, %d skipped", stats.draws, stats.indirect, stats.sceneDraws, stats.skipped ) );
	const shot_t twoRuns = shoot();
	if ( !open() ) {
		return;
	}
	for ( const sceneDraw_t & draw : listed ) {
		aim( draw, vertexBuffer, indexBuffer );
		fixture.recorder.Draw( latch, key, dc );
	}
	stats = fixture.recorder.TakeStats();
	Check( stats.draws == STRIPES && stats.indirect == 0 && stats.sceneDraws == STRIPES && stats.skipped == 0,
		va( "one by one: %d draws, %d of them indirect, %d from the tables, %d skipped", stats.draws, stats.indirect, stats.sceneDraws, stats.skipped ) );
	const shot_t each = shoot();
	std::array<int, STRIPES> covered = {};
	for ( size_t at = 0; at < all; at++ ) {
		covered[( at % SIZE ) / STRIPE] += ( each.gbuffer.id[at] != 0 ) ? 1 : 0;
	}
	Check( covered[0] == SIZE * STRIPE && covered[1] == SIZE * STRIPE && covered[2] == SIZE * STRIPE && covered[3] > 0 && covered[3] < SIZE * STRIPE,
		va( "one by one the stripes are drawn, the alpha-tested one in part: %d, %d, %d and %d of %d texels", covered[0], covered[1], covered[2], covered[3], SIZE * STRIPE ) );
	const unlike_t oneRunUnlike = differ( oneRun, each, 0, STRIPES );
	Check( same( oneRunUnlike ), va( "one run against the draws one by one: %s", told( oneRunUnlike ) ) );
	const unlike_t twoRunsUnlike = differ( twoRuns, each, 0, STRIPES );
	Check( same( twoRunsUnlike ), va( "two runs against them: %s", told( twoRunsUnlike ) ) );

	// the instance count of each command of the list as the cull left it
	const auto instances = [&]( int count ) -> idStr {
		const std::optional<d3d12SceneRun_t> run = sceneDraws.Run( 0, count, vertexBuffer, indexBuffer );
		if ( !run ) {
			return "no list";
		}
		fixture.recorder.EndPass();
		const uint64 bytes = static_cast<uint64>( count ) * sizeof( d3d12SceneCommand_t );
		const std::vector<byte> written = gpu.Read( *run->commands, run->state, run->offset, bytes );
		fixture.NewList();
		if ( written.size() != bytes ) {
			return "unread";
		}
		idStr counts;
		for ( int i = 0; i < count; i++ ) {
			d3d12SceneCommand_t culled;
			memcpy( &culled, written.data() + static_cast<size_t>( i ) * sizeof( culled ), sizeof( culled ) );
			counts += va( "%s%u", ( i > 0 ) ? " " : "", culled.draw.InstanceCount );
		}
		return counts;
	};
	// the list in one run: a stripe not drawn keeps the clear, a drawn one is the draw's one by one
	const auto cullPass = [&]( const char * name, std::span<const sceneDraw_t> draws, const char * wantInstances, const std::array<bool, STRIPES> & drawn,
							  const std::array<const char *, STRIPES> & why ) {
		if ( !open() ) {
			return;
		}
		const int count = static_cast<int>( draws.size() );
		const bool ran = begin( draws, gpuScene ) && drawRun( 0, count, vertexBuffer, indexBuffer );
		const d3d12DrawStats_t passStats = fixture.recorder.TakeStats();
		Check( ran && passStats.draws == 1 && passStats.indirect == 1 && passStats.sceneDraws == count,
			va( "%s: one run of %d commands, %d draws, %d of them indirect, %d commands counted", name, count, passStats.draws, passStats.indirect, passStats.sceneDraws ) );
		const idStr got = instances( count );
		Check( got.Cmp( wantInstances ) == 0, va( "%s: the cull leaves the instance counts %s, not %s", name, got.c_str(), wantInstances ) );
		const shot_t shot = shoot();
		for ( int stripe = 0; stripe < STRIPES; stripe++ ) {
			const unlike_t unlike = differ( shot, drawn[stripe] ? each : blank, stripe, stripe + 1 );
			Check( same( unlike ), va( "%s, stripe %d, %s: against %s, %s", name, stripe, why[stripe], drawn[stripe] ? "its draw one by one" : "the clear", told( unlike ) ) );
		}
	};
	// bounds wholly past one side plane cull their command alone; min above max never does, nor do bounds past the
	// far plane, which the cull leaves for the weapon's squeezed depth
	const std::array<sceneDraw_t, STRIPES + 1> sides = {
		bounded( listed[0], idVec3( 1.5f, -1.0f, 0.0f ), idVec3( 2.5f, 1.0f, 0.0f ) ),
		listed[1],
		bounded( listed[2], idVec3( 3.0f, 3.0f, 3.0f ), idVec3( 2.0f, 2.0f, 2.0f ) ),
		bounded( listed[3], idVec3( 0.5f, -2.5f, 0.0f ), idVec3( 1.0f, -1.5f, 0.0f ) ),
		command( 0, 3, 1, IDS[0] ),
	};
	cullPass( "x past w, y past -w, space 3", sides, "0 1 1 0 0", { false, true, true, false },
		{ "bounds past x = w", "its own bounds", "min above max, all past x = w", "bounds past y = -w" } );
	const std::array<sceneDraw_t, STRIPES> others = {
		listed[0],
		bounded( listed[1], idVec3( -2.5f, -1.0f, 0.0f ), idVec3( -1.5f, 1.0f, 0.0f ) ),
		bounded( listed[2], idVec3( 0.0f, 1.5f, 0.0f ), idVec3( 0.5f, 2.5f, 0.0f ) ),
		bounded( listed[3], idVec3( 0.5f, -1.0f, 2.0f ), idVec3( 1.0f, 1.0f, 3.0f ) ),
	};
	cullPass( "x past -w, y past w, z past w", others, "1 0 0 1", { true, false, false, true },
		{ "its own bounds", "the weapon's, past x = -w", "bounds past y = w", "bounds past the far plane" } );

	// runs that do not fit the list draw nothing, nor does the list after EndGBuffer
	if ( !open() ) {
		return;
	}
	const bool refusing = begin( listed, gpuScene );
	Check( refusing && !drawRun( 1, STRIPES, vertexBuffer, indexBuffer ) && !drawRun( STRIPES, 1, vertexBuffer, indexBuffer )
			&& !drawRun( -1, 2, vertexBuffer, indexBuffer ) && !drawRun( 0, 0, vertexBuffer, indexBuffer ),
		"a run past the end of the list, before it or of no command is refused" );
	Check( refusing && !drawRun( 0, STRIPES, otherVertices, indexBuffer ), "so is one from another vertex buffer than the list's" );
	Check( refusing && !drawRun( 0, STRIPES, vertexBuffer, otherIndexes ), "and one from another index buffer" );
	const shot_t refused = shoot();
	Check( !sceneDraws.Run( 0, STRIPES, vertexBuffer, indexBuffer ).has_value() && !drawRun( 0, STRIPES, vertexBuffer, indexBuffer ),
		"after EndGBuffer the list is gone" );
	stats = fixture.recorder.TakeStats();
	Check( stats.draws == 0 && stats.indirect == 0 && stats.sceneDraws == 0 && stats.skipped == 0,
		va( "the refused runs: %d draws, %d of them indirect, %d commands counted, %d skipped", stats.draws, stats.indirect, stats.sceneDraws, stats.skipped ) );
	const unlike_t refusedUnlike = differ( refused, blank, 0, STRIPES );
	Check( same( refusedUnlike ), va( "and leave the clear: %s", told( refusedUnlike ) ) );

	// what Begin itself refuses; a refused Begin drops the list before
	Check( begin( listed, gpuScene ) && !begin( {}, gpuScene ) && !sceneDraws.Run( 0, STRIPES, vertexBuffer, indexBuffer ).has_value(),
		"no commands are not taken, and the list before is gone" );
	gpuSceneTestFrame_t bareFrame( 26, 1, true, 8 );
	Check( bare.Update( bareFrame.Update() ) && bare.Valid() && bare.SpaceTable().buffer == nullptr && !begin( listed, bare ),
		"a scene without its view entities (no SetGpuSceneSpaces) takes none" );
	gpuSceneTestFrame_t gap( 26, 3, false, 8 );
	Check( bare.WriteSpaces( spaces ) && begin( listed, bare ) && !bare.Update( gap.Update() ) && !bare.Valid() && !begin( listed, bare ),
		"nor one whose last update was refused, which took them before" );

	sceneDraws.End();
	fixture.recorder.SetSceneTables( std::nullopt );
	fixture.recorder.SetHdr( false, 1.0f );
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	for ( const bufferHandle_t handle : { vertexBuffer, indexBuffer, otherVertices, otherIndexes } ) {
		fixture.buffers.Destroy( handle );
	}
	for ( const textureHandle_t handle : made ) {
		gpu.textures.Destroy( handle );
	}
	CheckNoLayerErrors( gpu );
}

// ---- the light target (R16) -----------------------------------------------------------------------------------

// color.hlsl with a second output: a quarter of the colour, its alpha whole.
constexpr const char * LIGHT_PAIR_PROGRAM =
	"#include \"include/common.hlsli\"\n"
	"cbuffer VertexParms : register( b0 ) { float4 rpMVPmatrixX; float4 rpMVPmatrixY; float4 rpMVPmatrixZ; float4 rpMVPmatrixW; };\n"
	"cbuffer PixelParms : register( b1 ) { float4 rpColor; };\n"
	"struct VSInput { float4 position : POSITION; };\n"
	"struct VSOutput { float4 position : SV_Position; };\n"
	"struct PSOutput { float4 scene : SV_Target0; float4 lights : SV_Target1; };\n"
	"VSOutput VSMain( VSInput input ) {\n"
	"	VSOutput output;\n"
	"	float4 glPosition;\n"
	"	glPosition.x = dot4( input.position, rpMVPmatrixX );\n"
	"	glPosition.y = dot4( input.position, rpMVPmatrixY );\n"
	"	glPosition.z = dot4( input.position, rpMVPmatrixZ );\n"
	"	glPosition.w = dot4( input.position, rpMVPmatrixW );\n"
	"	precise float4 position = GLClipToD3D( glPosition );\n"
	"	output.position = position;\n"
	"	return output;\n"
	"}\n"
	"PSOutput PSMain( VSOutput input ) {\n"
	"	PSOutput output;\n"
	"	output.scene = SceneOutput( rpColor );\n"
	"	output.lights = SceneOutput( rpColor * float4( 0.25, 0.25, 0.25, 1.0 ) );\n"
	"	return output;\n"
	"}\n";

[[nodiscard]] programHandle_t LightPairProgram( idTestRecorder & fixture ) {
	d3d12HlslSource_t source;
	source.name = "test_lightPair";
	source.path = "shaders/test_lightPair.hlsl";
	source.text = LIGHT_PAIR_PROGRAM;
	const auto vertex = D3D12_BuildHlslStage( fixture.hlslCompiler, shaderStageType_t::VERTEX, source.name.c_str(), source );
	const auto fragment = D3D12_BuildHlslStage( fixture.hlslCompiler, shaderStageType_t::FRAGMENT, source.name.c_str(), source );
	if ( !Check( vertex && fragment, va( "the program with two outputs builds: %s", !vertex ? vertex.error().c_str() : !fragment ? fragment.error().c_str()
																																 : "" ) ) ) {
		return programHandle_t::NONE;
	}
	auto program = D3D12_LinkProgram( *vertex, &*fragment );
	if ( !Check( program.has_value(), va( "the program with two outputs links: %s", program ? "" : program.error().c_str() ) ) ) {
		return programHandle_t::NONE;
	}
	return fixture.shaders.AddProgram( std::move( *program ) );
}

// Level 0 of an RGBA16F surface.
[[nodiscard]] std::vector<idVec4> ReadFloatSurface( idTestGpu & gpu, idD3D12SceneTarget::surface_t & surface ) {
	const std::vector<uint64> raw = ReadTexels<uint64>( gpu, *surface.resource.Get(), surface.state );
	std::vector<idVec4> texels;
	texels.reserve( raw.size() );
	for ( const uint64 texel : raw ) {
		texels.push_back( HalfTexel( texel ) );
	}
	return texels;
}

/*
	The bracket as idD3D12Context::BeginTracedLights opens it, preExposure 0.5, c = ( 2, 1, 0.5, 0.75 ), every draw
	of the brackets adds c to the scene and a quarter of it to the light target; stripes of 16 columns:

	  0  the scene's 1 before; c twice in the first bracket (a list submitted in between), once in the second
	  1  c once in the first bracket; the second bracket, over the left half, clears it
	  2  nothing in a bracket; 1 added by color.vfp after the first: the scene alone
	  3  c once in the first bracket; outside the second one's rectangle, so it holds
*/
void LightTarget( idTestGpu & gpu ) {
	constexpr int SIZE = idTestRecorder::SIZE;
	constexpr int STRIPE = SIZE / gbufferQuads_t::STRIPES;
	constexpr float PRE_EXPOSURE = 0.5f;
	constexpr uint64 ADD = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	constexpr uint64 REPLACE = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO;
	const idVec4 c( 2.0f, 1.0f, 0.5f, 0.75f );
	const idVec4 white( 1.0f, 1.0f, 1.0f, 1.0f );
	idTestRecorder fixture( gpu, d3d12BufferPlacement_t::UPLOAD );
	if ( !fixture.Ready() ) {
		return;
	}
	const programHandle_t color = fixture.Program( "color" );
	const programHandle_t pair = LightPairProgram( fixture );
	if ( color == programHandle_t::NONE || pair == programHandle_t::NONE ) {
		return;
	}
	const gbufferQuads_t quads;
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	const bufferHandle_t vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.verts ) ),
		quads.verts.data() );
	const bufferHandle_t indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( sizeof( quads.indexes ) ),
		quads.indexes.data() );
	if ( !Check( fixture.scene.Color( true ).resource != nullptr && vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE,
			 va( "the HDR scene and the quads" ) ) ) {
		return;
	}
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	parms.fill( vec4_zero );
	for ( int row = 0; row < 4; row++ ) {
		parms[RENDERPARM_MVPMATRIX_X + row][row] = 1.0f;
	}
	renderLatch_t latch;
	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	drawCall_t dc = {};
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	const auto draw = [&]( int stripe, programHandle_t program, uint64 blend, const idVec4 & rgba ) {
		latch.program = program;
		latch.stateBits = GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | blend;
		parms[RENDERPARM_COLOR] = rgba;
		pipelineKey_t key = {};
		key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
		key.layout = LAYOUT_DRAW_VERT;
		dc.indexOffset = stripe * 6 * static_cast<int>( sizeof( triIndex_t ) );
		fixture.recorder.Draw( latch, key, dc );
	};
	const auto begin = [&]( const D3D12_RECT & rect ) {
		fixture.recorder.EndPass();
		if ( !Check( fixture.scene.EnsureLights(), va( "the light target" ) ) ) {
			return false;
		}
		fixture.scene.ClearLights( gpu.barriers, gpu.List(), rect );
		fixture.recorder.BeginScenePass( "traced lights", d3d12PassTarget_t::LIGHTS );
		return true;
	};
	struct pair_t {
		std::vector<idVec4> scene, lights;
	};
	const auto read = [&]() {
		fixture.recorder.EndPass();
		pair_t texels;
		texels.scene = ReadFloatSurface( gpu, fixture.scene.Color( true ) );
		fixture.NewList();
		texels.lights = ReadFloatSurface( gpu, fixture.scene.Lights() );
		fixture.NewList();
		return texels;
	};
	const auto checkStripe = [&]( const std::vector<idVec4> & texels, int stripe, const idVec4 & expected, const char * what ) {
		if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, va( "%s: read", what ) ) ) {
			return;
		}
		int wrong = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = stripe * STRIPE; column < ( stripe + 1 ) * STRIPE; column++ ) {
				wrong += texels[static_cast<size_t>( row ) * SIZE + column].Compare( expected, 1e-3f ) ? 0 : 1;
			}
		}
		const idVec4 & first = texels[static_cast<size_t>( stripe ) * STRIPE];
		Check( wrong == 0, va( "%s: %d pixels unlike %s (%s)", what, wrong, expected.ToString( 4 ), first.ToString( 4 ) ) );
	};

	fixture.recorder.SetHdr( true, PRE_EXPOSURE );
	clearDesc_t clear = {};
	clear.rect = latch.viewport;
	clear.color = true;
	clear.colorWriteMask = 0xF;
	renderLatch_t clearLatch = latch;
	clearLatch.stateBits = 0;
	fixture.recorder.Clear( clearLatch, clear );
	draw( 0, color, REPLACE, white );
	if ( !begin( { 0, 0, SIZE, SIZE } ) ) {
		return;
	}
	Check( fixture.recorder.Lights(), "the bracket is open" );
	draw( 0, pair, ADD, c );
	fixture.NextList();
	draw( 0, pair, ADD, c );
	draw( 1, pair, ADD, c );
	draw( 3, pair, ADD, c );
	fixture.recorder.EndScenePass();
	draw( 2, color, ADD, white );

	const idVec4 once( c.x * PRE_EXPOSURE, c.y * PRE_EXPOSURE, c.z * PRE_EXPOSURE, c.w );
	const idVec4 quarter( once.x * 0.25f, once.y * 0.25f, once.z * 0.25f, c.w );
	const idVec4 base( PRE_EXPOSURE, PRE_EXPOSURE, PRE_EXPOSURE, 1.0f );
	pair_t texels = read();
	checkStripe( texels.scene, 0, idVec4( base.x + 2.0f * once.x, base.y + 2.0f * once.y, base.z + 2.0f * once.z, 1.0f ), "the scene under two draws of the bracket" );
	// the light target's alpha adds where the scene's goes by MAX (R16: NRD's penumbrae)
	checkStripe( texels.lights, 0, idVec4( 2.0f * quarter.x, 2.0f * quarter.y, 2.0f * quarter.z, 2.0f * c.w ), "the light target under them, across a submit" );
	checkStripe( texels.scene, 1, once, "the scene under one draw" );
	checkStripe( texels.lights, 1, quarter, "the light target under it" );
	checkStripe( texels.scene, 2, base, "a draw after the bracket reaches the scene" );
	checkStripe( texels.lights, 2, vec4_zero, "and not the light target, which the bracket cleared" );
	checkStripe( texels.lights, 3, quarter, "the fourth stripe of the light target" );

	if ( begin( { 0, 0, SIZE / 2, SIZE } ) ) {
		draw( 0, pair, ADD, c );
		fixture.recorder.EndScenePass();
		texels = read();
		checkStripe( texels.scene, 0, idVec4( base.x + 3.0f * once.x, base.y + 3.0f * once.y, base.z + 3.0f * once.z, 1.0f ), "the scene keeps what it had" );
		checkStripe( texels.lights, 0, quarter, "the second bracket starts its rectangle of the light target at zero" );
		checkStripe( texels.lights, 1, vec4_zero, "all of its rectangle" );
		checkStripe( texels.lights, 3, quarter, "and nothing outside it" );
		checkStripe( texels.scene, 3, once, "nor of the scene" );
	}
	if ( begin( { 0, 0, SIZE, SIZE } ) ) {
		fixture.recorder.SetHdr( false, PRE_EXPOSURE );
		Check( !fixture.recorder.Lights(), "the end of the HDR scene ends the bracket" );
	}
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	fixture.buffers.Destroy( vertexBuffer );
	fixture.buffers.Destroy( indexBuffer );
	CheckNoLayerErrors( gpu );
}

// ---- the light clusters (R22) -----------------------------------------------------------------------------------

// Tiles round up, a word per 32 lights and never none, the lights past MAX_LIGHTS in no cluster; the shaders'
// constants are the grid's and the light record's.
void Test_LightClustersGrid() {
	using grid_t = lightClusterGrid_t;
	const grid_t none;
	Check( none.Clusters() == 0 && none.Bytes() == 0 && none.numLights == 0 && none.words == 0, "a grid of nothing has no clusters" );
	const grid_t hd = R_LightClusterGrid( 1280, 720, 248, 3.0f );
	Check( hd.tilesX == 20 && hd.tilesY == 12 && hd.words == 8 && hd.numLights == 248 && hd.nearDepth == 3.0f,
		va( "1280 x 720 with 248 lights: %d x %d tiles, %d words, %d lights", hd.tilesX, hd.tilesY, hd.words, hd.numLights ) );
	Check( hd.Clusters() == 20 * 12 * grid_t::SLICES && hd.Bytes() == 20ull * 12 * grid_t::SLICES * 8 * 4,
		va( "%d clusters of 8 words, %llu bytes", hd.Clusters(), hd.Bytes() ) );
	const grid_t largest = R_LightClusterGrid( 3840, 2160, 100000, 3.0f );
	Check( largest.Clusters() == 60 * 34 * 24 && largest.Bytes() == 25067520ull, va( "4K with every light: %d clusters, %llu bytes", largest.Clusters(), largest.Bytes() ) );

	// width, height, tiles
	constexpr int SIZES[][4] = { { 1, 1, 1, 1 }, { 64, 64, 1, 1 }, { 65, 64, 2, 1 }, { 64, 65, 1, 2 }, { 127, 129, 2, 3 }, { 3840, 2160, 60, 34 } };
	for ( const auto & size : SIZES ) {
		const grid_t grid = R_LightClusterGrid( size[0], size[1], 1, 3.0f );
		Check( grid.tilesX == size[2] && grid.tilesY == size[3] && grid.Clusters() == size[2] * size[3] * grid_t::SLICES,
			va( "%d x %d: %d x %d tiles, not %d x %d", size[0], size[1], grid.tilesX, grid.tilesY, size[2], size[3] ) );
	}
	// lights, those in the clusters, words
	constexpr int LIGHTS[][3] = { { 0, 0, 1 }, { 1, 1, 1 }, { 32, 32, 1 }, { 33, 33, 2 }, { 64, 64, 2 }, { 65, 65, 3 }, { 4095, 4095, 128 }, { 4096, 4096, 128 }, { 4097, 4096, 128 }, { 100000, 4096, 128 } };
	for ( const auto & lights : LIGHTS ) {
		const grid_t grid = R_LightClusterGrid( 64, 64, lights[0], 3.0f );
		Check( grid.numLights == lights[1] && grid.words == lights[2] && grid.Bytes() == static_cast<uint64>( grid_t::SLICES ) * lights[2] * 4,
			va( "%d lights: %d in %d words, not %d in %d", lights[0], grid.numLights, grid.words, lights[1], lights[2] ) );
	}

	const std::optional<idStr> include = ReadDiskText( RepoPath( "base/shaders/include/lightClusters.hlsli" ) );
	const std::optional<idStr> compute = ReadDiskText( RepoPath( "base/shaders/internal/lightClusters.hlsl" ) );
	const auto valueOf = []( const std::optional<idStr> & text, const char * name ) {
		const idStr key = va( "%s = ", name );
		const int at = text ? text->Find( key.c_str() ) : -1;
		return ( at >= 0 ) ? atof( text->c_str() + at + key.Length() ) : -1.0;
	};
	Check( valueOf( include, "LIGHT_CLUSTER_TILE" ) == grid_t::TILE && valueOf( include, "LIGHT_CLUSTER_SLICES" ) == grid_t::SLICES
			&& valueOf( include, "LIGHT_CLUSTER_FAR" ) == grid_t::FAR_DEPTH,
		"lightClusters.hlsli has the grid's tile, slices and far depth" );
	Check( valueOf( compute, "LIGHT_BYTES" ) == sizeof( gpuSceneLight_t ) && valueOf( compute, "LIGHT_BOUNDS" ) == offsetof( gpuSceneLight_t, boundsMin )
			&& offsetof( gpuSceneLight_t, boundsMax ) == offsetof( gpuSceneLight_t, boundsMin ) + 16,
		"lightClusters.hlsl reads the bounds where a light record has them" );
}

// A view of the cluster tests: the eye turned 20 degrees about z, GL's model view and a projection with a jitter.
struct clusterTestView_t {
	rtView_t view;
	idVec3 eye;
	idVec3 forward;
	idVec3 left;
	idVec3 up;

	clusterTestView_t( float nearDepth, float scaleX, float scaleY ) {
		const float yaw = DEG2RAD( 20.0f );
		eye.Set( 10.0f, 20.0f, 30.0f );
		forward.Set( std::cos( yaw ), std::sin( yaw ), 0.0f );
		left.Set( -std::sin( yaw ), std::cos( yaw ), 0.0f );
		up.Set( 0.0f, 0.0f, 1.0f );
		// view x is to the right, y up, z toward the viewer
		float * m = view.worldToView;
		for ( int column = 0; column < 3; column++ ) {
			m[column * 4 + 0] = -left[column];
			m[column * 4 + 1] = up[column];
			m[column * 4 + 2] = -forward[column];
		}
		m[12] = left * eye;
		m[13] = -( up * eye );
		m[14] = forward * eye;
		m[15] = 1.0f;
		float * p = view.viewToClip;
		p[0] = scaleX;
		p[5] = scaleY;
		p[8] = 0.01f;
		p[9] = -0.02f;
		p[10] = -0.999f;
		p[11] = -1.0f;
		p[14] = -2.0f * nearDepth;
	}
	[[nodiscard]] idVec3 Point( float ahead, float toLeft, float above ) const { return eye + forward * ahead + left * toLeft + up * above; }
	// The point a pixel of a viewport sees at a view depth, by the projection's inverse.
	[[nodiscard]] idVec3 Unproject( float x, float y, int width, int height, float depth ) const {
		const float * p = view.viewToClip;
		const float ndcX = x / static_cast<float>( width ) * 2.0f - 1.0f;
		const float ndcY = y / static_cast<float>( height ) * 2.0f - 1.0f;
		return Point( depth, -depth * ( ndcX + p[8] ) / p[0], depth * ( ndcY + p[9] ) / p[5] );
	}
	struct pixel_t {
		double x, y, depth;
	};
	// The pixel of a viewport a world point falls on and its view depth, by the two matrices as GL multiplies them.
	[[nodiscard]] pixel_t Project( const idVec4 & world, int width, int height ) const {
		const float * m = view.worldToView;
		const float * p = view.viewToClip;
		double v[3];
		for ( int row = 0; row < 3; row++ ) {
			v[row] = static_cast<double>( m[row] ) * world.x + static_cast<double>( m[4 + row] ) * world.y + static_cast<double>( m[8 + row] ) * world.z + m[12 + row];
		}
		const double depth = -v[2];
		const double ndcX = ( p[0] * v[0] + p[8] * v[2] ) / depth;
		const double ndcY = ( p[5] * v[1] + p[9] * v[2] ) / depth;
		return { ( ndcX * 0.5 + 0.5 ) * width, ( ndcY * 0.5 + 0.5 ) * height, depth };
	}
};

struct clusterTestBox_t {
	double min[3];
	double max[3];
	double minSize[3]; // of the products a face's corner is the sum of: what a float's rounding is relative to
	double maxSize[3];
};

// The world box of a cluster as internal/lightClusters.hlsl makes it, in doubles. widened: a pixel a side and a
// thousandth of depth more, as there; else the cluster's own eight corners.
[[nodiscard]] clusterTestBox_t ClusterTestBox( const rtView_t & view, const lightClusterGrid_t & grid, int width, int height, int cluster, bool widened ) {
	constexpr double LAST_SLICE_END = 1048576.0;
	const float * m = view.worldToView;
	const float * p = view.viewToClip;
	const int perSlice = grid.tilesX * grid.tilesY;
	const int slice = cluster / perSlice;
	const int tile[2] = { ( cluster % perSlice ) % grid.tilesX, ( cluster % perSlice ) / grid.tilesX };
	const double viewSize[2] = { static_cast<double>( width ), static_cast<double>( height ) };
	const double pixel = widened ? 1.0 : 0.0;
	const double deeper = widened ? 1.001 : 1.0;
	const auto begins = [&grid]( int s ) {
		return grid.nearDepth * std::pow( static_cast<double>( lightClusterGrid_t::FAR_DEPTH ) / grid.nearDepth, static_cast<double>( s ) / lightClusterGrid_t::SLICES );
	};
	const double depths[2] = { ( slice == 0 ) ? 0.0 : begins( slice ) / deeper,
		( slice == lightClusterGrid_t::SLICES - 1 ) ? LAST_SLICE_END : begins( slice + 1 ) * deeper };
	double ndc[2][2]; // of the tile's first and last edge, x and y
	for ( int axis = 0; axis < 2; axis++ ) {
		ndc[0][axis] = ( tile[axis] * lightClusterGrid_t::TILE - pixel ) / viewSize[axis] * 2.0 - 1.0;
		ndc[1][axis] = ( ( tile[axis] + 1 ) * lightClusterGrid_t::TILE + pixel ) / viewSize[axis] * 2.0 - 1.0;
	}
	clusterTestBox_t box = { { 1e30, 1e30, 1e30 }, { -1e30, -1e30, -1e30 }, {}, {} };
	for ( int corner = 0; corner < 8; corner++ ) {
		const double depth = depths[( corner >> 2 ) & 1];
		const double inView[3] = { depth * ( ndc[corner & 1][0] + p[8] ) / p[0], depth * ( ndc[( corner >> 1 ) & 1][1] + p[9] ) / p[5], -depth };
		for ( int row = 0; row < 3; row++ ) {
			// the inverse of a rotation and a translation
			double world = 0.0;
			double size = 0.0;
			for ( int column = 0; column < 3; column++ ) {
				world += static_cast<double>( m[row * 4 + column] ) * ( inView[column] - m[12 + column] );
				size += std::fabs( m[row * 4 + column] ) * ( std::fabs( inView[column] ) + std::fabs( m[12 + column] ) );
			}
			if ( world < box.min[row] ) {
				box.min[row] = world;
				box.minSize[row] = size;
			}
			if ( world > box.max[row] ) {
				box.max[row] = world;
				box.maxSize[row] = size;
			}
		}
	}
	return box;
}

// How far a light's bounds reach into a box: the least of the six differences, each over the size of its two
// numbers. Below 0 they do not meet.
[[nodiscard]] double ClusterTestMeets( const clusterTestBox_t & box, const gpuSceneLight_t & light ) {
	double least = 1e30;
	for ( int axis = 0; axis < 3; axis++ ) {
		const double low = light.boundsMin[axis];
		const double high = light.boundsMax[axis];
		least = Min( least, ( box.max[axis] - low ) / ( 1.0 + box.maxSize[axis] + std::fabs( low ) ) );
		least = Min( least, ( high - box.min[axis] ) / ( 1.0 + box.minSize[axis] + std::fabs( high ) ) );
	}
	return least;
}

// include/lightClusters.hlsli's LightClusterSlice before it is cut to a whole slice.
[[nodiscard]] double ClusterTestSlice( double viewDepth, double nearDepth ) {
	const double slice = std::log2( Max( viewDepth, nearDepth ) / nearDepth ) * lightClusterGrid_t::SLICES / std::log2( lightClusterGrid_t::FAR_DEPTH / nearDepth );
	return std::clamp( slice, 0.0, lightClusterGrid_t::SLICES - 0.5 );
}

[[nodiscard]] gpuSceneLightWrite_t ClusterTestLight( const idVec3 & origin, float radius ) {
	gpuSceneLightWrite_t light;
	memset( &light, 0, sizeof( light ) );
	light.light.origin.Set( origin.x, origin.y, origin.z, 1.0f );
	light.light.boundsMin.Set( origin.x - radius, origin.y - radius, origin.z - radius, 0.0f );
	light.light.boundsMax.Set( origin.x + radius, origin.y + radius, origin.z + radius, 0.0f );
	light.textures[0] = textureHandle_t::NONE;
	light.textures[1] = textureHandle_t::NONE;
	return light;
}

// The clusters over a test GPU: the internal passes, a graph and a GPU scene whose every update is a full one of
// lights alone.
class idTestLightClusters {
public:
	explicit idTestLightClusters( idTestGpu & owner ) : gpu( owner ),
														fixture( owner ),
														computeRoot( owner.device, owner.library ),
														pool( owner.device, owner.graveyard, owner.srvPool, owner.rtvPool ),
														graph( owner.device, owner, owner.barriers, pool, owner.srvPool, owner.rtvPool, fixture.constants, computeRoot ),
														gpuScene( owner.device, owner, owner.graveyard, owner.srvPool, owner.barriers, owner.uploader, owner.textures, owner.samplers ),
														clusters( owner.device, computeRoot, fixture.passes, owner.graveyard, owner.srvPool ) {
	}
	~idTestLightClusters() {
		if ( !gpu.device.IsLost() ) {
			gpu.WaitIdle();
		}
	}
	idTestLightClusters( const idTestLightClusters & ) = delete;
	idTestLightClusters & operator=( const idTestLightClusters & ) = delete;
	[[nodiscard]] bool Ready() const { return fixture.Ready(); }
	[[nodiscard]] bool SetLights( std::span<gpuSceneLightWrite_t> lights ) {
		gpuSceneTestFrame_t frame( 22, ++sequence, true, 4 );
		frame.frame.lights = lights.empty() ? nullptr : lights.data();
		frame.frame.numLights = static_cast<int>( lights.size() );
		fixture.Bind();
		return gpuScene.Update( frame.Update() ) && gpuScene.NumLights() == frame.frame.numLights;
	}
	[[nodiscard]] bool Build( const rtView_t & view, const renderRect_t & viewport ) {
		fixture.Bind();
		return clusters.Build( graph, gpuScene, view, viewport, nullptr );
	}
	// The words of the last Build's clusters; none when there are no lights or they cannot be read.
	[[nodiscard]] std::vector<uint32> Words() {
		const lightClusterGrid_t & grid = clusters.Grid();
		if ( clusters.Buffer() == nullptr || grid.numLights == 0 || grid.Clusters() == 0 ) {
			return {};
		}
		const std::vector<byte> bytes = gpu.Read( *clusters.Buffer(), &clusters.BufferState(), 0, grid.Bytes() );
		std::vector<uint32> words( bytes.size() / 4 );
		memcpy( words.data(), bytes.data(), words.size() * 4 );
		return words;
	}

	idTestGpu & gpu;
	idTestCopies fixture;
	idD3D12ComputeRootSignature computeRoot;
	idD3D12ResourcePool pool;
	idD3D12RenderGraph graph;
	idD3D12GpuScene gpuScene;
	idD3D12LightClusters clusters;
	uint32 sequence = 0;
};

/*
	internal/lightClusters.hlsl against ClusterTestBox, a view of 90 degrees across turned off the world's axes. 40
	lights, so two words: 34 anywhere from before the near plane to beyond FAR_DEPTH, a part of them off the screen, and

	  0   20 units wide, 100 ahead          in the cluster of its centre, in none of the first or the last slice
	  1   200 behind the eye                in no cluster: every corner of every box is ahead of the eye
	  2   5000 to the right                 in none
	  3   20000 ahead, beyond FAR_DEPTH     in the last slice alone
	  34  a unit around the eye             in the first slice alone, in all of it: the eye is a corner of each box
	  37  1e7 around the eye                in every cluster

	A GPU's pow and products differ from a double's in the last bits, so no bound of a light may lie within EDGE of a
	box's face (relative to the sizes of the two): the lights are placed so, and then every bit is the reference's.
*/
void LightClusters( idTestGpu & gpu ) {
	using grid_t = lightClusterGrid_t;
	constexpr float NEAR_DEPTH = 3.0f;
	constexpr double EDGE = 3e-5;
	constexpr int FRONT = 0;
	constexpr int BEHIND = 1;
	constexpr int SIDE = 2;
	constexpr int BEYOND = 3;
	constexpr int AT_EYE = 34;
	constexpr int EVERYWHERE = 37;
	constexpr int LIGHTS = 40;
	idTestLightClusters test( gpu );
	if ( !test.Ready() ) {
		return;
	}
	idD3D12LightClusters & clusters = test.clusters;
	const clusterTestView_t view( NEAR_DEPTH, 1.0f, 1.6f );
	const renderRect_t viewport = { 0, 0, 320, 200 };

	Check( !test.Build( view.view, viewport ) && clusters.Grid().Clusters() == 0, "no clusters of a scene that holds no update" );
	Check( test.SetLights( {} ), "an update without lights" );
	Check( test.Build( view.view, viewport ) && clusters.Grid().numLights == 0 && clusters.Grid().tilesX == 5 && clusters.Grid().tilesY == 4
			&& clusters.Grid().words == 1 && clusters.Grid().nearDepth == NEAR_DEPTH && clusters.Buffer() == nullptr,
		va( "a scene without lights: a grid of %d x %d tiles for %d lights and no buffer", clusters.Grid().tilesX, clusters.Grid().tilesY, clusters.Grid().numLights ) );
	Check( !test.Build( view.view, { 0, 0, 0, 200 } ) && clusters.Grid().Clusters() == 0, "no clusters of no viewport, and the grid is empty" );
	rtView_t flat = view.view;
	flat.viewToClip[14] = 0.0f;
	Check( !test.Build( flat, viewport ) && clusters.Grid().Clusters() == 0, "nor of a projection without a near plane" );

	std::vector<gpuSceneLightWrite_t> lights( LIGHTS );
	idTestRandom random( 24 );
	const auto unit = [&random]() { return static_cast<float>( random.Next() ) / 2147483648.0f; };
	for ( int i = 0; i < LIGHTS; i++ ) {
		const float ahead = 2.0f * std::pow( 6000.0f, unit() );
		const float toLeft = ahead * ( unit() * 2.6f - 1.3f );
		const float above = ahead * ( unit() * 1.6f - 0.8f );
		lights[static_cast<size_t>( i )] = ClusterTestLight( view.Point( ahead, toLeft, above ), 1.0f + ahead * 0.25f * unit() );
	}
	lights[FRONT] = ClusterTestLight( view.Point( 100.0f, 0.0f, 0.0f ), 20.0f );
	lights[BEHIND] = ClusterTestLight( view.Point( -200.0f, 0.0f, 0.0f ), 50.0f );
	lights[SIDE] = ClusterTestLight( view.Point( 100.0f, -5000.0f, 0.0f ), 50.0f );
	lights[BEYOND] = ClusterTestLight( view.Point( 20000.0f, 0.0f, 0.0f ), 100.0f );
	lights[AT_EYE] = ClusterTestLight( view.eye, 1.0f );
	lights[EVERYWHERE] = ClusterTestLight( view.eye, 1e7f );
	if ( !Check( test.SetLights( lights ), "an update of 40 lights" ) ) {
		return;
	}

	// Builds for a viewport and holds every bit against its cluster's box; the words, none when they cannot be read.
	const auto built = [&]( int width, int height ) -> std::vector<uint32> {
		const grid_t want = R_LightClusterGrid( width, height, LIGHTS, NEAR_DEPTH );
		const bool ok = test.Build( view.view, { 0, 0, width, height } );
		const grid_t grid = clusters.Grid();
		if ( !Check( ok && grid.tilesX == want.tilesX && grid.tilesY == want.tilesY && grid.words == 2 && grid.numLights == LIGHTS && grid.nearDepth == NEAR_DEPTH,
				 va( "%d x %d: a grid of %d x %d tiles, %d words, %d lights", width, height, grid.tilesX, grid.tilesY, grid.words, grid.numLights ) ) ) {
			return {};
		}
		const std::vector<uint32> words = test.Words();
		if ( !Check( words.size() * 4 == grid.Bytes(), va( "%d x %d: %zu words are read", width, height, words.size() ) ) ) {
			return {};
		}
		int missed = 0;
		int close = 0;
		int wrong = 0;
		int spare = 0;
		int set = 0;
		idStr first;
		for ( int cluster = 0; cluster < grid.Clusters(); cluster++ ) {
			const clusterTestBox_t own = ClusterTestBox( view.view, grid, width, height, cluster, false );
			const clusterTestBox_t widened = ClusterTestBox( view.view, grid, width, height, cluster, true );
			for ( int light = 0; light < grid.words * 32; light++ ) {
				const bool got = ( ( words[static_cast<size_t>( cluster * grid.words + light / 32 )] >> ( light & 31 ) ) & 1 ) != 0;
				if ( light >= LIGHTS ) {
					spare += got ? 1 : 0;
					continue;
				}
				const gpuSceneLight_t & record = lights[static_cast<size_t>( light )].light;
				const double meets = ClusterTestMeets( widened, record );
				set += got ? 1 : 0;
				missed += ( ClusterTestMeets( own, record ) >= 0.0 && !got ) ? 1 : 0;
				if ( std::fabs( meets ) < EDGE ) {
					close++;
				} else if ( got != ( meets >= 0.0 ) && wrong++ == 0 ) {
					first = va( "light %d %s cluster %d (slice %d), its bounds %g of their size %s the box", light, got ? "is in" : "is not in", cluster,
						cluster / ( grid.tilesX * grid.tilesY ), std::fabs( meets ), ( meets >= 0.0 ) ? "inside" : "outside" );
				}
			}
		}
		printf( "  %d x %d: %d clusters, %d bits\n", width, height, grid.Clusters(), set );
		Check( missed == 0, va( "%d x %d: %d lights are not in a cluster whose own corners' box their bounds meet", width, height, missed ) );
		Check( close == 0, va( "%d x %d: %d bounds lie within %g of a box's face: the test's lights are to avoid that", width, height, close, EDGE ) );
		Check( wrong == 0, va( "%d x %d: %d bits are not the widened box's, the first: %s", width, height, wrong, first.c_str() ) );
		Check( spare == 0, va( "%d x %d: %d bits of lights the table does not hold", width, height, spare ) );
		return words;
	};

	const std::vector<uint32> words = built( viewport.width, viewport.height );
	if ( words.empty() ) {
		return;
	}
	const grid_t grid = clusters.Grid();
	const int perSlice = grid.tilesX * grid.tilesY;
	const auto holds = [&]( int cluster, int light ) { return ( ( words[static_cast<size_t>( cluster * grid.words + light / 32 )] >> ( light & 31 ) ) & 1 ) != 0; };
	struct held_t {
		int count = 0;
		int firstSlice = grid_t::SLICES;
		int lastSlice = -1;
	};
	const auto heldBy = [&]( int light ) {
		held_t held;
		for ( int cluster = 0; cluster < grid.Clusters(); cluster++ ) {
			if ( holds( cluster, light ) ) {
				held.count++;
				held.firstSlice = Min( held.firstSlice, cluster / perSlice );
				held.lastSlice = Max( held.lastSlice, cluster / perSlice );
			}
		}
		return held;
	};
	const held_t everywhere = heldBy( EVERYWHERE );
	Check( everywhere.count == grid.Clusters(), va( "a light around everything is in every cluster (%d of %d)", everywhere.count, grid.Clusters() ) );
	const held_t behind = heldBy( BEHIND );
	Check( behind.count == 0, va( "a light behind the eye is in no cluster (%d, slices %d .. %d)", behind.count, behind.firstSlice, behind.lastSlice ) );
	const held_t side = heldBy( SIDE );
	Check( side.count == 0, va( "a light far to the right is in no cluster (%d, slices %d .. %d)", side.count, side.firstSlice, side.lastSlice ) );
	const held_t beyond = heldBy( BEYOND );
	Check( beyond.count > 0 && beyond.firstSlice == grid_t::SLICES - 1, va( "a light beyond FAR_DEPTH is in the last slice alone (%d, from slice %d)", beyond.count, beyond.firstSlice ) );
	const held_t atEye = heldBy( AT_EYE );
	Check( atEye.count == perSlice && atEye.lastSlice == 0, va( "a light around the eye is in all of the first slice and no other (%d of %d, to slice %d)", atEye.count, perSlice, atEye.lastSlice ) );
	const held_t front = heldBy( FRONT );
	Check( front.count > 0 && front.firstSlice > 0 && front.lastSlice < grid_t::SLICES - 1,
		va( "a light ahead is in neither the first nor the last slice (%d, slices %d .. %d)", front.count, front.firstSlice, front.lastSlice ) );

	// apart from the boxes: a light is in the cluster a reader finds for its centre
	int onScreen = 0;
	int absent = 0;
	for ( int light = 0; light < LIGHTS; light++ ) {
		const clusterTestView_t::pixel_t at = view.Project( lights[static_cast<size_t>( light )].light.origin, viewport.width, viewport.height );
		if ( at.depth < 0.5 || at.x < 0.0 || at.y < 0.0 || at.x >= viewport.width || at.y >= viewport.height ) {
			continue;
		}
		const int slice = static_cast<int>( ClusterTestSlice( at.depth, NEAR_DEPTH ) );
		const int cluster = ( slice * grid.tilesY + static_cast<int>( at.y ) / grid_t::TILE ) * grid.tilesX + static_cast<int>( at.x ) / grid_t::TILE;
		onScreen++;
		if ( !holds( cluster, light ) && absent++ == 0 ) {
			Check( false, va( "light %d at pixel ( %g, %g ), depth %g is not in cluster %d of slice %d", light, at.x, at.y, at.depth, cluster, slice ) );
		}
	}
	Check( onScreen >= 10 && absent == 0,
		va( "%d lights whose centre the view sees, %d not in their centre's cluster", onScreen, absent ) );

	// another viewport is another grid in the same buffer, until it has to grow
	ID3D12Resource * const buffer = clusters.Buffer();
	Check( !built( 130, 70 ).empty() && clusters.Grid().tilesX == 3 && clusters.Grid().tilesY == 2 && clusters.Buffer() == buffer,
		va( "a smaller viewport: %d x %d tiles in the buffer there was", clusters.Grid().tilesX, clusters.Grid().tilesY ) );
	Check( !built( 640, 400 ).empty() && clusters.Grid().tilesX == 10 && clusters.Grid().tilesY == 7 && clusters.Buffer() != nullptr,
		va( "a larger one: %d x %d tiles", clusters.Grid().tilesX, clusters.Grid().tilesY ) );

	// more lights than MAX_LIGHTS: every third around everything, the others behind the eye
	std::vector<gpuSceneLightWrite_t> many( static_cast<size_t>( grid_t::MAX_LIGHTS + 4 ) );
	for ( size_t i = 0; i < many.size(); i++ ) {
		many[i] = ( i % 3 == 0 ) ? lights[EVERYWHERE] : lights[BEHIND];
	}
	if ( Check( test.SetLights( many ) && test.Build( view.view, { 0, 0, 64, 64 } ), "an update of more lights than MAX_LIGHTS and its clusters" ) ) {
		const grid_t capped = clusters.Grid();
		const std::vector<uint32> all = test.Words();
		int wrong = 0;
		for ( size_t i = 0; i < all.size() * 32; i++ ) {
			wrong += ( ( ( all[i / 32] >> ( i & 31 ) ) & 1 ) != 0 ) == ( ( i % static_cast<size_t>( grid_t::MAX_LIGHTS ) ) % 3 == 0 ) ? 0 : 1;
		}
		Check( capped.numLights == grid_t::MAX_LIGHTS && capped.words == grid_t::MAX_LIGHTS / 32 && capped.Clusters() == grid_t::SLICES && all.size() * 4 == capped.Bytes() && wrong == 0,
			va( "%d lights in %d words a cluster, %zu words read, %d bits wrong", capped.numLights, capped.words, all.size(), wrong ) );
	}

	Check( test.SetLights( {} ) && test.Build( view.view, viewport ) && clusters.Grid().numLights == 0 && clusters.Grid().tilesX == 5 && clusters.Grid().words == 1,
		"the lights gone: a grid for none" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	internal/lightClusterDebug.hlsl over a viewport of 128 x 128 at ( 64, 64 ) of a scene of 192 x 192, two tiles each
	way. The depth, by memory row (GL's, as the scene is drawn):

	  rows 64 .. 159, columns 64 .. 127    the middle of slice 10, with a light at the middle of tile ( 0, 0 )
	  rows 64 .. 159, columns 128 .. 191   the middle of slice 13, with three lights at the middle of tile ( 1, 1 )
	  rows 160 .. 191                      the far plane: the last slice, which holds no light

	Every pixel is held against the count the clusters' words give its tile and slice.
*/
void LightClusterDebug( idTestGpu & gpu ) {
	using grid_t = lightClusterGrid_t;
	constexpr float NEAR_DEPTH = 3.0f;
	constexpr int SIZE = 192;
	constexpr int FIRST = 64;
	constexpr int SPLIT_ROW = 160;
	constexpr int SLICE_A = 10;
	constexpr int SLICE_B = 13;
	constexpr uint32 CLEARED = 0xFFFF00FFu;
	constexpr double MAX24 = 16777215.0;
	idTestLightClusters test( gpu );
	if ( !test.Ready() ) {
		return;
	}
	idD3D12LightClusters & clusters = test.clusters;
	idD3D12SceneTarget & scene = test.fixture.scene;
	scene.Create( SIZE, SIZE );
	if ( !Check( scene.Color().resource && scene.Depth().resource && scene.Width() == SIZE, "the scene of the debug view" ) ) {
		return;
	}
	const clusterTestView_t view( NEAR_DEPTH, 1.0f, 1.0f );
	const float * projection = view.view.viewToClip;
	const renderRect_t viewport = { FIRST, FIRST, SIZE - FIRST, SIZE - FIRST };
	const auto middleOf = []( int slice ) { return NEAR_DEPTH * std::pow( grid_t::FAR_DEPTH / NEAR_DEPTH, ( static_cast<float>( slice ) + 0.5f ) / grid_t::SLICES ); };
	// the depth buffer's value of a view depth, as 24 bits hold it
	const auto stored = [&]( float viewDepth ) {
		const double depth = ( projection[14] / viewDepth + 1.0 - projection[10] ) * 0.5;
		return static_cast<float>( std::round( depth * MAX24 ) / MAX24 );
	};
	const float depthA = stored( middleOf( SLICE_A ) );
	const float depthB = stored( middleOf( SLICE_B ) );
	const auto depthAt = [&]( int column, int row ) { return ( row >= SPLIT_ROW ) ? 1.0f : ( ( column < FIRST + grid_t::TILE ) ? depthA : depthB ); };
	// include/lightClusters.hlsli's LightClusterViewDepth
	const auto viewDepthOf = [&]( float depth ) {
		const float denominator = depth * 2.0f - 1.0f + projection[10];
		return ( denominator < -1e-7f ) ? projection[14] / denominator : 2.0f * grid_t::FAR_DEPTH;
	};
	const double sliceA = ClusterTestSlice( viewDepthOf( depthA ), NEAR_DEPTH );
	const double sliceB = ClusterTestSlice( viewDepthOf( depthB ), NEAR_DEPTH );
	if ( !Check( std::fabs( sliceA - ( SLICE_A + 0.5 ) ) < 0.1 && std::fabs( sliceB - ( SLICE_B + 0.5 ) ) < 0.1 && ClusterTestSlice( viewDepthOf( 1.0f ), NEAR_DEPTH ) >= grid_t::SLICES - 1,
			 va( "the depths are the middles of slices %d and %d and the far plane: %g, %g", SLICE_A, SLICE_B, sliceA, sliceB ) ) ) {
		return;
	}

	std::vector<gpuSceneLightWrite_t> lights;
	lights.push_back( ClusterTestLight( view.Unproject( 32.0f, 32.0f, viewport.width, viewport.height, middleOf( SLICE_A ) ), 4.0f ) );
	for ( int i = 0; i < 3; i++ ) {
		lights.push_back( ClusterTestLight( view.Unproject( 96.0f, 96.0f, viewport.width, viewport.height, middleOf( SLICE_B ) ), 6.0f + static_cast<float>( i ) ) );
	}

	const auto clear = [&]() {
		test.fixture.Bind();
		idD3D12SceneTarget::surface_t & color = scene.Color();
		idD3D12SceneTarget::surface_t & depth = scene.Depth();
		gpu.barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Flush();
		ID3D12GraphicsCommandList4 & list = gpu.List();
		const float magenta[4] = { 1.0f, 0.0f, 1.0f, 1.0f };
		list.ClearRenderTargetView( scene.Rtv( false ), magenta, 0, nullptr );
		list.ClearDepthStencilView( scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr );
		const D3D12_RECT left = { FIRST, FIRST, FIRST + grid_t::TILE, SPLIT_ROW };
		const D3D12_RECT right = { FIRST + grid_t::TILE, FIRST, SIZE, SPLIT_ROW };
		list.ClearDepthStencilView( scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, depthA, 0, 1, &left );
		list.ClearDepthStencilView( scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, depthB, 0, 1, &right );
	};
	const auto read = [&]() {
		idD3D12SceneTarget::surface_t & color = scene.Color();
		return ReadTexels<uint32>( gpu, *color.resource.Get(), color.state );
	};
	const auto hue = []( double h, int channel ) {
		const double shifted = h + ( ( channel == 0 ) ? 0.0 : ( ( channel == 1 ) ? 2.0 / 3.0 : 1.0 / 3.0 ) );
		return idMath::ClampFloat( 0.0f, 1.0f, static_cast<float>( std::fabs( ( shifted - std::floor( shifted ) ) * 6.0 - 3.0 ) - 1.0 ) );
	};
	// The view over what clear left, against the words; the pixels of the viewport whose cluster holds no light.
	const auto drawn = [&]( const char * what ) {
		clear();
		const bool ok = test.Build( view.view, viewport );
		const grid_t grid = clusters.Grid();
		if ( !Check( ok && grid.tilesX == 2 && grid.tilesY == 2 && grid.numLights == static_cast<int>( test.gpuScene.NumLights() ), va( "%s: the clusters of the viewport", what ) ) ) {
			return -1;
		}
		clusters.Debug( test.graph, scene, view.view, viewport, nullptr );
		const std::vector<uint32> texels = read();
		const std::vector<uint32> words = test.Words();
		if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE && words.size() * 4 == ( ( grid.numLights > 0 ) ? grid.Bytes() : 0 ), va( "%s: the scene and the words are read", what ) ) ) {
			return -1;
		}
		int outside = 0;
		int wrong = 0;
		int dark = 0;
		int darkWrong = 0;
		int dim = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const uint32 texel = texels[static_cast<size_t>( row * SIZE + column )];
				if ( row < FIRST || column < FIRST ) {
					outside += ( texel != CLEARED ) ? 1 : 0;
					continue;
				}
				const int pixel[2] = { column - FIRST, row - FIRST };
				const int slice = static_cast<int>( ClusterTestSlice( viewDepthOf( depthAt( column, row ) ), NEAR_DEPTH ) );
				const size_t cluster = static_cast<size_t>( ( slice * grid.tilesY + pixel[1] / grid_t::TILE ) * grid.tilesX + pixel[0] / grid_t::TILE );
				int count = 0;
				for ( int word = 0; word < grid.words && !words.empty(); word++ ) {
					count += std::popcount( words[cluster * grid.words + word] );
				}
				const double scale = ( ( ( slice & 1 ) != 0 ) ? 0.8 : 1.0 ) * ( ( pixel[0] % grid_t::TILE == 0 || pixel[1] % grid_t::TILE == 0 ) ? 0.6 : 1.0 );
				bool matches = ( texel >> 24 ) == 255;
				int sum = 0;
				for ( int channel = 0; channel < 3; channel++ ) {
					const double none = ( channel == 2 ) ? 0.04 : 0.02;
					const double want = scale * ( ( count > 0 ) ? hue( ( 1.0 - Min( std::log2( static_cast<double>( count ) ) / 6.0, 1.0 ) ) * ( 2.0 / 3.0 ), channel ) : none );
					const int got = static_cast<int>( ( texel >> ( channel * 8 ) ) & 255 );
					matches &= std::fabs( got - want * 255.0 ) <= 1.5;
					sum += got;
				}
				if ( !matches && wrong++ == 0 ) {
					first = va( "( %d, %d ) of slice %d with %d lights is %08x", column, row, slice, count, texel );
				}
				dark += ( count == 0 ) ? 1 : 0;
				darkWrong += ( count == 0 && ( sum > 21 || texel == CLEARED ) ) ? 1 : 0;
				dim += ( count > 0 && sum < 100 ) ? 1 : 0;
			}
		}
		Check( outside == 0, va( "%s: %d pixels outside the viewport are not what they were", what, outside ) );
		Check( wrong == 0, va( "%s: %d pixels are not their cluster's colour, the first %s", what, wrong, first.c_str() ) );
		Check( darkWrong == 0 && dim == 0, va( "%s: %d pixels of no light are not nearly black, %d of some are", what, darkWrong, dim ) );
		return dark;
	};

	// before any Build there is no grid to show
	clear();
	clusters.Debug( test.graph, scene, view.view, viewport, nullptr );
	int touched = 0;
	for ( const uint32 texel : read() ) {
		touched += ( texel != CLEARED ) ? 1 : 0;
	}
	Check( touched == 0, va( "without clusters the view draws nothing (%d pixels)", touched ) );

	const int inViewport = viewport.width * viewport.height;
	if ( Check( test.SetLights( lights ), "an update of four lights" ) ) {
		const int dark = drawn( "four lights" );
		Check( dark >= viewport.width * ( SIZE - SPLIT_ROW ) && dark < inViewport - 2 * 32 * 32,
			va( "the far plane's pixels hold no light, those about the lights do: %d of %d hold none", dark, inViewport ) );
		// off the tiles' lines: one light in an even slice is blue, three in an odd one a darker cyan, none nearly black
		const std::vector<uint32> texels = read();
		const auto at = [&]( int column, int row ) { return texels.empty() ? 0u : texels[static_cast<size_t>( row * SIZE + column )]; };
		const uint32 one = at( FIRST + 32, FIRST + 32 );
		const uint32 three = at( FIRST + 96, FIRST + 80 );
		const uint32 none = at( FIRST + 32, SPLIT_ROW + 16 );
		Check( one == 0xFFFF0000u, va( "a pixel under one light is blue: %08x", one ) );
		Check( ( three & 0xFFFF ) == 0xCC00u && ( three >> 16 ) >= 0xFFBFu && ( three >> 16 ) <= 0xFFC2u, va( "a pixel under three is cyan, a slice darker: %08x", three ) );
		Check( none == 0xFF080404u, va( "a pixel of the last slice is nearly black: %08x", none ) );
	}
	if ( Check( test.SetLights( {} ), "an update without lights" ) ) {
		const int dark = drawn( "no lights" );
		Check( dark == inViewport, va( "every pixel of the viewport holds no light: %d of %d", dark, inViewport ) );
	}
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// ---- WARP: the acceleration structures of the GPU scene ---------------------------------------------------------

// A frame over idTestRtScene's static buffers: the quad of idTestRayScene (vertices 0-3), a skinned quad (4-7), a
// grid whose BLAS compaction makes smaller (from 8, its indexes after the quad's) and a quad whose st are xy / 4.
struct rtTestFrame_t {
	static constexpr uint32 GRID = 32;
	static constexpr uint32 GRID_FIRST = 8;
	static constexpr uint32 QUAD_FIRST = GRID_FIRST + ( GRID + 1 ) * ( GRID + 1 );
	static constexpr uint32 QUAD_INDEX = 6 + GRID * GRID * 6;
	std::vector<gpuSceneTestWrite_t> writes;
	gpuSceneTestWrites_t sent;
	std::vector<gpuSceneInstance_t> instances;
	gpuSceneFrame_t frame = {};

	rtTestFrame_t( uint32 sequence, bool full, int generation = 1 ) {
		frame.sceneId = 3;
		frame.sequence = sequence;
		frame.base = sequence - 1;
		frame.full = full;
		frame.trace = true;
		frame.staticGeneration = generation;
		frame.geometryCapacity = 64;
		frame.materialCapacity = 64;
	}
	void Write( int index, uint32 firstVertex, uint32 numIndexes, uint32 flags, uint32 numVerts = 4, uint32 firstIndex = 0 ) {
		gpuSceneTestWrite_t & write = writes.emplace_back();
		memset( &write, 0, sizeof( write ) );
		write.index = index;
		write.record.vertexOffset = firstVertex * static_cast<uint32>( sizeof( idDrawVert ) );
		write.record.indexOffset = firstIndex * static_cast<uint32>( sizeof( triIndex_t ) );
		write.record.numIndexes = numIndexes;
		write.record.numVerts = numVerts;
		write.record.flags = flags | gpuSceneGeometry_t::GEO_CASTS_SHADOW; // else the BLAS holds it not opaque
	}
	// 10 and 11 the opaque quad (two entities of one model), 20 the quad not opaque, 30 the skinned quad, 40 the grid.
	void WriteQuads() {
		Write( 10, 0, 6, gpuSceneGeometry_t::GEO_OPAQUE );
		Write( 11, 0, 6, gpuSceneGeometry_t::GEO_OPAQUE );
		Write( 20, 0, 6, 0 );
		Write( 30, 4, 6, gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_SKINNED );
		Write( 40, GRID_FIRST, GRID * GRID * 6, gpuSceneGeometry_t::GEO_OPAQUE, ( GRID + 1 ) * ( GRID + 1 ), 6 );
	}
	gpuSceneInstance_t & Instance( uint32 firstGeometry, uint32 mask, uint64 blasKey, const idVec3 & origin ) {
		gpuSceneInstance_t & instance = instances.emplace_back();
		memset( &instance, 0, sizeof( instance ) );
		instance.transform[0][0] = instance.transform[1][1] = instance.transform[2][2] = 1.0f;
		instance.transform[0][3] = origin.x;
		instance.transform[1][3] = origin.y;
		instance.transform[2][3] = origin.z;
		instance.firstGeometry = firstGeometry;
		instance.numGeometries = 1;
		instance.mask = mask;
		instance.blasKey = blasKey;
		instance.jointBuffer = bufferHandle_t::NONE;
		return instance;
	}
	// idTestRayScene's two instances, then instance 0's model once more, out of every ray's way.
	void AddRayScene( bool withSecond = true ) {
		Instance( 10, gpuSceneInstance_t::MASK_VISIBLE, 0x100, vec3_origin );
		if ( withSecond ) {
			Instance( 20, gpuSceneInstance_t::MASK_SHADOW, 0x200, idVec3( 8.0f, 0.0f, -2.0f ) );
		}
		Instance( 11, gpuSceneInstance_t::MASK_VISIBLE, 0x100, idVec3( 100.0f, 0.0f, 0.0f ) );
	}
	gpuSceneUpdate_t Update( bufferHandle_t vertices, bufferHandle_t indexes, bufferHandle_t frameVertices = bufferHandle_t::NONE,
		bufferHandle_t frameIndexes = bufferHandle_t::NONE ) {
		sent.Into( frame, writes );
		frame.instances = instances.data();
		frame.numInstances = static_cast<int>( instances.size() );
		frame.numGeometries = frame.numInstances;
		return { &frame, vertices, indexes, frameVertices, frameIndexes };
	}
};

class idTestRtScene {
public:
	explicit idTestRtScene( idTestGpu & gpu, uint64 unusedBuilds = idD3D12RayTracing::UNUSED_BUILDS,
		uint64 scratchBudget = idD3D12RayTracing::SCRATCH_BUDGET );
	~idTestRtScene();
	idTestRtScene( const idTestRtScene & ) = delete;
	idTestRtScene & operator=( const idTestRtScene & ) = delete;
	[[nodiscard]] bool Ready() const { return ready; }
	// The update, then the build, as UpdateGpuScene runs them.
	[[nodiscard]] bool Apply( rtTestFrame_t & frame, gpuSceneStats_t & stats );
	void Trace(); // idTestRayScene's rays against the last build's TLAS, executed

	idTestGpu & gpu;
	idTestRayScene rays;
	idD3D12GpuScene gpuScene;
	idD3D12RayTracing rt;
	idD3D12Skinning skinning;
	std::map<int, gpuSceneGeometry_t> held; // the records the updates wrote, by index
	static constexpr uint32 GRID = rtTestFrame_t::GRID;
	static constexpr uint32 GRID_FIRST = rtTestFrame_t::GRID_FIRST;
	std::vector<idDrawVert> vertices;
	bufferHandle_t vertexBuffer = bufferHandle_t::NONE;
	bufferHandle_t indexBuffer = bufferHandle_t::NONE;
	// R27's: the st quad after two vertices and six indexes of something else
	static constexpr uint32 FRAME_FIRST = 2;
	static constexpr uint32 FRAME_INDEX = 6;
	bufferHandle_t frameVertexBuffer = bufferHandle_t::NONE;
	bufferHandle_t frameIndexBuffer = bufferHandle_t::NONE;

private:
	bool ready = false;
};

idTestRtScene::idTestRtScene( idTestGpu & owner, uint64 unusedBuilds, uint64 scratchBudget ) : gpu( owner ),
																							   rays( owner ),
																							   gpuScene( owner.device, owner, owner.graveyard, owner.srvPool, owner.barriers, owner.uploader, owner.textures, owner.samplers ),
																							   rt( owner.device, owner, owner.graveyard, owner.srvPool, owner.barriers, owner.uploader, owner.buffers, unusedBuilds, scratchBudget ),
																							   skinning( owner.device, rays.computeRoot, rays.fixture.passes, owner.graveyard, owner.barriers, owner.srvPool, owner.buffers ) {
	if ( !rays.Ready() ) {
		return;
	}
	rt.CreateDefaults();
	rt.SetSkinning( &skinning );
	// the skinned quad: joint 0 alone, half and half, joint 1 alone, three joints
	constexpr byte JOINTS[4][4] = { { 0, 0, 0, 0 }, { 0, 1, 0, 0 }, { 1, 0, 0, 0 }, { 0, 1, 1, 0 } };
	constexpr byte WEIGHTS[4][4] = { { 255, 0, 0, 0 }, { 128, 127, 0, 0 }, { 255, 0, 0, 0 }, { 64, 96, 95, 0 } };
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	constexpr uint32 QUAD_FIRST = rtTestFrame_t::QUAD_FIRST;
	vertices.resize( QUAD_FIRST + 4 );
	for ( size_t i = 0; i < vertices.size(); i++ ) {
		idDrawVert & vertex = vertices[i];
		vertex.Clear();
		if ( i >= QUAD_FIRST ) {
			vertex.xyz = corners[i - QUAD_FIRST];
			vertex.SetTexCoord( vertex.xyz.x * 0.25f, vertex.xyz.y * 0.25f );
		} else {
			vertex.xyz = ( i < GRID_FIRST ) ? corners[i % 4] : idVec3( static_cast<float>( ( i - GRID_FIRST ) % ( GRID + 1 ) ), static_cast<float>( ( i - GRID_FIRST ) / ( GRID + 1 ) ), 0.0f );
			vertex.SetTexCoord( 0.25f * static_cast<float>( i & 7 ), 0.75f );
		}
		vertex.SetNormal( idVec3( 0.0f, 0.0f, 1.0f ) );
		vertex.SetTangent( idVec3( 1.0f, 0.0f, 0.0f ) );
		vertex.tangent[3] = ( i & 1 ) ? 255 : 0;
		if ( i >= 4 && i < GRID_FIRST ) {
			memcpy( vertex.color, JOINTS[i - 4], 4 );
			memcpy( vertex.color2, WEIGHTS[i - 4], 4 );
		}
	}
	std::vector<triIndex_t> indexes( idTestRayScene::INDEXES.begin(), idTestRayScene::INDEXES.end() );
	for ( uint32 y = 0; y < GRID; y++ ) {
		for ( uint32 x = 0; x < GRID; x++ ) {
			const triIndex_t corner = static_cast<triIndex_t>( y * ( GRID + 1 ) + x );
			for ( const uint32 offset : { 0u, 1u, GRID + 2, 0u, GRID + 2, GRID + 1 } ) {
				indexes.push_back( static_cast<triIndex_t>( corner + offset ) );
			}
		}
	}
	indexes.insert( indexes.end(), idTestRayScene::INDEXES.begin(), idTestRayScene::INDEXES.end() );
	vertexBuffer = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, static_cast<int>( vertices.size() * sizeof( idDrawVert ) ), vertices.data() );
	indexBuffer = gpu.buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC, static_cast<int>( indexes.size() * sizeof( triIndex_t ) ), indexes.data() );
	const std::vector<idDrawVert> frameVertices( vertices.end() - FRAME_FIRST - 4, vertices.end() );
	std::vector<triIndex_t> frameIndexes( FRAME_INDEX, 1 );
	frameIndexes.insert( frameIndexes.end(), idTestRayScene::INDEXES.begin(), idTestRayScene::INDEXES.end() );
	frameVertexBuffer = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::FRAME, static_cast<int>( frameVertices.size() * sizeof( idDrawVert ) ), frameVertices.data() );
	frameIndexBuffer = gpu.buffers.Create( bufferType_t::INDEX, bufferUsage_t::FRAME, static_cast<int>( frameIndexes.size() * sizeof( triIndex_t ) ), frameIndexes.data() );
	ready = Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && frameVertexBuffer != bufferHandle_t::NONE
			&& frameIndexBuffer != bufferHandle_t::NONE,
		"the static and frame buffers" );
}

idTestRtScene::~idTestRtScene() {
	if ( !gpu.device.IsLost() ) {
		gpu.WaitIdle();
	}
	gpu.buffers.Destroy( vertexBuffer );
	gpu.buffers.Destroy( indexBuffer );
	gpu.buffers.Destroy( frameVertexBuffer );
	gpu.buffers.Destroy( frameIndexBuffer );
}

bool idTestRtScene::Apply( rtTestFrame_t & frame, gpuSceneStats_t & stats ) {
	rays.fixture.Bind();
	if ( frame.frame.full ) {
		held.clear();
	}
	for ( const gpuSceneTestWrite_t & write : frame.writes ) {
		held[write.index] = write.record;
	}
	std::vector<skinJob_t> jobs;
	for ( const gpuSceneInstance_t & instance : frame.instances ) {
		for ( uint32 g = 0; instance.jointBuffer != bufferHandle_t::NONE && g < instance.numGeometries; g++ ) {
			const auto found = held.find( static_cast<int>( instance.firstGeometry + g ) );
			if ( found != held.end() ) {
				jobs.push_back( { vertexBuffer, static_cast<int>( found->second.vertexOffset / sizeof( idDrawVert ) ), static_cast<int>( found->second.numVerts ),
					instance.jointBuffer, instance.jointOffset, 0 } );
			}
		}
	}
	static_cast<void>( skinning.Begin( rays.graph, jobs, nullptr ) );
	if ( !gpuScene.Update( frame.Update( vertexBuffer, indexBuffer, frameVertexBuffer, frameIndexBuffer ) ) ) {
		rt.Invalidate();
		stats = {};
		return false;
	}
	if ( !gpuScene.Traces() ) {
		rt.Invalidate();
		stats = {};
		return true;
	}
	return rt.Build( rays.graph, gpuScene, nullptr, stats );
}

void idTestRtScene::Trace() {
	rays.fixture.Bind();
	const uint32 tlas = rt.TlasSrv().index;
	rays.AddTrace( [tlas]( idD3D12GraphContext & ) { return tlas; }, {} );
	rays.graph.Execute();
}

[[nodiscard]] idStr RtStats( const gpuSceneStats_t & stats ) {
	return va( "tlas %d (%d waiting, %d lacking), blas %d (%d built, %d compacted, %llu bytes), skinned %d (%d refitted, %d verts), frame %d (%d verts)",
		stats.tlasInstances, stats.waiting, stats.lacking, stats.blas, stats.built, stats.compacted, stats.blasBytes, stats.skinned, stats.refitted,
		stats.skinnedVerts, stats.frame, stats.frameVerts );
}

// RayQuery's scene out of the GPU scene: the same hits with InstanceID the first record, the instance table, one BLAS
// for two entities of a model, nothing built for the same update again, a delta from the cache, a key two models share.
void RtTlas( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	gpuSceneStats_t stats;
	rtTestFrame_t first( 1, true );
	first.WriteQuads();
	first.AddRayScene();
	Check( scene.Apply( first, stats ) && scene.rt.Valid(), "the first build" );
	Check( stats.tlasInstances == 3 && stats.blas == 2 && stats.built == 2 && stats.waiting == 0 && stats.skinned == 0,
		va( "the first build: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "the first build" );

	constexpr uint32 NO = d3d12RtInstance_t::NOT_SKINNED;
	const std::array<d3d12RtInstance_t, 3> table = { { { 10, 1, NO, 0 }, { 20, 1, NO, 1 }, { 11, 1, NO, 2 } } };
	Check( scene.rt.Instances().size() == table.size() && memcmp( scene.rt.Instances().data(), table.data(), sizeof( table ) ) == 0, "the instance table" );
	const std::vector<byte> onGpu = gpu.Read( *scene.rt.InstanceTable(), &scene.rt.InstanceTableState(), 0, sizeof( table ) );
	Check( onGpu.size() == sizeof( table ) && memcmp( onGpu.data(), table.data(), sizeof( table ) ) == 0, "the instance table on the GPU" );

	const int passes = scene.rays.graph.LastStats().passes;
	Check( scene.Apply( first, stats ) && scene.rays.graph.LastStats().passes == passes, "the same update again builds nothing" );

	// with an instance no ray meets (the weapon), after the others and above the first quad: in the scene's table
	// and in no structure, so the hits stay
	rtTestFrame_t second( 2, false );
	second.AddRayScene();
	second.Instance( 10, 0, 0x100, idVec3( 0.0f, 0.0f, 5.0f ) ).flags = gpuSceneInstance_t::INST_DRAWN | gpuSceneInstance_t::INST_WEAPON;
	Check( scene.Apply( second, stats ) && stats.built == 0 && stats.blas == 2 && stats.tlasInstances == 3 && stats.waiting == 0,
		va( "a delta takes the BLAS from the cache: %s", RtStats( stats ).c_str() ) );
	Check( scene.gpuScene.Instances().size() == 4 && scene.gpuScene.Instances()[3].mask == 0 && scene.rt.Instances().size() == table.size()
			&& memcmp( scene.rt.Instances().data(), table.data(), sizeof( table ) ) == 0,
		va( "an instance of mask 0 is the scene's, not the TLAS's: %d and %d", static_cast<int>( scene.gpuScene.Instances().size() ),
			static_cast<int>( scene.rt.Instances().size() ) ) );
	{
		idD3D12GpuScene::table_t & sceneTable = scene.gpuScene.InstanceTable();
		const gpuSceneInstanceRecord_t want = GpuScene_InstanceRecord( second.instances[3] );
		const std::vector<byte> held = sceneTable.buffer ? gpu.Read( *sceneTable.buffer.Get(), &sceneTable.state, 3 * sizeof( want ), sizeof( want ) ) : std::vector<byte>();
		Check( held.size() == sizeof( want ) && memcmp( held.data(), &want, sizeof( want ) ) == 0 && want.transform[2][3] == 5.0f
				&& ( want.flags & gpuSceneInstance_t::INST_WEAPON ) != 0,
			"and its record is in the scene's instance table" );
	}
	scene.Trace();
	scene.rays.CheckResults( "from the cache" );

	// an update of a view that does not trace applies and builds nothing; the next one that traces builds again
	rtTestFrame_t untraced( 3, false );
	untraced.frame.trace = false;
	untraced.AddRayScene();
	Check( scene.Apply( untraced, stats ) && scene.gpuScene.Valid() && !scene.gpuScene.Traces() && !scene.rt.Valid() && stats.tlasInstances == 0,
		va( "an update that does not trace: %s", RtStats( stats ).c_str() ) );
	rtTestFrame_t traced( 4, false );
	traced.AddRayScene();
	Check( scene.Apply( traced, stats ) && scene.gpuScene.Traces() && scene.rt.Valid() && stats.built == 0 && stats.tlasInstances == 3,
		va( "the one after it traces again, from the cache: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "after an update that does not trace" );

	rtTestFrame_t third( 5, false );
	third.Write( 12, 0, 3, gpuSceneGeometry_t::GEO_OPAQUE );
	third.AddRayScene();
	third.Instance( 12, gpuSceneInstance_t::MASK_VISIBLE, 0x100, idVec3( 200.0f, 0.0f, 0.0f ) );
	Check( scene.Apply( third, stats ) && stats.waiting == 1 && stats.lacking == 0 && stats.tlasInstances == 3 && stats.blas == 2,
		va( "another model under a held key waits: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "one waiting" );

	// what a full update cannot build it lacks, until that is built or gone
	const auto withHeldKey = [&]( uint32 sequence, bool full, bool collides ) {
		rtTestFrame_t frame( sequence, full );
		if ( full ) {
			frame.WriteQuads();
			frame.Write( 12, 0, 3, gpuSceneGeometry_t::GEO_OPAQUE );
		}
		frame.AddRayScene();
		if ( collides ) {
			frame.Instance( 12, gpuSceneInstance_t::MASK_VISIBLE, 0x100, idVec3( 200.0f, 0.0f, 0.0f ) );
		}
		return scene.Apply( frame, stats );
	};
	Check( withHeldKey( 6, true, true ) && stats.waiting == 1 && stats.lacking == 1, va( "a full update lacks it: %s", RtStats( stats ).c_str() ) );
	Check( withHeldKey( 7, false, true ) && stats.waiting == 1 && stats.lacking == 1, va( "and so do the deltas: %s", RtStats( stats ).c_str() ) );
	Check( withHeldKey( 8, false, false ) && stats.waiting == 0 && stats.lacking == 0, va( "until it is gone: %s", RtStats( stats ).c_str() ) );
	Check( withHeldKey( 9, false, true ) && stats.waiting == 1 && stats.lacking == 0, va( "back in a delta, it only waits: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "lacking" );

	// no instance (the editor's uncompiled view): a TLAS of none, which every ray misses, and the scene after it
	for ( uint32 sequence = 10; sequence <= 11; sequence++ ) {
		rtTestFrame_t empty( sequence, true );
		Check( scene.Apply( empty, stats ) && scene.rt.Valid() && stats.tlasInstances == 0 && scene.rt.Instances().empty(),
			va( "a scene without instances, build %u: %s", sequence, RtStats( stats ).c_str() ) );
		scene.Trace();
		const int hits = scene.rays.Hits();
		Check( hits == 0, va( "no ray hits a scene without instances, build %u: %d hits", sequence, hits ) );
	}
	Check( withHeldKey( 12, true, false ) && stats.tlasInstances == 3, va( "the scene after it: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "after a scene without instances" );
	CheckNoLayerErrors( gpu );
}

// idD3D12BlasArena: ranges side by side, a freed one taken again only after the wait for the list open at its stamp,
// free neighbours merged, a buffer of its own past CHUNK, an empty buffer but the first released and its slot reused.
void RtBlasArena( idTestGpu & gpu ) {
	constexpr uint64 CHUNK = idD3D12BlasArena::CHUNK;
	idD3D12BlasArena arena( gpu.device, gpu, gpu.graveyard, L"test blas arena" );
	const auto range = []( const std::optional<idD3D12BlasArena::range_t> & made, uint32 chunk, uint64 offset, uint64 bytes ) {
		return made && made->chunk == chunk && made->offset == offset && made->bytes == bytes;
	};
	const std::optional<idD3D12BlasArena::range_t> first = arena.Allocate( 1000 );
	const std::optional<idD3D12BlasArena::range_t> second = arena.Allocate( 300 );
	Check( range( first, 0, 0, 1024 ) && range( second, 0, 1024, 512 ) && arena.NumBuffers() == 1, "two ranges of one buffer, 256-aligned" );
	if ( !first || !second ) {
		return;
	}
	arena.Free( *first );
	gpu.WaitIdle();
	arena.Retire(); // not stamped: the pass after its last use has not recorded
	arena.Stamp( arena.Frees() );
	arena.Retire();
	Check( range( arena.Allocate( 1000 ), 0, 1536, 1024 ), "a freed range waits for its stamp, then for the list open at it" );
	gpu.WaitIdle();
	arena.Retire();
	Check( range( arena.Allocate( 1000 ), 0, 0, 1024 ), "and is taken again after the wait" );

	const std::optional<idD3D12BlasArena::range_t> whole = arena.Allocate( CHUNK );
	Check( range( whole, 1, 0, CHUNK ) && arena.NumBuffers() == 2, "a range the first buffer cannot hold: a second one" );
	const std::optional<idD3D12BlasArena::range_t> large = arena.Allocate( CHUNK + 1 );
	Check( range( large, 2, 0, CHUNK + 256 ) && arena.NumBuffers() == 3, "one larger than CHUNK: a buffer of its own" );
	if ( !whole || !large ) {
		return;
	}
	arena.Free( *whole );
	arena.Stamp( arena.Frees() );
	gpu.WaitIdle();
	arena.Retire();
	Check( arena.NumBuffers() == 2, va( "an empty buffer is released: %d", arena.NumBuffers() ) );
	Check( range( arena.Allocate( 4096 ), 0, 2560, 4096 ), "the first buffer's free space before a new one" );
	Check( range( arena.Allocate( CHUNK ), 1, 0, CHUNK ) && arena.NumBuffers() == 3, "a new buffer takes the released slot" );

	// every range of the first buffer back: merged into one, it holds CHUNK again
	for ( const idD3D12BlasArena::range_t & back : { *second, idD3D12BlasArena::range_t{ 0, 1536, 1024 }, idD3D12BlasArena::range_t{ 0, 0, 1024 },
			  idD3D12BlasArena::range_t{ 0, 2560, 4096 } } ) {
		arena.Free( back );
	}
	arena.Stamp( arena.Frees() );
	gpu.WaitIdle();
	arena.Retire();
	Check( range( arena.Allocate( CHUNK ), 0, 0, CHUNK ), "freed neighbours merge" );

	// two frees, a stamp with the count between them: the second waits for the next one, so the tail of the large
	// one's buffer (64 KB-aligned) is the only space left
	arena.Free( { 0, 0, 1024 } );
	const uint64 counted = arena.Frees();
	arena.Free( { 0, 1024, 1024 } );
	arena.Stamp( counted );
	gpu.WaitIdle();
	arena.Retire();
	Check( range( arena.Allocate( 1024 ), 0, 0, 1024 ) && range( arena.Allocate( 1024 ), 2, CHUNK + 256, 1024 ), "a stamp takes the frees counted before it" );
	arena.Stamp( arena.Frees() );
	gpu.WaitIdle();
	arena.Retire();
	Check( range( arena.Allocate( 1024 ), 0, 1024, 1024 ), "the other after the stamp that counts it" );
	arena.Drop();
	Check( arena.NumBuffers() == 0, "dropped" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The static BLAS over frames: compacted once a wait has made their sizes readable and never before, dropped with
// their static generation, evicted after unusedBuilds builds without an instance; the hits stay those of RayQuery.
void RtBlasCache( idTestGpu & gpu ) {
	constexpr uint64 UNUSED = 3;
	idTestRtScene scene( gpu, UNUSED );
	if ( !scene.Ready() ) {
		return;
	}
	uint32 sequence = 1;
	gpuSceneStats_t stats;
	const auto apply = [&]( bool full, int generation, bool withSecond ) {
		rtTestFrame_t frame( sequence++, full, generation );
		if ( full ) {
			frame.WriteQuads();
		}
		frame.AddRayScene( withSecond );
		frame.Instance( 40, gpuSceneInstance_t::MASK_VISIBLE, 0x400, idVec3( 300.0f, 0.0f, 0.0f ) );
		return scene.Apply( frame, stats );
	};

	Check( apply( true, 1, true ) && stats.built == 3 && scene.rt.NumUncompacted() == 3, va( "the first build: %s", RtStats( stats ).c_str() ) );
	Check( scene.rt.NumBlasBuffers() == 1, va( "three BLAS in one buffer, not %d", scene.rt.NumBlasBuffers() ) );
	const uint64 builtBytes = stats.blasBytes;
	Check( apply( false, 1, true ) && stats.compacted == 0 && scene.rt.NumUncompacted() == 3,
		va( "no size is read before the wait: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "before the sizes" );
	// WARP's compacted sizes are its built ones: nothing to copy there
	const bool warp = gpu.device.Features().warp;
	Check( apply( false, 1, true ) && stats.built == 0 && scene.rt.NumUncompacted() == 0
			&& ( warp ? stats.blasBytes == builtBytes : ( stats.compacted >= 1 && stats.blasBytes < builtBytes ) ),
		va( "compacted after the wait: %s; %llu bytes built", RtStats( stats ).c_str(), builtBytes ) );
	Check( scene.rt.NumBlasBuffers() == ( warp ? 1 : 2 ), va( "the built and the compacted arena: %d buffers", scene.rt.NumBlasBuffers() ) );
	scene.Trace();
	scene.rays.CheckResults( "compacted" );
	Check( apply( false, 1, true ) && stats.compacted == 0 && stats.built == 0, va( "nothing to do: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "after the compaction" );

	Check( apply( true, 2, true ) && stats.built == 3 && stats.blas == 3 && scene.rt.NumUncompacted() == 3,
		va( "a new static generation builds again: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "a new generation" );

	for ( uint64 unused = 1; unused <= UNUSED + 1; unused++ ) {
		Check( apply( false, 2, false ) && stats.tlasInstances == 3, va( "without the second instance: %s", RtStats( stats ).c_str() ) );
		const int want = ( unused <= UNUSED ) ? 3 : 2;
		Check( stats.blas == want, va( "%llu builds without its instance: %d BLAS, not %d", unused, stats.blas, want ) );
	}
	Check( apply( false, 2, true ) && stats.built == 1 && stats.blas == 3, va( "an evicted BLAS is built again: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	scene.rays.CheckResults( "built again" );
	CheckNoLayerErrors( gpu );

	// A full update builds every BLAS it lacks, whatever the scratch budget: in batches that take the same scratch one
	// after another (a budget of a byte: a batch each). A delta builds up to the budget and the rest waits.
	idTestRtScene batches( gpu, idD3D12RayTracing::UNUSED_BUILDS, 1 );
	if ( !batches.Ready() ) {
		return;
	}
	const idVec3 away( 300.0f, 0.0f, 0.0f );
	rtTestFrame_t whole( 1, true );
	whole.WriteQuads();
	whole.AddRayScene();
	whole.Instance( 40, gpuSceneInstance_t::MASK_VISIBLE, 0x400, away );
	Check( batches.Apply( whole, stats ) && stats.built == 3 && stats.waiting == 0 && stats.tlasInstances == 4,
		va( "a full update leaves nothing waiting: %s", RtStats( stats ).c_str() ) );
	const int barriers = batches.rays.graph.LastStats().barriers;
	batches.Trace();
	batches.rays.CheckResults( "built in batches" );

	const auto delta = [&]( uint32 deltaSequence, bool withWrites ) {
		rtTestFrame_t frame( deltaSequence, false );
		if ( withWrites ) {
			frame.Write( 12, 0, 3, gpuSceneGeometry_t::GEO_OPAQUE );
			frame.Write( 13, rtTestFrame_t::GRID_FIRST, 12, gpuSceneGeometry_t::GEO_OPAQUE, ( rtTestFrame_t::GRID + 1 ) * ( rtTestFrame_t::GRID + 1 ), 6 );
		}
		frame.AddRayScene();
		frame.Instance( 40, gpuSceneInstance_t::MASK_VISIBLE, 0x400, away );
		frame.Instance( 12, gpuSceneInstance_t::MASK_VISIBLE, 0x120, idVec3( 200.0f, 0.0f, 0.0f ) );
		frame.Instance( 13, gpuSceneInstance_t::MASK_VISIBLE, 0x130, idVec3( 400.0f, 0.0f, 0.0f ) );
		return batches.Apply( frame, stats );
	};
	Check( delta( 2, true ) && stats.built == 1 && stats.waiting == 1 && stats.lacking == 0 && stats.tlasInstances == 5,
		va( "a delta builds up to the budget, the rest waits: %s", RtStats( stats ).c_str() ) );
	Check( delta( 3, false ) && stats.built == 1 && stats.waiting == 0 && stats.tlasInstances == 6 && stats.blas == 5,
		va( "and is built by the next: %s", RtStats( stats ).c_str() ) );
	batches.Trace();
	batches.rays.CheckResults( "after the deltas" );

	// the same full update under the usual budget is one batch: the barriers the small budget adds are the batches'
	idTestRtScene one( gpu );
	if ( !one.Ready() ) {
		return;
	}
	rtTestFrame_t again( 1, true );
	again.WriteQuads();
	again.AddRayScene();
	again.Instance( 40, gpuSceneInstance_t::MASK_VISIBLE, 0x400, away );
	Check( one.Apply( again, stats ) && stats.built == 3 && barriers == one.rays.graph.LastStats().barriers + 2,
		va( "three builds in three batches: 2 barriers more than in one (%d, %d)", barriers, one.rays.graph.LastStats().barriers ) );
	CheckNoLayerErrors( gpu );
}

// R26: internal/skin.hlsl against the CPU's skinning of four vertices under mixed weights, with and without the
// joints of the frame before; the jobs it takes and refuses; then the skinned BLAS: a quad its joints move as a
// whole is hit where they put it.
void Skinning( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	std::array<idJointMat, 4> bent; // two joints, then those of the frame before: unbent
	bent[0].SetRotation( idAngles( 0.0f, 30.0f, 0.0f ).ToMat3() );
	bent[0].SetTranslation( idVec3( 1.0f, 2.0f, 0.5f ) );
	bent[1].SetRotation( idAngles( 20.0f, 0.0f, 10.0f ).ToMat3() );
	bent[1].SetTranslation( idVec3( -1.0f, 0.5f, 1.0f ) );
	for ( int i = 2; i < 4; i++ ) {
		bent[i].SetRotation( mat3_identity );
		bent[i].SetTranslation( vec3_origin );
	}
	constexpr int PREVIOUS_ROW = 2 * 3;
	std::array<idJointMat, 2> moved;
	for ( idJointMat & joint : moved ) {
		joint.SetRotation( mat3_identity );
		joint.SetTranslation( idVec3( 12.0f, 0.0f, 1.0f ) );
	}
	const bufferHandle_t bentJoints = gpu.buffers.Create( bufferType_t::JOINT, bufferUsage_t::FRAME, sizeof( bent ), bent.data() );
	const bufferHandle_t movedJoints = gpu.buffers.Create( bufferType_t::JOINT, bufferUsage_t::FRAME, sizeof( moved ), moved.data() );
	if ( !Check( bentJoints != bufferHandle_t::NONE && movedJoints != bufferHandle_t::NONE, "the joint buffers" ) ) {
		return;
	}
	const auto addSkinned = [&]( rtTestFrame_t & frame, bufferHandle_t joints ) {
		gpuSceneInstance_t & instance = frame.Instance( 30, gpuSceneInstance_t::MASK_VISIBLE, 0, vec3_origin );
		instance.skinnedVerts = 4;
		instance.numJoints = 2;
		instance.jointBuffer = joints;
	};
	// the first four skinned vertices against GetSkinnedDrawVert, whose normal and tangent the shader also normalizes;
	// without previous joints the previous position is the position to the bit
	const auto checkVertices = [&]( const char * label, const idJointMat * joints, const idJointMat * previous ) {
		const std::vector<byte> read = gpu.Read( *scene.skinning.Buffer(), &scene.skinning.State(), 0, 4 * SKINNED_VERT_BYTES );
		if ( !Check( read.size() == 4 * SKINNED_VERT_BYTES, va( "%s: the skinned vertices are read", label ) ) ) {
			return;
		}
		for ( int i = 0; i < 4; i++ ) {
			const idDrawVert & source = scene.vertices[4 + i];
			const idDrawVert want = idDrawVert::GetSkinnedDrawVert( source, joints );
			const byte * vertex = &read[i * SKINNED_VERT_BYTES];
			idVec3 position;
			idVec3 normal;
			idVec4 tangent;
			idVec3 before;
			memcpy( position.ToFloatPtr(), vertex + SKINNEDVERT_XYZ_OFFSET, sizeof( position ) );
			memcpy( normal.ToFloatPtr(), vertex + SKINNEDVERT_NORMAL_OFFSET, sizeof( normal ) );
			memcpy( tangent.ToFloatPtr(), vertex + SKINNEDVERT_TANGENT_OFFSET, sizeof( tangent ) );
			memcpy( before.ToFloatPtr(), vertex + SKINNEDVERT_PREV_OFFSET, sizeof( before ) );
			idJointMat accum;
			idJointMat::Mul( accum, joints[source.color[0]], source.color2[0] * ( 1.0f / 255.0f ) );
			for ( int j = 1; j < 4; j++ ) {
				idJointMat::Mad( accum, joints[source.color[j]], source.color2[j] * ( 1.0f / 255.0f ) );
			}
			idVec3 wantNormal = accum * source.GetNormal();
			idVec3 wantTangent = accum * source.GetTangent();
			wantNormal.Normalize();
			wantTangent.Normalize();
			bool directions = idMath::Fabs( tangent.w - source.tangent[3] / 255.0f ) < 1e-6f;
			for ( int c = 0; c < 3; c++ ) {
				directions &= idMath::Fabs( normal[c] * 2.0f - 1.0f - wantNormal[c] ) < 1e-4f && idMath::Fabs( tangent[c] * 2.0f - 1.0f - wantTangent[c] ) < 1e-4f;
			}
			const bool moves = ( previous != nullptr ) ? before.Compare( idDrawVert::GetSkinnedDrawVert( source, previous ).xyz, 1e-5f )
													   : memcmp( vertex + SKINNEDVERT_PREV_OFFSET, vertex + SKINNEDVERT_XYZ_OFFSET, sizeof( before ) ) == 0;
			const bool same = position.Compare( want.xyz, 1e-5f ) && memcmp( vertex + SKINNEDVERT_ST_OFFSET, source.st, sizeof( source.st ) ) == 0 && directions
				&& memcmp( vertex + SKINNEDVERT_COLOR_OFFSET, source.color, 4 ) == 0 && memcmp( vertex + SKINNEDVERT_COLOR2_OFFSET, source.color2, 4 ) == 0;
			Check( same && moves, va( "%s, vertex %d: ( %g %g %g ) before ( %g %g %g ), normal ( %g %g %g ); the CPU's ( %g %g %g ), ( %g %g %g )", label, i, position.x, position.y, position.z, before.x, before.y, before.z, normal.x * 2.0f - 1.0f, normal.y * 2.0f - 1.0f, normal.z * 2.0f - 1.0f, want.xyz.x, want.xyz.y, want.xyz.z, wantNormal.x, wantNormal.y, wantNormal.z ) );
		}
	};

	gpuSceneStats_t stats;
	rtTestFrame_t first( 1, true );
	first.WriteQuads();
	addSkinned( first, bentJoints );
	Check( scene.Apply( first, stats ) && stats.skinned == 1 && stats.refitted == 0 && stats.skinnedVerts == 4 && stats.tlasInstances == 1 && stats.blas == 0
			&& scene.rt.NumOwnBlas() == 1,
		va( "a skinned instance, its BLAS built: %s", RtStats( stats ).c_str() ) );
	Check( scene.rt.Instances().size() == 1 && scene.rt.Instances()[0].skinnedOffset == 0, "its vertices first in the skinned ones" );
	checkVertices( "bent", bent.data(), nullptr );

	// a geometry under the same joints once, one of no vertices never; the previous joints' row
	const skinJob_t bentJob = { scene.vertexBuffer, 4, 4, bentJoints, 0, PREVIOUS_ROW };
	const std::array<skinJob_t, 3> jobs = { bentJob, skinJob_t{ scene.vertexBuffer, 0, 0, bentJoints, 0, 0 }, bentJob };
	scene.rays.fixture.Bind();
	Check( scene.skinning.Begin( scene.rays.graph, jobs, nullptr ) && scene.skinning.NumVerts() == 4 && scene.skinning.Find( scene.vertexBuffer, 4, bentJoints, 0 ) == 0u
			&& !scene.skinning.Find( scene.vertexBuffer, 4, bentJoints, 48 ) && !scene.skinning.Find( scene.vertexBuffer, 0, bentJoints, 0 ),
		va( "a job twice: 4 vertices, not %d, found by its key alone", scene.skinning.NumVerts() ) );
	checkVertices( "bent, unbent before", bent.data(), bent.data() + 2 );

	rtTestFrame_t second( 2, false );
	addSkinned( second, movedJoints );
	// staggered by record 30: one refit, then built again every SKINNED_REBUILD builds
	Check( scene.Apply( second, stats ) && stats.skinned == 1 && stats.refitted == 1 && scene.rt.NumOwnBlas() == 1,
		va( "skinned again, its BLAS refitted: %s", RtStats( stats ).c_str() ) );
	checkVertices( "moved", moved.data(), nullptr );
	scene.Trace();
	const std::vector<byte> read = gpu.Read( *scene.rays.results.Get(), &scene.rays.resultsState, 0, idTestRayScene::BYTES );
	if ( Check( read.size() == idTestRayScene::BYTES, "the results are read" ) ) {
		int wrong = 0;
		int hits = 0;
		for ( uint32 y = 0; y < idTestRayScene::HEIGHT; y++ ) {
			for ( uint32 x = 0; x < idTestRayScene::WIDTH; x++ ) {
				uint32 got[8];
				memcpy( got, &read[( y * idTestRayScene::WIDTH + x ) * 32], sizeof( got ) );
				const float lx = x + 0.25f - 12.0f;
				const float oy = ( y & 3 ) + 0.75f;
				const bool hit = x >= 12;
				float t;
				memcpy( &t, &got[3], sizeof( t ) );
				const bool right = ( got[7] != 0 ) == hit && ( !hit || ( got[0] == 30 && got[1] == 0 && got[2] == ( ( oy < lx ) ? 0u : 1u ) && idMath::Fabs( t - 9.0f ) < 1e-4f ) );
				wrong += right ? 0 : 1;
				hits += ( got[7] != 0 ) ? 1 : 0;
			}
		}
		Check( wrong == 0 && hits == 32, va( "the moved quad: %d rays wrong, %d hits, not 32", wrong, hits ) );
	}
	gpu.WaitIdle();
	gpu.buffers.Destroy( bentJoints );
	scene.rays.fixture.Bind();
	Check( !scene.skinning.Begin( scene.rays.graph, std::span( &bentJob, 1 ), nullptr ) && !scene.skinning.Valid(),
		"a job whose joint buffer is gone: none skinned" );
	const std::array<skinJob_t, 2> mixed = { bentJob, skinJob_t{ scene.vertexBuffer, 4, 4, movedJoints, 0, 0 } };
	scene.rays.fixture.Bind();
	Check( scene.skinning.Begin( scene.rays.graph, mixed, nullptr ) && scene.skinning.NumVerts() == 4 && !scene.skinning.Find( scene.vertexBuffer, 4, bentJoints, 0 )
			&& scene.skinning.Find( scene.vertexBuffer, 4, movedJoints, 0 ) == 0u,
		va( "beside a good job: that one alone skinned, %d vertices", scene.skinning.NumVerts() ) );
	rtTestFrame_t third( 3, false );
	addSkinned( third, movedJoints );
	Check( scene.Apply( third, stats ) && stats.skinned == 1 && stats.refitted == 0 && scene.skinning.Valid(),
		va( "and skinned from the next jobs, its BLAS built again: %s", RtStats( stats ).c_str() ) );
	int refits = 0;
	int lastBuild = 0;
	for ( int n = 1; n <= idD3D12RayTracing::SKINNED_REBUILD; n++ ) {
		rtTestFrame_t next( 3 + n, false );
		addSkinned( next, movedJoints );
		if ( scene.Apply( next, stats ) && stats.skinned == 1 ) {
			refits += stats.refitted;
			lastBuild = ( stats.refitted == 0 ) ? n : lastBuild;
		}
	}
	Check( refits == idD3D12RayTracing::SKINNED_REBUILD - 1 && lastBuild == idD3D12RayTracing::SKINNED_REBUILD,
		va( "then %d refits, not %d, and a build on the %dth build", refits, idD3D12RayTracing::SKINNED_REBUILD - 1, lastBuild ) );
	scene.rt.Invalidate();
	rtTestFrame_t afterGap( 4 + idD3D12RayTracing::SKINNED_REBUILD, false );
	addSkinned( afterGap, movedJoints );
	Check( scene.Apply( afterGap, stats ) && stats.skinned == 1 && stats.refitted == 0,
		va( "after an update that built nothing, built again: %s", RtStats( stats ).c_str() ) );
	scene.Trace();
	gpu.WaitIdle();
	gpu.buffers.Destroy( movedJoints );
	CheckNoLayerErrors( gpu );
}

// Rays through include/raytracing.hlsli: per ray 32 dwords (hit, record, t, front face; position, instance index;
// normal; face normal, area; the diffuse's uv, footprint; RtDiffuse, its alpha; specular; RtOccluded for a surface that
// is not local and for a local one, RtShadowMask of both), then the record DUMP_RECORD: what RtLoadGeometry read of
// its gpuSceneGeometry_t and, after it, of its gpuSceneMaterial_t, each field where the struct has it.
constexpr const char * RT_HIT_COMPUTE =
	"#define RT_PBR 1\n"
	"#include \"../include/raytracing.hlsli\"\n"
	"cbuffer Parms : register( b0 ) { uint results; uint tlas; uint records; uint instances; uint vertices; uint indexes;\n"
	"	uint skinned; uint linearSampler; uint dumpRecord; uint materials; uint frameVertices; uint frameIndexes; };\n"
	"%s"
	"[numthreads( 16, 1, 1 )]\n"
	"void CSMain( uint3 id : SV_DispatchThreadID ) {\n"
	"	RWByteAddressBuffer output = ResourceDescriptorHeap[results];\n"
	"	RtHeap heap;\n"
	"	heap.tlas = tlas; heap.records = records; heap.materials = materials; heap.instances = instances;\n"
	"	heap.vertices = vertices; heap.indexes = indexes; heap.skinned = skinned;\n"
	"	heap.frameVertices = frameVertices; heap.frameIndexes = frameIndexes;\n"
	"	if ( id.x == RAYS ) {\n"
	"		const RtGeometry g = RtLoadGeometry( heap, dumpRecord );\n"
	"		const uint at = RAYS * 128;\n"
	"		output.Store4( at, uint4( g.vertexOffset, g.indexOffset, g.numIndexes, g.numVerts ) );\n"
	"		output.Store4( at + 16, uint4( g.flags, g.skinnedOffset, 0, 0 ) );\n"
	"		const uint m = at + RT_GEOMETRY_BYTES;\n"
	"		for ( uint zero = 0; zero < RT_MATERIAL_BYTES; zero += 16 ) { output.Store4( m + zero, uint4( 0, 0, 0, 0 ) ); }\n"
	"		output.Store( m, g.materialFlags );\n"
	"		output.Store4( m + 16, uint4( g.textures[0], g.textures[1], g.textures[2], g.textures[3] ) );\n"
	"		output.Store3( m + 32, uint3( g.textures[4], g.roughnessMap, g.metalnessMap ) );\n"
	"		for ( uint c = 0; c < 3; c++ ) { output.Store4( m + 112 + c * 16, asuint( g.colors[c] ) ); }\n"
	"		for ( uint t = 0; t < RT_TEXTURES; t++ ) {\n"
	"			output.Store4( m + 160 + t * 32, asuint( g.matrices[t][0] ) );\n"
	"			output.Store4( m + 176 + t * 32, asuint( g.matrices[t][1] ) );\n"
	"		}\n"
	"		output.Store4( m + 320, asuint( g.alphaTest ) );\n"
	"		return;\n"
	"	}\n"
	"	if ( id.x > RAYS ) { return; }\n"
	"	RayDesc ray;\n"
	"	ray.Origin = ORIGINS[id.x].xyz;\n"
	"	ray.Direction = DIRECTIONS[id.x].xyz;\n"
	"	ray.TMin = DIRECTIONS[id.x].w;\n"
	"	ray.TMax = 100.0;\n"
	"	const float spread = ORIGINS[id.x].w;\n"
	"	const RtHit hit = RtTrace( heap, ray, RT_MASK_VISIBLE, spread, linearSampler );\n"
	"	const uint at = id.x * 128;\n"
	"	output.Store4( at, uint4( hit.hit ? 1 : 0, hit.record, asuint( hit.t ), hit.frontFace ? 1 : 0 ) );\n"
	"	const uint localMask = RtShadowMask( RT_GEO_NO_SELF_SHADOW );\n"
	"	output.Store4( at + 112, uint4( RtOccluded( heap, ray.Origin, ray.Direction, ray.TMax, 0.01, linearSampler, RtShadowMask( 0 ) ) ? 1 : 0,\n"
	"		RtOccluded( heap, ray.Origin, ray.Direction, ray.TMax, 0.01, linearSampler, localMask ) ? 1 : 0, RtShadowMask( 0 ), localMask ) );\n"
	"	if ( !hit.hit ) { return; }\n"
	"	const RtGeometry g = RtLoadGeometry( heap, hit.record );\n"
	"	const RtSurface s = RtSurfaceOf( heap, g, hit.instanceIndex, hit.primitive, hit.barycentrics, hit.objectToWorld, hit.worldToObject );\n"
	"	const float footprint = RtFootprint( hit.t, spread, ray.Direction, s.faceNormal );\n"
	"	const float4 diffuse = RtSample( g, RT_TEXTURE_DIFFUSE, s, footprint, linearSampler );\n"
	"	output.Store4( at + 16, uint4( asuint( s.position ), hit.instanceIndex ) );\n"
	"	output.Store4( at + 32, uint4( asuint( s.normal ), 0 ) );\n"
	"	output.Store4( at + 48, uint4( asuint( s.faceNormal ), asuint( s.worldArea ) ) );\n"
	"	output.Store4( at + 64, uint4( asuint( RtTexCoord( g, RT_TEXTURE_DIFFUSE, s ) ), asuint( footprint ), 0 ) );\n"
	"	output.Store4( at + 80, asuint( float4( RtDiffuse( g, s, footprint, linearSampler ), diffuse.a ) ) );\n"
	"	output.Store4( at + 96, asuint( RtSample( g, RT_TEXTURE_SPECULAR, s, footprint, linearSampler ) ) );\n"
	"}\n";

/*
	idTestRtScene's quads under fourteen instances; every quad's vertex normals are +z, and the side Doom 3 draws faces -z.
	Records 10 to 52 are two-sided:

	  0  record 10   the quad at the origin
	  1  record 30   the skinned quad, moved by ( 2, 0, 0 ) by its joints and by ( 10, 0, 1 ) by its instance
	  2  record 11   the quad turned upright at ( 50, 5, 0 ): y up to z, its drawn side +y
	  3  record 50   the st quad at ( 20, 0, 0 ): a 4 x 4 diffuse under a swapped stage matrix, a specular of a colour per mip
	  4  record 51   the st quad at ( 30, 0, 0 ), alpha-tested: alpha 0 left of x = 2, 1 right of it
	  5  record 52   the same at ( 40, 0, 0 ) under a colour alpha of 0.25, which no texel passes
	  6  record 53   at ( 60, 0, 0 ), one-sided and tested as 51: the ray culls its back face
	  7  record 55   the one-sided quad at ( 70, 0, 0 ), opaque: the same
	  8  record 54   at ( 60, 0, 0 ) as 6, the two-sided surface of the same entity, tested as 52: it culls nothing
	  9  record 56   two-sided and opaque at ( 72, 0, -1 ), half under 7: hit from both sides, through 7's back face

	Instances 0 to 9 are only seen. Record 56 once more per mask, at x = 80, 90, 100 and 110: a caster that is not local
	(every shadow ray meets it), a local one (not the shadow rays of a local surface), a noShadow entity (no shadow ray),
	and a hull, which only the shadow rays meet (RtTrace misses it). Record 55, one-sided, as an entity the view does
	not draw at x = 120: a shadow ray stops at the side Doom 3 draws, the side that faces away from the light it goes
	to, and passes the other. The st quad out of the frame's buffers (R27): its vertices and indexes at x = 130 (57),
	its vertices over the static indexes at x = 140 (58).
*/
void RtHit( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	struct ray_t {
		idVec3 origin;
		idVec3 direction;
		float spread;
		int instance; // -1: a miss
		uint32 record;
		float t;
		float tMin = 0.0f;
		bool shadowed = false;		// RtOccluded for a surface that is not local
		bool shadowedLocal = false; // and for a local one
	};
	const idVec3 down( 0.0f, 0.0f, -1.0f );
	const idVec3 up( 0.0f, 0.0f, 1.0f );
	const std::array<ray_t, 27> rays = { {
		{ idVec3( 1.25f, 0.75f, 10.0f ), down, 0.001f, 0, 10, 10.0f },
		{ idVec3( 13.25f, 0.75f, 10.0f ), down, 0.001f, 1, 30, 9.0f },
		{ idVec3( 51.25f, -5.0f, 0.75f ), idVec3( 0.0f, 1.0f, 0.0f ), 0.001f, 2, 11, 10.0f },
		{ idVec3( 51.25f, 15.0f, 0.75f ), idVec3( 0.0f, -1.0f, 0.0f ), 0.001f, 2, 11, 10.0f },
		{ idVec3( 22.5f, 1.5f, 10.0f ), down, 0.001f, 3, 50, 10.0f }, // level 0: texel ( 2, 1 ), the specular's red
		{ idVec3( 22.5f, 1.5f, 10.0f ), down, 0.2f, 3, 50, 10.0f },	  // a footprint of 2 texels: green
		{ idVec3( 22.5f, 1.5f, 10.0f ), down, 0.4f, 3, 50, 10.0f },	  // 4 texels: blue
		{ idVec3( 31.0f, 0.5f, 10.0f ), down, 0.001f, -1, 0, 0.0f },  // alpha 0
		{ idVec3( 33.0f, 0.5f, 10.0f ), down, 0.001f, 4, 51, 10.0f }, // alpha 1
		{ idVec3( 43.0f, 0.5f, 10.0f ), down, 0.001f, -1, 0, 0.0f },  // alpha 1 × 0.25
		{ idVec3( -50.0f, -50.0f, 10.0f ), down, 0.001f, -1, 0, 0.0f },
		// from a TMin on, as the primary rays start at the near plane: t counts from the origin all the same
		{ idVec3( 1.25f, 0.75f, 10.0f ), down, 0.001f, 0, 10, 10.0f, 2.0f },
		{ idVec3( 33.0f, 0.5f, 10.0f ), down, 0.001f, 4, 51, 10.0f, 2.0f }, // a committed non-opaque hit
		// the back faces of one-sided quads are missed, as the raster culls them
		{ idVec3( 63.0f, 0.5f, 10.0f ), down, 0.001f, -1, 0, 0.0f },
		{ idVec3( 63.0f, 0.5f, -10.0f ), up, 0.001f, 6, 53, 10.0f },
		{ idVec3( 71.0f, 0.5f, 10.0f ), down, 0.001f, -1, 0, 0.0f },
		{ idVec3( 71.0f, 0.5f, -10.0f ), up, 0.001f, 7, 55, 10.0f },
		// an opaque back face never reaches the candidate loop: its instance has to cull it, the two-sided one's not
		{ idVec3( 73.0f, 0.5f, 10.0f ), down, 0.001f, 9, 56, 11.0f },
		{ idVec3( 75.0f, 0.5f, -10.0f ), up, 0.001f, 9, 56, 9.0f },
		// the masks: who sees an instance and whose shadow rays it stops
		{ idVec3( 81.0f, 0.5f, 10.0f ), down, 0.001f, 10, 56, 10.0f, 0.0f, true, true },
		{ idVec3( 91.0f, 0.5f, 10.0f ), down, 0.001f, 11, 56, 10.0f, 0.0f, true, false },
		{ idVec3( 101.0f, 0.5f, 10.0f ), down, 0.001f, 12, 56, 10.0f },
		{ idVec3( 111.0f, 0.5f, 10.0f ), down, 0.001f, -1, 0, 0.0f, 0.0f, true, true },
		// a one-sided caster: its back passes the shadow rays, its drawn side stops them
		{ idVec3( 121.0f, 0.5f, 10.0f ), down, 0.001f, -1, 0, 0.0f },
		{ idVec3( 121.0f, 0.5f, -10.0f ), up, 0.001f, -1, 0, 0.0f, 0.0f, true, true },
		{ idVec3( 131.25f, 0.75f, 10.0f ), down, 0.001f, 15, 57, 10.0f },
		{ idVec3( 141.25f, 0.75f, 10.0f ), down, 0.001f, 16, 58, 10.0f },
	} };
	constexpr size_t INSTANCES = 17;
	std::array<idMat3, INSTANCES> axes;
	axes.fill( mat3_identity );
	axes[2] = idMat3( 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f );
	// the skinned quad: its joints move it by skinOffset, its instance by the rest of ( 12, 0, 1 )
	const idVec3 skinOffset( 2.0f, 0.0f, 0.0f );
	const std::array<idVec3, INSTANCES> origins = { vec3_origin, idVec3( 10.0f, 0.0f, 1.0f ), idVec3( 50.0f, 5.0f, 0.0f ), idVec3( 20.0f, 0.0f, 0.0f ),
		idVec3( 30.0f, 0.0f, 0.0f ), idVec3( 40.0f, 0.0f, 0.0f ), idVec3( 60.0f, 0.0f, 0.0f ), idVec3( 70.0f, 0.0f, 0.0f ),
		idVec3( 60.0f, 0.0f, 0.0f ), idVec3( 72.0f, 0.0f, -1.0f ), idVec3( 80.0f, 0.0f, 0.0f ), idVec3( 90.0f, 0.0f, 0.0f ),
		idVec3( 100.0f, 0.0f, 0.0f ), idVec3( 110.0f, 0.0f, 0.0f ), idVec3( 120.0f, 0.0f, 0.0f ), idVec3( 130.0f, 0.0f, 0.0f ), idVec3( 140.0f, 0.0f, 0.0f ) };
	// as the instance's transform rows: idMat3 * idVec3 would take the transpose
	const auto place = [&]( int instance, const idVec3 & point ) {
		const idMat3 & m = axes[instance];
		const idVec3 skinned = point + ( ( instance == 1 ) ? skinOffset : vec3_origin );
		return idVec3( m[0] * skinned, m[1] * skinned, m[2] * skinned ) + origins[instance];
	};

	// the shader's rays out of the same table
	idStr table = va( "static const uint RAYS = %d;\nstatic const float4 ORIGINS[RAYS] = {\n", static_cast<int>( rays.size() ) );
	for ( const ray_t & ray : rays ) {
		table += va( "	float4( %.9g, %.9g, %.9g, %.9g ),\n", ray.origin.x, ray.origin.y, ray.origin.z, ray.spread );
	}
	table += "};\nstatic const float4 DIRECTIONS[RAYS] = {\n";
	for ( const ray_t & ray : rays ) {
		table += va( "	float4( %.9g, %.9g, %.9g, %.9g ),\n", ray.direction.x, ray.direction.y, ray.direction.z, ray.tMin );
	}
	table += "};\n";
	d3d12HlslSource_t source;
	source.name = "test_rthit";
	source.path = "shaders/internal/test_rthit.hlsl";
	source.text = va( RT_HIT_COMPUTE, table.c_str() );
	const auto built = scene.rays.fixture.hlslCompiler.Build( source, shaderStageType_t::COMPUTE, hlslParms_t::ANY );
	if ( !Check( built.has_value(), built ? "" : built.error().c_str() ) ) {
		return;
	}
	const d3d12ComputePipeline_t pipeline = D3D12_CreateComputePipeline( gpu.device, scene.rays.computeRoot, built->code, built->reflection, L"test rt hit" );

	// diffuse: texel ( x, y ) = ( 40 + 50x, 30 + 60y, 200 ); specular: a mip red, green, blue; alpha: by column 0, 1
	const textureHandle_t diffuse = gpu.textures.Create( Opts( FMT_RGBA8, 4, 4, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test rt diffuse" );
	const textureHandle_t specular = gpu.textures.Create( Opts( FMT_RGBA8, 4, 4, 3 ), textureRole_t::SAMPLED, POINT_CLAMP, "test rt specular" );
	const textureHandle_t alpha = gpu.textures.Create( Opts( FMT_RGBA8, 2, 2, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test rt alpha" );
	const uint32 linearSampler = gpu.samplers.Acquire( D3D12_PackSampler( { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::REPEAT, 1.0f, 0.0f } ) );
	if ( !Check( pipeline && diffuse != textureHandle_t::NONE && specular != textureHandle_t::NONE && alpha != textureHandle_t::NONE,
			 "the pipeline and the textures" ) ) {
		return;
	}
	std::array<byte, 4 * 4 * 4> texels;
	for ( int i = 0; i < 16; i++ ) {
		texels[i * 4 + 0] = static_cast<byte>( 40 + 50 * ( i % 4 ) );
		texels[i * 4 + 1] = static_cast<byte>( 30 + 60 * ( i / 4 ) );
		texels[i * 4 + 2] = 200;
		texels[i * 4 + 3] = 255;
	}
	gpu.textures.Upload( diffuse, 0, 0, 4, 4, texels.data(), 0 );
	for ( int level = 0; level < 3; level++ ) {
		std::array<byte, 4 * 4 * 4> solid = {};
		for ( int i = 0; i < 16; i++ ) {
			solid[i * 4 + level] = 255;
			solid[i * 4 + 3] = 255;
		}
		gpu.textures.Upload( specular, level, 0, 4 >> level, 4 >> level, solid.data(), 0 );
	}
	const std::array<byte, 2 * 2 * 4> holes = { 255, 255, 255, 0, 255, 255, 255, 255, 255, 255, 255, 0, 255, 255, 255, 255 };
	gpu.textures.Upload( alpha, 0, 0, 2, 2, holes.data(), 0 );

	std::array<idJointMat, 2> moved;
	for ( idJointMat & joint : moved ) {
		joint.SetRotation( mat3_identity );
		joint.SetTranslation( skinOffset );
	}
	const bufferHandle_t joints = gpu.buffers.Create( bufferType_t::JOINT, bufferUsage_t::FRAME, sizeof( moved ), moved.data() );

	rtTestFrame_t frame( 1, true );
	frame.WriteQuads();
	const auto writeQuad = [&]( int index, uint32 flags ) -> gpuSceneTestWrite_t & {
		frame.Write( index, rtTestFrame_t::QUAD_FIRST, 6, flags, 4, rtTestFrame_t::QUAD_INDEX );
		gpuSceneTestWrite_t & write = frame.writes.back();
		for ( auto & rows : write.material.matrices ) {
			rows[0] = idVec4( 1.0f, 0.0f, 0.0f, 0.0f );
			rows[1] = idVec4( 0.0f, 1.0f, 0.0f, 0.0f );
		}
		return write;
	};
	constexpr int DIFFUSE = static_cast<int>( gpuSceneTexture_t::DIFFUSE );
	constexpr int SPECULAR = static_cast<int>( gpuSceneTexture_t::SPECULAR );
	constexpr int ALPHA = static_cast<int>( gpuSceneTexture_t::ALPHA );
	constexpr uint32 DUMP_RECORD = 50;
	{
		gpuSceneTestWrite_t & write = writeQuad( 50, gpuSceneGeometry_t::GEO_OPAQUE );
		write.material.flags = gpuSceneMaterial_t::MAT_POLYGON_OFFSET; // one no ray reads: the dump has to show it
		write.textures[DIFFUSE] = diffuse;
		write.textures[SPECULAR] = specular;
		write.record.skinnedOffset = 0x40;
		write.material.colors[0] = idVec4( 0.5f, 1.0f, 0.25f, 1.0f );
		write.material.colors[1] = idVec4( 2.0f, 3.0f, 4.0f, 5.0f );
		write.material.colors[2] = idVec4( 6.0f, 7.0f, 8.0f, 9.0f );
		write.material.matrices[DIFFUSE][0] = idVec4( 0.0f, 1.0f, 0.0f, 0.25f ); // u = t + 1/4, v = s - 1/4
		write.material.matrices[DIFFUSE][1] = idVec4( 1.0f, 0.0f, 0.0f, -0.25f );
		write.material.matrices[ALPHA][0] = idVec4( 10.0f, 11.0f, 12.0f, 13.0f );
		write.material.alphaTest = idVec4( 0.125f, 0.75f, 14.0f, 15.0f );
	}
	writeQuad( 51, 0 ).textures[ALPHA] = alpha;
	frame.writes.back().material.alphaTest = idVec4( 0.5f, 1.0f, 0.0f, 0.0f );
	writeQuad( 52, 0 ).textures[ALPHA] = alpha;
	frame.writes.back().material.alphaTest = idVec4( 0.5f, 0.25f, 0.0f, 0.0f );
	writeQuad( 53, 0 ).textures[ALPHA] = alpha;
	frame.writes.back().material.alphaTest = idVec4( 0.5f, 1.0f, 0.0f, 0.0f );
	writeQuad( 54, 0 ).textures[ALPHA] = alpha;
	frame.writes.back().material.alphaTest = idVec4( 0.5f, 0.25f, 0.0f, 0.0f );
	writeQuad( 55, gpuSceneGeometry_t::GEO_OPAQUE );
	writeQuad( 56, gpuSceneGeometry_t::GEO_OPAQUE );
	constexpr uint32 FRAME_VERTS = idTestRtScene::FRAME_FIRST * static_cast<uint32>( sizeof( idDrawVert ) );
	writeQuad( 57, gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_FRAME_VERTS | gpuSceneGeometry_t::GEO_FRAME_INDEXES ).record.vertexOffset = FRAME_VERTS;
	frame.writes.back().record.indexOffset = idTestRtScene::FRAME_INDEX * static_cast<uint32>( sizeof( triIndex_t ) );
	writeQuad( 58, gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_FRAME_VERTS ).record.vertexOffset = FRAME_VERTS;
	for ( gpuSceneTestWrite_t & write : frame.writes ) {
		if ( write.index != 53 && write.index != 55 ) {
			write.record.flags |= gpuSceneGeometry_t::GEO_TWO_SIDED;
		}
	}
	const std::array<uint32, INSTANCES> firstRecords = { 10, 30, 11, 50, 51, 52, 53, 55, 54, 56, 56, 56, 56, 56, 55, 57, 58 };
	const std::array<uint64, INSTANCES> blasKeys = { 0x100, 0, 0x100, 0x500, 0x510, 0x520, 0x530, 0x550, 0x540, 0x560, 0x560, 0x560, 0x560, 0x560, 0x550, 0, 0 };
	constexpr uint32 SEEN = gpuSceneInstance_t::MASK_VISIBLE;
	std::array<uint32, INSTANCES> masks;
	masks.fill( SEEN );
	masks[10] = GpuScene_InstanceMask( 2, true, true );
	masks[11] = GpuScene_InstanceMask( 3, true, true );
	masks[12] = GpuScene_InstanceMask( 2, false, true );
	// what only casts: a two-sided hull, and a one-sided entity the view does not draw
	masks[13] = GpuScene_InstanceMask( 6, true, true );
	masks[14] = GpuScene_InstanceMask( 0, true, false );
	for ( size_t i = 0; i < firstRecords.size(); i++ ) {
		gpuSceneInstance_t & instance = frame.Instance( firstRecords[i], masks[i], blasKeys[i], origins[i] );
		for ( int row = 0; row < 3; row++ ) {
			for ( int column = 0; column < 3; column++ ) {
				instance.transform[row][column] = axes[i][row][column];
			}
		}
	}
	frame.instances[1].skinnedVerts = 4;
	frame.instances[1].numJoints = 2;
	frame.instances[1].jointBuffer = joints;
	frame.instances[15].flags |= gpuSceneInstance_t::INST_FRAME;
	frame.instances[16].flags |= gpuSceneInstance_t::INST_FRAME;

	gpuSceneStats_t stats;
	if ( !Check( joints != bufferHandle_t::NONE && scene.Apply( frame, stats ) && stats.tlasInstances == static_cast<int>( INSTANCES ) && stats.waiting == 0
				 && stats.frame == 2 && stats.frameVerts == 8,
			 va( "the build: %s", RtStats( stats ).c_str() ) ) ) {
		return;
	}
	std::vector<d3d12GraphRead_t> textureReads;
	scene.gpuScene.TextureReads( textureReads );
	for ( const d3d12GraphRead_t & read : textureReads ) {
		gpu.barriers.Transition( *read.import.resource, *read.import.state, D3D12_GraphState( read.access ) );
	}
	gpu.barriers.Flush();
	bool readable = true;
	for ( const textureHandle_t handle : { diffuse, specular, alpha } ) {
		readable &= gpu.textures.Find( handle )->surface.state.current == D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
	}
	Check( readable, "the reads of TextureReads leave the records' textures in ALL_SHADER_RESOURCE" );

	const uint32 bytes = static_cast<uint32>( rays.size() ) * 128 + sizeof( gpuSceneGeometry_t ) + sizeof( gpuSceneMaterial_t );
	idComPtr<ID3D12Resource> results = D3D12_CreateBuffer( gpu.device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, L"test rt hit results",
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS );
	d3d12ResourceState_t resultsState;
	resultsState.decays = true;
	const d3d12Descriptor_t resultsUav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = bytes / 4;
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	gpu.srvPool.CreateUav( resultsUav, *results.Get(), uavDesc );

	// the rays against the last build's TLAS, executed and read back
	const auto trace = [&]() {
		scene.rays.fixture.Bind();
		idD3D12RenderGraph & graph = scene.rays.graph;
		const d3d12GraphResource_t output = graph.Import( "results", { results.Get(), &resultsState, {}, resultsUav, {}, bytes, 1 } );
		const d3d12GraphResource_t records = graph.Import( "records", { scene.gpuScene.Buffer(), &scene.gpuScene.BufferState(), scene.gpuScene.BufferSrv(), {}, {}, 0, 0 } );
		idD3D12GpuScene::table_t & materialTable = scene.gpuScene.MaterialTable();
		const d3d12GraphResource_t materials = graph.Import( "materials", { materialTable.buffer.Get(), &materialTable.state, materialTable.srv, {}, {}, 0, 0 } );
		const d3d12GraphResource_t instances = graph.Import( "instances", { scene.rt.InstanceTable(), &scene.rt.InstanceTableState(), scene.rt.InstanceTableSrv(), {}, {}, 0, 0 } );
		const d3d12GraphResource_t skinned = graph.Import( "skinned", { scene.rt.SkinnedVertices(), &scene.rt.SkinnedVerticesState(), scene.rt.SkinnedVerticesSrv(), {}, {}, 0, 0 } );
		const std::array<uint32, 6> fixed = { scene.rt.TlasSrv().index, scene.rt.StaticVerticesSrv().index, scene.rt.StaticIndexesSrv().index, linearSampler,
			scene.rt.FrameVerticesSrv().index, scene.rt.FrameIndexesSrv().index };
		std::vector<d3d12GraphUse_t> uses = { { output, d3d12GraphAccess_t::UAV }, { records, d3d12GraphAccess_t::SRV }, { materials, d3d12GraphAccess_t::SRV },
			{ instances, d3d12GraphAccess_t::SRV }, { skinned, d3d12GraphAccess_t::SRV } };
		for ( const auto & [handle, access] : { std::pair( scene.vertexBuffer, d3d12GraphAccess_t::VERTEX ), std::pair( scene.indexBuffer, d3d12GraphAccess_t::INDEX ),
				  std::pair( scene.frameVertexBuffer, d3d12GraphAccess_t::VERTEX ), std::pair( scene.frameIndexBuffer, d3d12GraphAccess_t::INDEX ) } ) {
			if ( d3d12Buffer_t * staged = gpu.buffers.Staged( handle ) ) {
				uses.push_back( { graph.Import( "geometry", { staged->resource.Get(), &staged->state } ), access } );
			}
		}
		graph.AddPass( "rt hit", d3d12GraphPass_t::COMPUTE, uses, [&, fixed, output, records, materials, instances, skinned]( idD3D12GraphContext & context ) {
			const std::array<uint32, 12> parms = { context.Uav( output ), fixed[0], context.Srv( records ), context.Srv( instances ), fixed[1], fixed[2],
				context.Srv( skinned ), fixed[3], DUMP_RECORD, context.Srv( materials ), fixed[4], fixed[5] };
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( pipeline, &span, static_cast<uint32>( rays.size() + 1 ), 1 );
		} );
		graph.Execute();
		return gpu.Read( *results.Get(), &resultsState, 0, bytes );
	};
	const std::vector<byte> read = trace();

	if ( Check( read.size() == bytes, "the results are read" ) ) {
		for ( size_t i = 0; i < rays.size(); i++ ) {
			const ray_t & ray = rays[i];
			uint32 head[4];
			float got[32];
			memcpy( head, &read[i * 128], sizeof( head ) );
			memcpy( got, &read[i * 128], sizeof( got ) );
			const bool hit = ray.instance >= 0;
			uint32 shadow[4];
			memcpy( shadow, &read[i * 128 + 112], sizeof( shadow ) );
			Check( ( shadow[0] != 0 ) == ray.shadowed && ( shadow[1] != 0 ) == ray.shadowedLocal && shadow[2] == gpuSceneInstance_t::MASK_SHADOW
					&& shadow[3] == gpuSceneInstance_t::MASK_SHADOW_GLOBAL,
				va( "ray %d: occluded %u, for a local surface %u (want %d, %d); the masks %u, %u", static_cast<int>( i ), shadow[0], shadow[1],
					ray.shadowed ? 1 : 0, ray.shadowedLocal ? 1 : 0, shadow[2], shadow[3] ) );
			if ( !Check( ( head[0] != 0 ) == hit, va( "ray %d: %s, not %s", static_cast<int>( i ), head[0] ? "a hit" : "a miss", hit ? "a hit" : "a miss" ) ) || !hit ) {
				continue;
			}
			const idVec3 position( got[4], got[5], got[6] );
			const idVec3 normal( got[8], got[9], got[10] );
			const idVec3 face( got[12], got[13], got[14] );
			uint32 instanceIndex;
			memcpy( &instanceIndex, &got[7], sizeof( instanceIndex ) );
			// the side Doom 3 draws: the eye in front of the plane of the first triangle, as R_DeriveFacePlanes makes it
			idPlane plane;
			plane.FromPoints( place( ray.instance, scene.vertices[0].xyz ), place( ray.instance, scene.vertices[1].xyz ),
				place( ray.instance, scene.vertices[2].xyz ) );
			const bool front = plane.Distance( ray.origin ) > 0.0f;
			const idVec3 wantNormal = place( ray.instance, idVec3( 0.0f, 0.0f, 1.0f ) ) - place( ray.instance, vec3_origin );
			const bool right = head[1] == ray.record && idMath::Fabs( got[2] - ray.t ) < 1e-4f && ( head[3] != 0 ) == front
				&& position.Compare( ray.origin + ray.direction * ray.t, 1e-4f ) && normal.Compare( wantNormal, 0.01f )
				&& face.Compare( plane.Normal(), 1e-5f ) && idMath::Fabs( got[15] - 8.0f ) < 1e-4f
				&& instanceIndex < scene.rt.Instances().size() && scene.rt.Instances()[instanceIndex].sceneInstance == static_cast<uint32>( ray.instance );
			Check( right, va( "ray %d: record %u, t %g, front %u (want %d), at ( %g %g %g ), normal ( %g %g %g ), face ( %g %g %g ) (want %s), area %g", static_cast<int>( i ), head[1], got[2], head[3], front ? 1 : 0, position.x, position.y, position.z, normal.x, normal.y, normal.z, face.x, face.y, face.z, plane.Normal().ToString(), got[15] ) );
		}
		const auto rayFloats = [&]( int ray, int first ) {
			idVec4 v;
			memcpy( v.ToFloatPtr(), &read[ray * 128 + first * 4], sizeof( v ) );
			return v;
		};
		// ray 4: uv ( t + 1/4, s - 1/4 ) at st ( 0.625, 0.375 ), the centre of texel ( 2, 1 ): Co, Cg, the scale and Y
		// decoded as include/ycocg.hlsli does, times the colour
		const idVec4 uv = rayFloats( 4, 16 );
		const idVec4 albedo = rayFloats( 4, 20 );
		const float scale = 1.0f / ( 200.0f / 255.0f * 31.875f + 1.0f );
		const float co = 140.0f / 255.0f * scale;
		const float cg = 90.0f / 255.0f * scale;
		const idVec4 wantAlbedo( ( co - cg + 1.0f ) * 0.5f, cg - 0.50196078f * scale + 1.0f, ( -co - cg + 1.00392156f * scale + 1.0f ) * 0.25f, 1.0f );
		Check( idMath::Fabs( uv.x - 0.625f ) < 1e-5f && idMath::Fabs( uv.y - 0.375f ) < 1e-5f && albedo.Compare( wantAlbedo, 1e-5f ),
			va( "the diffuse: uv %g %g, %s; want 0.625 0.375, %s", uv.x, uv.y, albedo.ToString(), wantAlbedo.ToString() ) );
		// the specular's level: log2( t × spread × texels per unit ), 1 texel per unit
		const std::array<idVec4, 3> levels = { idVec4( 1.0f, 0.0f, 0.0f, 1.0f ), idVec4( 0.0f, 1.0f, 0.0f, 1.0f ), idVec4( 0.0f, 0.0f, 1.0f, 1.0f ) };
		for ( int level = 0; level < 3; level++ ) {
			const idVec4 got = rayFloats( 4 + level, 24 );
			const float footprint = rayFloats( 4 + level, 16 ).z;
			Check( got.Compare( levels[level], 0.02f ) && idMath::Fabs( footprint - 10.0f * rays[4 + level].spread ) < 1e-4f,
				va( "ray %d: the specular %s at a footprint of %g, not mip %d", 4 + level, got.ToString(), footprint, level ) );
		}

		// what RtLoadGeometry does not return is 0 in the dump: the material's index, its occlusion and height maps,
		// its samplers
		gpuSceneGeometry_t want = scene.gpuScene.Geometries()[DUMP_RECORD];
		Check( want.material == DUMP_RECORD && want.skinnedOffset == 0x40, "the dumped record names its material" );
		want.material = 0;
		Check( memcmp( &read[rays.size() * 128], &want, sizeof( want ) ) == 0, "RtLoadGeometry reads every field of gpuSceneGeometry_t" );
		gpuSceneMaterial_t wantMaterial = scene.gpuScene.Materials()[DUMP_RECORD];
		const bool written = wantMaterial.flags == gpuSceneMaterial_t::MAT_POLYGON_OFFSET
			&& wantMaterial.textures[DIFFUSE] == gpu.textures.SampledView( diffuse, textureKind_t::TEX_2D ).index
			&& wantMaterial.textures[GPU_SCENE_METALNESS] == gpu.textures.Fallback( textureKind_t::TEX_2D ).index;
		for ( int t = GPU_SCENE_OCCLUSION; t < static_cast<int>( std::size( wantMaterial.textures ) ); t++ ) {
			wantMaterial.textures[t] = 0;
		}
		memset( wantMaterial.samplers, 0, sizeof( wantMaterial.samplers ) );
		Check( written && memcmp( &read[rays.size() * 128 + sizeof( want )], &wantMaterial, sizeof( wantMaterial ) ) == 0,
			"RtLoadGeometry reads the record's gpuSceneMaterial_t: flags, textures, colours, matrices, alpha test" );
	}

	// an update without the frame's buffers: their instances wait, the others are built
	rtTestFrame_t lacking = frame;
	lacking.frame.sequence = 2;
	lacking.frame.base = 1;
	const bufferHandle_t frameVertices = std::exchange( scene.frameVertexBuffer, bufferHandle_t::NONE );
	Check( scene.Apply( lacking, stats ) && stats.frame == 0 && stats.waiting == 2 && stats.tlasInstances == static_cast<int>( INSTANCES ) - 2,
		va( "an update without the frame's buffers: %s", RtStats( stats ).c_str() ) );
	scene.frameVertexBuffer = frameVertices;

	// no instance, as the editor's uncompiled view after a compiled map: every ray misses. RtTrace read the committed
	// hit of a miss, which AMD's query that met no instance reads at address 0: the device was lost
	rtTestFrame_t empty( 3, true );
	if ( Check( scene.Apply( empty, stats ) && stats.tlasInstances == 0, va( "a scene without instances: %s", RtStats( stats ).c_str() ) ) ) {
		const std::vector<byte> missed = trace();
		int hits = 0;
		for ( size_t i = 0; i < rays.size() && missed.size() == bytes; i++ ) {
			uint32 head[4];
			uint32 shadow[4];
			memcpy( head, &missed[i * 128], sizeof( head ) );
			memcpy( shadow, &missed[i * 128 + 112], sizeof( shadow ) );
			hits += ( head[0] != 0 ) ? 1 : 0;
			hits += ( shadow[0] != 0 || shadow[1] != 0 ) ? 1 : 0;
		}
		Check( !gpu.device.IsLost() && missed.size() == bytes && hits == 0, va( "a scene without instances: %d of %d rays hit", hits, static_cast<int>( rays.size() ) ) );
	}

	gpu.WaitIdle();
	gpu.srvPool.Free( resultsUav );
	gpu.samplers.Release( linearSampler );
	gpu.buffers.Destroy( joints );
	gpu.textures.Destroy( diffuse );
	gpu.textures.Destroy( specular );
	gpu.textures.Destroy( alpha );
	CheckNoLayerErrors( gpu );
}

/*
	idD3D12RtPasses::Reflections over a mirror floor: the depth puts every pixel at z = 0, x and y its column and row
	- 31.5, under an eye at ( 0, 0, 1000 ); the G-buffer gives it the normal +z, F0 1 and roughness 0, but roughness
	0.8 in columns 40-47 and F0 0 in columns 24-27. Above it, quads whose drawn side faces down:

	  ceiling   z = 10, x -30..30, y 0..30, a white diffuse, lit by a white point light at ( 0, 15, 5 ) of colour 0.5
	  S         z = 7.5 over x -14..-6, y 11..19, two-sided: casts the shadow of the ceiling's x -28..-12, y 7..23
	  N         the same over x 6..14, but noshadows: the shadow rays pass it
	  panel     z = 10, x -30..30, y -30..-15, emissive ( 1, 0.25, 0 ), lit by nothing

	The composite adds the hit's radiance times preExposure 2; with alone the sum replaces the colour; without
	shadows S darkens nothing. Then with local surfaces (MF_NOSELFSHADOW): a local S darkens the ceiling but not a
	local ceiling, which an S that is not local does darken.
*/
void RtReflection( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	idTestCopies & fixture = scene.rays.fixture;
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr float PRE_EXPOSURE = 2.0f;
	const idVec4 base( 0.1f, 0.2f, 0.3f, 0.5f );
	const idVec3 eye( 0.0f, 0.0f, 1000.0f );
	const idVec3 lightOrigin( 0.0f, 15.0f, 5.0f );
	constexpr float LIGHT_COLOR = 0.5f;

	// the quad of corners 0..4 with its normal toward the side Doom 3 draws, -z
	std::array<idDrawVert, 4> verts;
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz = corners[i];
		verts[i].SetTexCoord( corners[i].x * 0.25f, corners[i].y * 0.25f );
		verts[i].SetNormal( idVec3( 0.0f, 0.0f, -1.0f ) );
		verts[i].SetTangent( idVec3( 1.0f, 0.0f, 0.0f ) );
		verts[i].SetBiTangentSign( 1.0f );
	}
	const bufferHandle_t vertexBuffer = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, sizeof( verts ), verts.data() );
	const bufferHandle_t indexBuffer = gpu.buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC,
		static_cast<int>( idTestRayScene::INDEXES.size() * sizeof( triIndex_t ) ), idTestRayScene::INDEXES.data() );

	// 1 x 1: a white YCoCg diffuse, a flat bump, white for the emissive and the light's two images
	const auto texture = [&]( std::array<byte, 4> texel, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		if ( handle != textureHandle_t::NONE ) {
			gpu.textures.Upload( handle, 0, 0, 1, 1, texel.data(), 0 );
		}
		return handle;
	};
	const textureHandle_t diffuse = texture( { 128, 128, 0, 255 }, "test reflection diffuse" );
	const textureHandle_t bump = texture( { 128, 128, 128, 128 }, "test reflection bump" );
	const textureHandle_t white = texture( { 255, 255, 255, 255 }, "test reflection white" );
	idD3D12RtPasses rtPasses( gpu.device, scene.rays.computeRoot, fixture.passes, gpu.samplers, gpu.buffers, gpu.textures, gpu.barriers );
	idD3D12RtHistory history( gpu.device, gpu.graveyard, gpu.srvPool ); // mirrors keep none
	rtPasses.CreateDefaults();
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && diffuse != textureHandle_t::NONE
				 && bump != textureHandle_t::NONE && white != textureHandle_t::NONE,
			 "the geometry and the textures" ) ) {
		return;
	}

	constexpr int DIFFUSE = static_cast<int>( gpuSceneTexture_t::DIFFUSE );
	constexpr int BUMP = static_cast<int>( gpuSceneTexture_t::BUMP );
	constexpr int EMISSIVE = static_cast<int>( gpuSceneTexture_t::EMISSIVE );
	constexpr uint32 CASTER = gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW;
	constexpr uint32 LOCAL = gpuSceneGeometry_t::GEO_NO_SELF_SHADOW;

	// a point light of radius 30: its projection and falloff map its bounds onto [0, 1]
	gpuSceneLightWrite_t light;
	memset( &light, 0, sizeof( light ) );
	constexpr float RADIUS = 30.0f;
	light.light.origin.Set( lightOrigin.x, lightOrigin.y, lightOrigin.z, 1.0f );
	light.light.project[0].Set( 0.5f / RADIUS, 0.0f, 0.0f, 0.5f - lightOrigin.x * 0.5f / RADIUS );
	light.light.project[1].Set( 0.0f, 0.5f / RADIUS, 0.0f, 0.5f - lightOrigin.y * 0.5f / RADIUS );
	light.light.project[2].Set( 0.0f, 0.0f, 0.0f, 1.0f );
	light.light.project[3].Set( 0.0f, 0.0f, 0.5f / RADIUS, 0.5f - lightOrigin.z * 0.5f / RADIUS );
	light.light.color.Set( LIGHT_COLOR, LIGHT_COLOR, LIGHT_COLOR, 1.0f );
	light.light.boundsMin.Set( lightOrigin.x - RADIUS, lightOrigin.y - RADIUS, lightOrigin.z - RADIUS, 0.0f );
	light.light.boundsMax.Set( lightOrigin.x + RADIUS, lightOrigin.y + RADIUS, lightOrigin.z + RADIUS, 0.0f );
	light.light.flags = gpuSceneLight_t::LIGHT_SHADOWS;
	light.textures[0] = white;
	light.textures[1] = white;

	// The scene as a full update, an instance per quad with its group's mask; the ceiling and S may be local.
	const auto apply = [&]( uint32 sequence, bool localCeiling, bool localCaster ) {
		rtTestFrame_t frame( sequence, true );
		const auto quad = [&]( int record, uint32 flags, float x0, float x1, float y0, float y1, float z, uint64 blasKey ) -> gpuSceneTestWrite_t & {
			frame.Write( record, 0, 6, flags );
			gpuSceneTestWrite_t & write = frame.writes.back();
			write.record.flags = flags;
			for ( auto & rows : write.material.matrices ) {
				rows[0] = idVec4( 1.0f, 0.0f, 0.0f, 0.0f );
				rows[1] = idVec4( 0.0f, 1.0f, 0.0f, 0.0f );
			}
			gpuSceneInstance_t & instance = frame.Instance( static_cast<uint32>( record ), GpuScene_InstanceMask( GpuScene_Group( flags ), true, true ),
				blasKey, idVec3( x0, y0, z ) );
			instance.transform[0][0] = ( x1 - x0 ) * 0.25f;
			instance.transform[1][1] = ( y1 - y0 ) * 0.25f;
			return write;
		};
		gpuSceneTestWrite_t & ceiling = quad( 0, CASTER | ( localCeiling ? LOCAL : 0 ), -30.0f, 30.0f, 0.0f, 30.0f, 10.0f, 0x700 );
		ceiling.textures[DIFFUSE] = diffuse;
		ceiling.textures[BUMP] = bump;
		ceiling.material.colors[0] = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
		// plates: the side that faces away from the light casts, and S and N show the light their drawn one
		constexpr uint32 PLATE = gpuSceneGeometry_t::GEO_TWO_SIDED;
		quad( 1, CASTER | PLATE | ( localCaster ? LOCAL : 0 ), -14.0f, -6.0f, 11.0f, 19.0f, 7.5f, 0x720 );
		quad( 2, gpuSceneGeometry_t::GEO_OPAQUE | PLATE, 6.0f, 14.0f, 11.0f, 19.0f, 7.5f, 0x710 );
		gpuSceneTestWrite_t & panel = quad( 3, CASTER, -30.0f, 30.0f, -30.0f, -15.0f, 10.0f, 0x700 );
		panel.textures[EMISSIVE] = white;
		panel.material.colors[2] = idVec4( 1.0f, 0.25f, 0.0f, 1.0f );
		frame.frame.lights = &light;
		frame.frame.numLights = 1;

		gpuSceneStats_t stats;
		fixture.Bind();
		return Check( scene.gpuScene.Update( frame.Update( vertexBuffer, indexBuffer ) ) && scene.gpuScene.NumLights() == 1
				&& scene.rt.Build( scene.rays.graph, scene.gpuScene, nullptr, stats ) && stats.tlasInstances == 4 && stats.waiting == 0,
			va( "update %u and its build: %s", sequence, RtStats( stats ).c_str() ) );
	};
	if ( !apply( 1, false, false ) ) {
		return;
	}

	// the floor: depth 0.5, the G-buffer's bands; the scene's colour base
	idD3D12SceneTarget & target = fixture.scene;
	target.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( target.Color( true ).resource != nullptr && target.EnsureGBuffer(), "the HDR scene and the G-buffer" ) ) {
		return;
	}
	const auto prepare = [&]() {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & depth = target.Depth();
		idD3D12SceneTarget::surface_t & color = target.Color( true );
		gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
			idD3D12SceneTarget::surface_t & g = target.GBuffer( i );
			gpu.barriers.Transition( *g.resource.Get(), g.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		ID3D12GraphicsCommandList4 & list = gpu.List();
		list.ClearDepthStencilView( target.Dsv(), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f, 0, 0, nullptr );
		list.ClearRenderTargetView( target.Rtv( false, true ), base.ToFloatPtr(), 0, nullptr );
		const auto rtvs = target.GBufferRtvs();
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const float mirror[4] = { 1.0f, 1.0f, 1.0f, 0.0f };
		const float rough[4] = { 1.0f, 1.0f, 1.0f, 0.8f };
		list.ClearRenderTargetView( rtvs[0], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[1], mirror, 0, nullptr );
		const D3D12_RECT roughBand = { 40, 0, 48, SIZE };
		const D3D12_RECT blackBand = { 24, 0, 28, SIZE };
		list.ClearRenderTargetView( rtvs[1], rough, 1, &roughBand );
		list.ClearRenderTargetView( rtvs[1], zero, 1, &blackBand );
		// a mirror's F0 under an id that says it must not reflect: a UINT target takes the float's integer
		const float noReflect[4] = { static_cast<float>( GBUFFER_ID_NO_REFLECT ), 0.0f, 0.0f, 0.0f };
		const D3D12_RECT noReflectBand = { 20, 30, 24, SIZE };
		list.ClearRenderTargetView( rtvs[idD3D12SceneTarget::GBUFFER_ID], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[idD3D12SceneTarget::GBUFFER_ID], noReflect, 1, &noReflectBand );
	};

	// The reflected radiance at a pixel as the passes compute it, with the plane the ray hits at z = 10.
	const float lightScale = R_SRGBToLinear( LIGHT_COLOR );
	const float bumpXY = 128.0f / 255.0f - 0.5f;
	idVec3 localNormal( bumpXY, bumpXY, idMath::Sqrt( idMath::Fabs( 2.0f * bumpXY * bumpXY - 0.25f ) ) );
	localNormal.Normalize();
	const idVec4 tangent4 = VertexDirection( verts[0].tangent );
	const idVec3 normal = VertexDirection( verts[0].normal ).ToVec3();
	const idVec3 tangent = tangent4.ToVec3();
	const idVec3 binormal = normal.Cross( tangent ) * tangent4.w;
	const auto reflected = [&]( int column, int row, bool shadowed ) {
		const idVec3 position( column + 0.5f - 32.0f, row + 0.5f - 32.0f, 0.0f );
		idVec3 view = position - eye;
		const float eyeDistance = view.Normalize();
		const idVec3 direction( view.x, view.y, -view.z );
		const idVec3 from = position + idVec3( 0.0f, 0.0f, 0.02f + 0.001f * eyeDistance );
		const idVec3 hit = from + direction * ( ( 10.0f - from.z ) / direction.z );
		if ( hit.y <= -15.0f ) {
			return idVec3( 1.0f, R_SRGBToLinear( 0.25f ), 0.0f ); // the panel
		}
		if ( shadowed ) {
			return vec3_zero;
		}
		// object space of the ceiling: x scaled by 15, y by 7.5; the tangent frame as the vertex bytes hold it
		const idVec3 object( ( hit.x + 30.0f ) / 15.0f, hit.y / 7.5f, 0.0f );
		const idVec3 toLight = idVec3( ( lightOrigin.x + 30.0f ) / 15.0f, lightOrigin.y / 7.5f, lightOrigin.z - 10.0f ) - object;
		idVec3 lightVector( tangent * toLight, binormal * toLight, normal * toLight );
		lightVector.Normalize();
		const float lit = lightScale * ( lightVector * localNormal );
		return idVec3( lit, lit, lit );
	};
	struct region_t {
		const char * name;
		int column0, column1, row0, row1; // inclusive
		bool reflects;
		bool shadowed; // by S, while shadows are on
	};
	// floor x = column - 31.5, y = row - 31.5; one unit clear of every edge the rays could reach
	const std::array<region_t, 8> regions = { {
		{ "lit", 28, 35, 34, 59, true, false },
		{ "behind S", 9, 13, 42, 51, true, true },
		{ "behind N", 48, 54, 42, 51, true, false },
		{ "the panel", 4, 23, 4, 13, true, false },
		{ "a miss", 4, 59, 19, 28, false, false },
		{ "rough", 40, 47, 34, 39, false, false },
		{ "F0 0", 24, 27, 34, 39, false, false },
		{ "F0 1 that must not reflect", 20, 23, 34, 39, false, false },
	} };
	const rtView_t view = [&]() {
		rtView_t v;
		memset( &v, 0, sizeof( v ) );
		v.clipToWorld[0][0] = 32.0f;
		v.clipToWorld[1][1] = 32.0f;
		v.clipToWorld[2][2] = 10.0f;
		v.clipToWorld[3][3] = 1.0f;
		v.origin[0] = eye.x;
		v.origin[1] = eye.y;
		v.origin[2] = eye.z;
		v.pixelSpread = 0.001f;
		return v;
	}();
	const auto run = [&]( const char * label, bool alone, bool shadows, bool casts = true ) {
		prepare();
		rtReflectionSettings_t settings;
		settings.enabled = true;
		settings.alone = alone;
		settings.shadows = shadows;
		settings.glossy = false;
		scene.rays.TraceAndComposite(
			[&]() { rtPasses.TraceReflections( scene.rays.graph, target, history, scene.rt, scene.gpuScene, settings, view, { 0, 0, SIZE, SIZE }, nullptr ); },
			[&]() { rtPasses.CompositeReflections( scene.rays.graph, target, settings, view, { 0, 0, SIZE, SIZE }, PRE_EXPOSURE, nullptr ); } );
		idD3D12SceneTarget::surface_t & color = target.Color( true );
		std::vector<idVec4> texels;
		for ( uint64 texel : ReadTexels<uint64>( gpu, *color.resource.Get(), color.state ) ) {
			texels.push_back( HalfTexel( texel ) );
		}
		if ( !Check( texels.size() == static_cast<size_t>( SIZE * SIZE ), va( "%s: the scene is read", label ) ) ) {
			return;
		}
		for ( const region_t & region : regions ) {
			float worst = 0.0f;
			idVec4 worstGot, worstWant;
			for ( int row = region.row0; row <= region.row1; row++ ) {
				for ( int column = region.column0; column <= region.column1; column++ ) {
					const idVec3 added = region.reflects ? reflected( column, row, shadows && casts && region.shadowed ) * PRE_EXPOSURE : vec3_zero;
					const idVec4 want = alone ? idVec4( added.x, added.y, added.z, base.w )
											  : idVec4( base.x + added.x, base.y + added.y, base.z + added.z, base.w );
					const idVec4 & got = texels[static_cast<size_t>( row ) * SIZE + column];
					for ( int c = 0; c < 4; c++ ) {
						const float error = idMath::Fabs( got[c] - want[c] ) / Max( 0.25f, idMath::Fabs( want[c] ) );
						if ( error > worst ) {
							worst = error;
							worstGot = got;
							worstWant = want;
						}
					}
				}
			}
			Check( worst < 2e-3f, va( "%s, %s: worst %g, %s for %s", label, region.name, worst, worstGot.ToString(), worstWant.ToString() ) );
		}
	};
	run( "added", false, true );
	run( "alone", true, true );
	run( "no shadows", false, false );
	// as id's stencil shadows drew them: a local surface takes the global casters' shadows, not the local ones'
	if ( apply( 2, false, true ) ) {
		run( "a local caster", false, true );
	}
	if ( apply( 3, true, true ) ) {
		run( "a local caster over a local ceiling", false, true, false );
	}
	if ( apply( 4, true, false ) ) {
		run( "a local ceiling", false, true );
	}

	gpu.WaitIdle();
	rtPasses.DestroyDefaults();
	gpu.buffers.Destroy( vertexBuffer );
	gpu.buffers.Destroy( indexBuffer );
	gpu.textures.Destroy( diffuse );
	gpu.textures.Destroy( bump );
	gpu.textures.Destroy( white );
	CheckNoLayerErrors( gpu );
}

/*
	idD3D12RtPasses::Indirect (R19) over a floor the depth puts at z = 0, x and y a pixel's column and row - 31.5,
	under an eye at ( 0, 0, 1000 ) without perspective. Its G-buffer: the normal +z, leaning 60 degrees toward +x in
	columns 40-43 and toward -x in 44-47; an albedo, black in columns 24-27; nothing drawn in columns 8-11.

	  sky    an emissive quad over all of it at z = 40: every ray brings the same, so one frame is exact
	  room   a wall at x = 20 (y -30..30, z 0..24) that faces the floor's middle, under lamps that cast no shadow
	         in the raster; a black plate at x = -10 between them and a white wall at x = -20

	Of the room a floor point takes what the wall sends it: the wall's radiance times the two cosines over pi r^2,
	summed over the wall. The rays leave 1.02 above the floor: 0.02 plus a thousandth of the eye's distance.
*/
void RtIndirect( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	idTestCopies & fixture = scene.rays.fixture;
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr float PRE_EXPOSURE = 2.0f;
	constexpr float WALL_X = 20.0f;
	constexpr float WALL_Y = 30.0f; // half its length
	constexpr float WALL_Z = 24.0f;
	constexpr float SCALE_Y = WALL_Y * 0.5f; // of the quad's 4 units
	constexpr float SCALE_Z = WALL_Z * 0.25f;
	// columns [first, end) of the G-buffer
	constexpr int UNDRAWN[2] = { 8, 12 };
	constexpr int BLACK[2] = { 24, 28 };
	constexpr int TOWARD[2] = { 40, 44 };
	constexpr int AWAY[2] = { 44, 48 };
	const idVec4 base( 0.1f, 0.2f, 0.3f, 0.5f );
	const idVec4 dark( 0.0f, 0.0f, 0.0f, 0.5f );
	const idVec3 eye( 0.0f, 0.0f, 1000.0f );
	// what an sRGB target holds exactly
	const idVec3 albedo( 1.0f, R_SRGBToLinear( 188.0f / 255.0f ), R_SRGBToLinear( 137.0f / 255.0f ) );
	const idVec3 sky( 1.0f, R_SRGBToLinear( 0.25f ), 0.0f );
	const float skyLuminance = 0.25f * sky.x + 0.5f * sky.y + 0.25f * sky.z;

	// the quad of corners 0..4 with its normal toward the side Doom 3 draws, -z
	std::array<idDrawVert, 4> verts;
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz = corners[i];
		verts[i].SetTexCoord( corners[i].x * 0.25f, corners[i].y * 0.25f );
		verts[i].SetNormal( idVec3( 0.0f, 0.0f, -1.0f ) );
		verts[i].SetTangent( idVec3( 1.0f, 0.0f, 0.0f ) );
		verts[i].SetBiTangentSign( 1.0f );
	}
	const bufferHandle_t vertexBuffer = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, sizeof( verts ), verts.data() );
	const bufferHandle_t indexBuffer = gpu.buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC,
		static_cast<int>( idTestRayScene::INDEXES.size() * sizeof( triIndex_t ) ), idTestRayScene::INDEXES.data() );
	const auto texture = [&]( std::array<byte, 4> texel, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		if ( handle != textureHandle_t::NONE ) {
			gpu.textures.Upload( handle, 0, 0, 1, 1, texel.data(), 0 );
		}
		return handle;
	};
	const textureHandle_t diffuse = texture( { 128, 128, 0, 255 }, "test indirect diffuse" );
	const textureHandle_t bump = texture( { 128, 128, 128, 128 }, "test indirect bump" );
	const textureHandle_t white = texture( { 255, 255, 255, 255 }, "test indirect white" );
	idD3D12RtPasses rtPasses( gpu.device, scene.rays.computeRoot, fixture.passes, gpu.samplers, gpu.buffers, gpu.textures, gpu.barriers );
	idD3D12RtHistory history( gpu.device, gpu.graveyard, gpu.srvPool );
	idD3D12Nrd nrd( gpu.device, gpu.library, gpu.graveyard, gpu.srvPool, fixture.passes, scene.rays.computeRoot );
	rtPasses.CreateDefaults();
	rtPasses.SetNrd( &nrd );
	const auto release = [&]() {
		gpu.WaitIdle();
		history.Drop();
		nrd.Drop();
		rtPasses.DestroyDefaults();
		gpu.buffers.Destroy( vertexBuffer );
		gpu.buffers.Destroy( indexBuffer );
		gpu.textures.Destroy( diffuse );
		gpu.textures.Destroy( bump );
		gpu.textures.Destroy( white );
	};
	idD3D12SceneTarget & target = fixture.scene;
	target.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && diffuse != textureHandle_t::NONE
				 && bump != textureHandle_t::NONE && white != textureHandle_t::NONE && target.Color( true ).resource != nullptr && target.EnsureGBuffer(),
			 va( "the geometry, the textures, the HDR scene and the G-buffer" ) ) ) {
		release();
		return;
	}

	struct lamp_t {
		idVec3 origin;
		idVec3 color; // gamma, as a light's stage holds it
	};
	constexpr int DIFFUSE = static_cast<int>( gpuSceneTexture_t::DIFFUSE );
	constexpr int BUMP = static_cast<int>( gpuSceneTexture_t::BUMP );
	constexpr int EMISSIVE = static_cast<int>( gpuSceneTexture_t::EMISSIVE );
	constexpr uint32 CASTER = gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW;
	std::array<gpuSceneLightWrite_t, 2> lights;
	uint32 sceneSequence = 0;
	// The sky without a lamp, else the room with its wall of that colour: a full update, built.
	const auto apply = [&]( std::span<const lamp_t> lamps, const idVec3 & wallColor ) {
		rtTestFrame_t frame( ++sceneSequence, true );
		// a quad of the model: where the world has its corner and its three axes
		const auto quad = [&]( int record, uint32 flags, const idVec3 & origin, const idVec3 & x, const idVec3 & y, const idVec3 & z,
							  uint64 blasKey ) -> gpuSceneTestWrite_t & {
			frame.Write( record, 0, 6, flags );
			gpuSceneInstance_t & instance = frame.Instance( static_cast<uint32>( record ), GpuScene_InstanceMask( GpuScene_Group( flags ), true, true ),
				blasKey, origin );
			for ( int row = 0; row < 3; row++ ) {
				instance.transform[row][0] = x[row];
				instance.transform[row][1] = y[row];
				instance.transform[row][2] = z[row];
			}
			gpuSceneTestWrite_t & write = frame.writes.back();
			write.record.flags = flags;
			for ( auto & rows : write.material.matrices ) {
				rows[0] = idVec4( 1.0f, 0.0f, 0.0f, 0.0f );
				rows[1] = idVec4( 0.0f, 1.0f, 0.0f, 0.0f );
			}
			return write;
		};
		const auto surface = [&]( gpuSceneTestWrite_t & write, const idVec3 & color ) {
			write.textures[DIFFUSE] = diffuse;
			write.textures[BUMP] = bump;
			write.material.colors[0] = idVec4( color.x, color.y, color.z, 1.0f );
		};
		if ( lamps.empty() ) {
			// so wide that a ray a 2000th off the floor's plane still meets it
			constexpr float REACH = 1e6f;
			gpuSceneTestWrite_t & panel = quad( 0, CASTER, idVec3( -REACH, -REACH, 40.0f ), idVec3( REACH * 0.5f, 0.0f, 0.0f ), idVec3( 0.0f, REACH * 0.5f, 0.0f ),
				idVec3( 0.0f, 0.0f, 1.0f ), 0x700 );
			panel.textures[EMISSIVE] = white;
			panel.material.colors[2] = idVec4( 1.0f, 0.25f, 0.0f, 1.0f );
		} else {
			// the drawn side, -z of the model, toward the floor's middle
			surface( quad( 0, CASTER, idVec3( WALL_X, -WALL_Y, 0.0f ), idVec3( 0.0f, SCALE_Y, 0.0f ), idVec3( 0.0f, 0.0f, SCALE_Z ),
						 idVec3( 1.0f, 0.0f, 0.0f ), 0x700 ),
				wallColor );
			surface( quad( 1, CASTER, idVec3( -WALL_X, WALL_Y, 0.0f ), idVec3( 0.0f, -SCALE_Y, 0.0f ), idVec3( 0.0f, 0.0f, SCALE_Z ),
						 idVec3( -1.0f, 0.0f, 0.0f ), 0x700 ),
				idVec3( 1.0f, 1.0f, 1.0f ) );
			surface( quad( 2, CASTER | gpuSceneGeometry_t::GEO_TWO_SIDED, idVec3( -10.0f, -40.0f, -2.0f ), idVec3( 0.0f, 20.0f, 0.0f ),
						 idVec3( 0.0f, 0.0f, 11.0f ), idVec3( 1.0f, 0.0f, 0.0f ), 0x720 ),
				vec3_zero );
		}
		for ( size_t i = 0; i < lamps.size(); i++ ) {
			// a point light of radius 80: its projection and falloff map its bounds onto [0, 1]
			constexpr float RADIUS = 80.0f;
			const idVec3 & origin = lamps[i].origin;
			gpuSceneLightWrite_t & light = lights[i];
			memset( &light, 0, sizeof( light ) );
			light.light.origin.Set( origin.x, origin.y, origin.z, 1.0f );
			light.light.project[0].Set( 0.5f / RADIUS, 0.0f, 0.0f, 0.5f - origin.x * 0.5f / RADIUS );
			light.light.project[1].Set( 0.0f, 0.5f / RADIUS, 0.0f, 0.5f - origin.y * 0.5f / RADIUS );
			light.light.project[2].Set( 0.0f, 0.0f, 0.0f, 1.0f );
			light.light.project[3].Set( 0.0f, 0.0f, 0.5f / RADIUS, 0.5f - origin.z * 0.5f / RADIUS );
			light.light.color.Set( lamps[i].color.x, lamps[i].color.y, lamps[i].color.z, 1.0f );
			light.light.boundsMin.Set( origin.x - RADIUS, origin.y - RADIUS, origin.z - RADIUS, 0.0f );
			light.light.boundsMax.Set( origin.x + RADIUS, origin.y + RADIUS, origin.z + RADIUS, 0.0f );
			light.light.flags = 0; // no shadow in the raster: a bounce traces one all the same
			light.textures[0] = white;
			light.textures[1] = white;
		}
		frame.frame.lights = lamps.empty() ? nullptr : lights.data();
		frame.frame.numLights = static_cast<int>( lamps.size() );

		gpuSceneStats_t stats;
		fixture.Bind();
		const int instances = static_cast<int>( frame.instances.size() );
		return Check( scene.gpuScene.Update( frame.Update( vertexBuffer, indexBuffer ) ) && scene.gpuScene.NumLights() == static_cast<int>( lamps.size() )
				&& scene.rt.Build( scene.rays.graph, scene.gpuScene, nullptr, stats ) && stats.tlasInstances == instances && stats.waiting == 0,
			va( "update %u and its build: %s", sceneSequence, RtStats( stats ).c_str() ) );
	};

	// the floor: depth 0.5, the G-buffer's bands, the scene's colour
	const float leanCode = OctahedralRef( idVec3( idMath::Sin( DEG2RAD( 60.0f ) ), 0.0f, idMath::Cos( DEG2RAD( 60.0f ) ) ) ).x;
	const auto prepare = [&]( const idVec4 & color ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & depth = target.Depth();
		idD3D12SceneTarget::surface_t & sceneColor = target.Color( true );
		gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Transition( *sceneColor.resource.Get(), sceneColor.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
			idD3D12SceneTarget::surface_t & g = target.GBuffer( i );
			gpu.barriers.Transition( *g.resource.Get(), g.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		ID3D12GraphicsCommandList4 & list = gpu.List();
		list.ClearDepthStencilView( target.Dsv(), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f, 0, 0, nullptr );
		list.ClearRenderTargetView( target.Rtv( false, true ), color.ToFloatPtr(), 0, nullptr );
		const auto rtvs = target.GBufferRtvs();
		const auto band = [&]( size_t index, const float * value, const int * columns ) {
			const D3D12_RECT rect = { columns[0], 0, columns[1], SIZE };
			list.ClearRenderTargetView( rtvs[index], value, 1, &rect );
		};
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const float toward[4] = { leanCode, 0.0f, 0.0f, 0.0f };
		const float away[4] = { -leanCode, 0.0f, 0.0f, 0.0f };
		const float drawn[4] = { albedo.x, albedo.y, albedo.z, 1.0f };
		const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		list.ClearRenderTargetView( rtvs[0], zero, 0, nullptr );
		band( 0, toward, TOWARD );
		band( 0, away, AWAY );
		list.ClearRenderTargetView( rtvs[1], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[2], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[3], drawn, 0, nullptr );
		list.ClearRenderTargetView( rtvs[idD3D12SceneTarget::GBUFFER_ID], zero, 0, nullptr );
		band( 3, black, BLACK );
		band( 3, zero, UNDRAWN );
	};
	const auto viewOf = [&]( uint32 epoch, uint32 sequence, bool store ) {
		rtView_t view;
		view.clipToWorld[0][0] = view.clipToWorld[1][1] = 32.0f;
		view.clipToWorld[2][2] = 10.0f;
		view.clipToWorld[3][3] = 1.0f;
		view.worldToClip[0][0] = view.worldToClip[1][1] = 1.0f / 32.0f;
		view.worldToClip[2][2] = 0.1f;
		view.worldToClip[3][3] = 1.0f;
		memcpy( view.prevWorldToClip, view.worldToClip, sizeof( view.prevWorldToClip ) );
		// as NRD takes it: GL's model view puts the floor 1 below the eye (its view z, the clip w), GL's orthographic
		// projection a unit per pixel
		memset( view.worldToView, 0, sizeof( view.worldToView ) );
		view.worldToView[0] = view.worldToView[5] = view.worldToView[10] = view.worldToView[15] = 1.0f;
		view.worldToView[14] = -1.0f;
		memset( view.viewToClip, 0, sizeof( view.viewToClip ) );
		view.viewToClip[0] = view.viewToClip[5] = 1.0f / 32.0f;
		view.viewToClip[10] = -2.0f / 99.9f;
		view.viewToClip[14] = -100.1f / 99.9f;
		view.viewToClip[15] = 1.0f;
		memcpy( view.prevWorldToView, view.worldToView, sizeof( view.prevWorldToView ) );
		memcpy( view.prevViewToClip, view.viewToClip, sizeof( view.prevViewToClip ) );
		view.frameMs = ( sequence > 0 ) ? 1000.0f / 60.0f : 0.0f;
		view.origin[0] = eye.x;
		view.origin[1] = eye.y;
		view.origin[2] = eye.z;
		view.pixelSpread = 0.001f;
		view.epoch = epoch;
		view.sequence = sequence;
		view.store = store;
		return view;
	};
	uint32 epoch = 0;
	const auto run = [&]( const rtIndirectSettings_t & settings, uint32 sequence, const idVec4 & color, bool store = true ) {
		prepare( color );
		const rtView_t view = viewOf( epoch, sequence, store );
		scene.rays.TraceAndComposite(
			[&]() { rtPasses.TraceIndirect( scene.rays.graph, target, history, scene.rt, scene.gpuScene, settings, view, { 0, 0, SIZE, SIZE }, PRE_EXPOSURE, nullptr ); },
			[&]() { rtPasses.CompositeIndirect( scene.rays.graph, target, settings, view, { 0, 0, SIZE, SIZE }, PRE_EXPOSURE, nullptr ); } );
		std::vector<idVec4> texels = ReadFloatSurface( gpu, target.Color( true ) );
		// the read waited for the GPU: what the frame took of the ring (NRD's dispatches, a kilobyte each) is free again
		fixture.constants.CloseChunk( gpu.WaitedFence() );
		fixture.constants.Retire( gpu.WaitedFence() );
		return texels;
	};
	// frames 0 .. count - 1 of a new epoch: the last one's scene
	const auto runFrames = [&]( const rtIndirectSettings_t & settings, int count, const idVec4 & color ) {
		epoch++;
		std::vector<idVec4> texels;
		for ( int i = 0; i < count; i++ ) {
			texels = run( settings, static_cast<uint32>( i ), color );
		}
		return texels;
	};
	const auto sameBytes = []( const std::vector<idVec4> & a, const std::vector<idVec4> & b ) {
		return a.size() == b.size() && !a.empty() && memcmp( a.data(), b.data(), a.size() * sizeof( idVec4 ) ) == 0;
	};

	struct region_t {
		const char * name;
		int column0, column1, row0, row1; // inclusive
	};
	struct error_t {
		float worst = 0.0f;		// of a pixel's channel, as a part of what is wanted or of least
		float mean = 0.0f;		// of the region's mean
		idVec4 got = vec4_zero; // the worst pixel
		idVec3 want = vec3_zero;
	};
	const auto compare = [&]( const std::vector<idVec4> & texels, const region_t & region, float least, auto && want ) {
		error_t result;
		if ( texels.size() != static_cast<size_t>( SIZE * SIZE ) ) {
			result.worst = result.mean = idMath::INFINITY;
			return result;
		}
		double sumGot[3] = {};
		double sumWant[3] = {};
		int count = 0;
		for ( int row = region.row0; row <= region.row1; row++ ) {
			for ( int column = region.column0; column <= region.column1; column++ ) {
				const idVec3 wanted = want( column, row );
				const idVec4 & got = texels[static_cast<size_t>( row ) * SIZE + column];
				for ( int c = 0; c < 3; c++ ) {
					const float error = idMath::Fabs( got[c] - wanted[c] ) / Max( least, idMath::Fabs( wanted[c] ) );
					if ( error > result.worst ) {
						result.worst = error;
						result.got = got;
						result.want = wanted;
					}
					sumGot[c] += got[c];
					sumWant[c] += wanted[c];
				}
				count++;
			}
		}
		for ( int c = 0; c < 3; c++ ) {
			const double error = idMath::Fabs( static_cast<float>( sumGot[c] - sumWant[c] ) ) / Max( static_cast<double>( least ) * count, sumWant[c] );
			result.mean = Max( result.mean, static_cast<float>( error ) );
		}
		return result;
	};
	const auto report = [&]( const char * label, const region_t & region, const error_t & error, float worst, float mean ) {
		Check( error.worst <= worst && error.mean <= mean, va( "%s, %s: worst %g (%g allowed), mean %g (%g), %s for %s", label, region.name, error.worst, worst, error.mean, mean, error.got.ToString(), error.want.ToString() ) );
	};
	const auto inBand = []( int column, const int * columns ) { return column >= columns[0] && column < columns[1]; };

	// ---- the sky: the same from everywhere ----
	if ( !apply( {}, vec3_zero ) ) {
		release();
		return;
	}
	const std::array<region_t, 6> flat = { {
		{ "left of the hole", 0, 7, 0, 63 },
		{ "right of the hole", 12, 23, 0, 63 },
		{ "the middle", 28, 39, 0, 63 },
		{ "the right", 48, 63, 0, 63 },
		{ "black", 24, 27, 0, 63 },
		{ "the hole", 8, 11, 0, 63 },
	} };
	const std::array<region_t, 2> leaning = { { { "leaning toward +x", 40, 43, 0, 63 }, { "leaning toward -x", 44, 47, 0, 63 } } };
	// what a pixel takes of a light that is brought the same from everywhere, as a part
	const auto skyAt = [&]( int column, float part, bool alone, const idVec4 & under ) {
		idVec3 added = sky * ( part * PRE_EXPOSURE );
		if ( inBand( column, UNDRAWN ) ) {
			added.Zero();
		} else if ( !alone ) {
			added = inBand( column, BLACK ) ? vec3_zero : idVec3( added.x * albedo.x, added.y * albedo.y, added.z * albedo.z );
		}
		return alone ? added : idVec3( under.x + added.x, under.y + added.y, under.z + added.z );
	};
	rtIndirectSettings_t single;
	single.enabled = true;
	single.denoiser = rtDenoiser_t::NONE;
	single.history = false;
	single.distance = 1e7f;
	single.maxRadiance = 0.0f;
	for ( const int stride : { 1, 2, 3, 4 } ) {
		single.stride = stride;
		const auto checkFlat = [&]( const char * what, const rtIndirectSettings_t & settings, float part ) {
			const std::vector<idVec4> texels = run( settings, 0, base );
			const idStr label = va( "the sky, a texel %d pixels, %s", stride, what );
			for ( const region_t & region : flat ) {
				report( label.c_str(), region, compare( texels, region, 0.25f, [&]( int column, int ) { return skyAt( column, part, settings.alone, base ); } ), 2e-3f, 2e-3f );
			}
			bool alpha = !texels.empty();
			for ( const idVec4 & texel : texels ) {
				alpha = alpha && texel.w == base.w;
			}
			Check( alpha, va( "%s: the alpha stays", label.c_str() ) );
		};
		checkFlat( "added", single, 1.0f );
		rtIndirectSettings_t changed = single;
		changed.alone = true;
		checkFlat( "alone", changed, 1.0f );
		changed = single;
		changed.scale = 3.0f;
		changed.emissiveScale = 0.5f;
		checkFlat( "scaled", changed, 1.5f );
		// the limit is of the exposed luminance
		changed = single;
		changed.maxRadiance = 0.5f * skyLuminance * PRE_EXPOSURE;
		checkFlat( "limited", changed, 0.5f );
	}
	single.stride = 2;
	{
		const std::vector<idVec4> first = run( single, 0, base );
		const std::vector<idVec4> later = run( single, 7, base );
		Check( sameBytes( first, later ), va( "without a history every frame is the same bytes" ) );
	}
	// over the frames a constant stays what it is, and a leaning surface takes of an even glow what is above its own
	// horizon: ( 1 + cos 60 ) / 2
	rtIndirectSettings_t reference = single;
	reference.history = true;
	reference.reference = true;
	// a texel's mean direction over 64 rays is rough: its pixel within 15 %, the band within 2. WARP loses a ray or
	// two of a texel's 64 that leave almost along the floor
	{
		const std::vector<idVec4> texels = runFrames( reference, 64, base );
		const char * label = "the sky, 64 frames of the reference";
		const float lost = gpu.device.Features().warp ? 0.035f : 2e-3f;
		for ( const region_t & region : flat ) {
			report( label, region, compare( texels, region, 0.25f, [&]( int column, int ) { return skyAt( column, 1.0f, false, base ); } ), lost, 2e-3f );
		}
		for ( const region_t & region : leaning ) {
			report( label, region, compare( texels, region, 0.25f, [&]( int column, int ) { return skyAt( column, 0.75f, false, base ); } ), 0.15f, 0.02f );
		}
	}
	// NRD's REBLUR_DIFFUSE_SH on the grid. Its textures are half floats: the constant within half a percent (worst
	// 0.47 %), the leaning bands within 4 (mean 2.4)
	rtIndirectSettings_t throughNrd = single;
	throughNrd.history = true;
	throughNrd.denoiser = rtDenoiser_t::NRD;
	if ( idD3D12Nrd::Available() ) {
		for ( const int stride : { 1, 2, 3, 4 } ) {
			throughNrd.stride = stride;
			const std::vector<idVec4> texels = runFrames( throughNrd, 8, base );
			const idStr label = va( "the sky, 8 frames through NRD, a texel %d pixels", stride );
			for ( const region_t & region : flat ) {
				report( label.c_str(), region, compare( texels, region, 0.25f, [&]( int column, int ) { return skyAt( column, 1.0f, false, base ); } ),
					0.006f, 0.005f );
			}
			for ( const region_t & region : leaning ) {
				report( label.c_str(), region, compare( texels, region, 0.25f, [&]( int column, int ) { return skyAt( column, 0.75f, false, base ); } ),
					0.05f, 0.035f );
			}
		}
		throughNrd.stride = 2;
		rtIndirectSettings_t bare = throughNrd;
		bare.reblur = { false, false };
		const std::vector<idVec4> texels = runFrames( bare, 8, base );
		for ( const region_t & region : flat ) {
			report( "the sky, 8 frames through NRD without its stabilization and pre-pass", region,
				compare( texels, region, 0.25f, [&]( int column, int ) { return skyAt( column, 1.0f, false, base ); } ), 0.006f, 0.005f );
		}
	}

	// ---- the room ----
	const float bumpXY = 128.0f / 255.0f - 0.5f;
	idVec3 localNormal( bumpXY, bumpXY, idMath::Sqrt( idMath::Fabs( 2.0f * bumpXY * bumpXY - 0.25f ) ) );
	localNormal.Normalize();
	const idVec4 tangent4 = VertexDirection( verts[0].tangent );
	const idVec3 normal = VertexDirection( verts[0].normal ).ToVec3();
	const idVec3 tangent = tangent4.ToVec3();
	const idVec3 binormal = normal.Cross( tangent ) * tangent4.w;
	// What the floor at ( x, y ) takes of the wall under a lamp, both of colour 1: the interaction's N.L in the
	// wall's object space (x along y by 15, y along z by 6, z along x), times the two cosines over pi r^2.
	const auto fromWall = [&]( float x, float y, const idVec3 & lamp ) {
		constexpr float CELL = 1.0f;
		const idVec3 from( x, y, 0.02f + 0.001f * ( idVec3( x, y, 0.0f ) - eye ).Length() );
		const idVec3 lampObject( ( lamp.y + WALL_Y ) / SCALE_Y, lamp.z / SCALE_Z, lamp.x - WALL_X );
		double sum = 0.0;
		for ( float z = CELL * 0.5f; z < WALL_Z; z += CELL ) {
			for ( float along = -WALL_Y + CELL * 0.5f; along < WALL_Y; along += CELL ) {
				const idVec3 path = idVec3( WALL_X, along, z ) - from;
				if ( path.x <= 0.0f || path.z <= 0.0f ) {
					continue;
				}
				const idVec3 toLight = lampObject - idVec3( ( along + WALL_Y ) / SCALE_Y, z / SCALE_Z, 0.0f );
				idVec3 lightVector( tangent * toLight, binormal * toLight, normal * toLight );
				lightVector.Normalize();
				const float squared = path.LengthSqr();
				sum += Max( lightVector * localNormal, 0.0f ) * path.x * path.z / ( idMath::PI * squared * squared ) * ( CELL * CELL );
			}
		}
		return static_cast<float>( sum );
	};
	// what a white floor shows of the wall, exposed: r_rtDebug 7's picture
	const auto roomAt = [&]( int column, int row, std::span<const lamp_t> lamps, const idVec3 & wallColor ) {
		idVec3 sum = vec3_zero;
		for ( const lamp_t & lamp : lamps ) {
			const float part = fromWall( column - 31.5f, row - 31.5f, lamp.origin ) * PRE_EXPOSURE;
			for ( int c = 0; c < 3; c++ ) {
				sum[c] += R_SRGBToLinear( lamp.color[c] * wallColor[c] ) * part;
			}
		}
		return sum;
	};
	const region_t lit = { "before the wall", 28, 39, 10, 53 };
	const region_t shadowed = { "beside the wall no lamp reaches", 13, 19, 4, 59 };
	const region_t behind = { "behind the wall", 53, 63, 4, 59 };
	const auto nothing = []( int, int ) { return vec3_zero; };
	rtIndirectSettings_t whiteReference = reference;
	whiteReference.alone = true;

	const std::array<lamp_t, 1> oneLamp = { { { idVec3( 0.0f, 0.0f, 12.0f ), idVec3( 1.0f, 1.0f, 1.0f ) } } };
	const idVec3 red( 1.0f, 0.5f, 0.25f );
	if ( apply( oneLamp, red ) ) {
		const auto wanted = [&]( int column, int row ) { return roomAt( column, row, oneLamp, red ); };
		for ( const int stride : { 2, 1 } ) {
			whiteReference.stride = stride;
			const std::vector<idVec4> texels = runFrames( whiteReference, 128, dark );
			const idStr label = va( "the room, 128 frames of the reference, a texel %d pixels", stride );
			// a ray in ten meets the wall: a pixel is rough, the region's mean is not
			report( label.c_str(), lit, compare( texels, lit, 1e-3f, wanted ), 0.35f, 0.03f );
			report( label.c_str(), shadowed, compare( texels, shadowed, 1.0f, nothing ), 1e-5f, 1e-5f );
			report( label.c_str(), behind, compare( texels, behind, 1.0f, nothing ), 1e-5f, 1e-5f );
			// by its own normal: more toward the wall, less away from it
			if ( texels.size() == static_cast<size_t>( SIZE * SIZE ) ) {
				for ( const bool toward : { true, false } ) {
					const int * columns = toward ? TOWARD : AWAY;
					double got = 0.0;
					double flatWant = 0.0;
					for ( int row = 16; row < 48; row++ ) {
						for ( int column = columns[0]; column < columns[1]; column++ ) {
							got += texels[static_cast<size_t>( row ) * SIZE + column].x;
							flatWant += wanted( column, row ).x;
						}
					}
					const double ratio = got / flatWant;
					Check( toward ? ( ratio > 1.3 && ratio < 3.0 ) : ( ratio > 0.05 && ratio < 0.7 ), va( "%s: a floor leaning %s the wall takes "
																										  "%g of a flat one's",
																										  label.c_str(), toward ? "toward" : "away from", ratio ) );
				}
			}
		}
		// the reference's means: the same frames again are the same bytes, a screenshot reads them and leaves them,
		// a frame that cannot trace shows them, and without them nothing is added
		whiteReference.stride = 2;
		const std::vector<idVec4> texels = runFrames( whiteReference, 16, dark );
		Check( sameBytes( texels, runFrames( whiteReference, 16, dark ) ), va( "the reference: the same frames of another epoch give "
																			   "the same bytes" ) );
		const std::vector<idVec4> shot = run( whiteReference, 16, dark, false );
		const std::vector<idVec4> stored = run( whiteReference, 16, dark );
		Check( !sameBytes( shot, texels ) && sameBytes( shot, stored ), va( "the reference: the frame after a screenshot is the one "
																			"without it" ) );
		scene.rt.Invalidate();
		Check( sameBytes( run( whiteReference, 17, dark ), stored ), va( "the reference: a frame that cannot trace shows the means" ) );
		epoch++;
		const std::vector<idVec4> empty = run( whiteReference, 0, base );
		report( "the room, nothing to trace and no means", { "the floor", 0, 63, 0, 63 },
			compare( empty, { "the floor", 0, 63, 0, 63 }, 1.0f, [&]( int, int ) { return base.ToVec3(); } ), 1e-3f, 1e-3f );
	}
	// through NRD, as the game runs it
	rtIndirectSettings_t whiteNrd = single;
	whiteNrd.history = true;
	whiteNrd.alone = true;
	whiteNrd.stride = 2;
	whiteNrd.denoiser = rtDenoiser_t::NRD;
	if ( idD3D12Nrd::Available() && apply( oneLamp, red ) ) {
		// NRD's radii are a full frame's: on 64 x 64 pixels they spread the light over the floor, which no edge of the
		// G-buffer parts. What it keeps is the floor's sum, as the reference has it (the CPU's holds only where the
		// light falls: the reference's whole floor is 0.82 of it), and the light's place.
		const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;
		const auto luminance = []( const idVec4 & c ) { return 0.25 * c.x + 0.5 * c.y + 0.25 * c.z; };
		const auto regionMean = [&]( const std::vector<idVec4> & texels, const region_t & region ) {
			double sum = 0.0;
			for ( int row = region.row0; row <= region.row1 && texels.size() == numTexels; row++ ) {
				for ( int column = region.column0; column <= region.column1; column++ ) {
					sum += luminance( texels[static_cast<size_t>( row ) * SIZE + column] );
				}
			}
			return sum / ( ( region.row1 - region.row0 + 1 ) * ( region.column1 - region.column0 + 1 ) );
		};
		// the floor but the hole and the leaning bands, which a bumped normal takes otherwise
		const std::array<region_t, 3> floorParts = { { { "left", 0, 7, 0, 63 }, { "middle", 12, 39, 0, 63 }, { "right", 48, 63, 0, 63 } } };
		const auto floorSum = [&]( const std::vector<idVec4> & texels ) {
			double sum = 0.0;
			for ( const region_t & part : floorParts ) {
				sum += regionMean( texels, part ) * ( part.column1 - part.column0 + 1 );
			}
			return sum;
		};
		whiteReference.stride = whiteNrd.stride;
		const double referenceSum = Max( floorSum( runFrames( whiteReference, 128, dark ) ), 1e-9 );
		const auto checkRoom = [&]( const char * label, const std::vector<idVec4> & texels, double sumError, double contrast ) {
			const double sum = floorSum( texels ) / referenceSum;
			const double ratio = regionMean( texels, lit ) / Max( Max( regionMean( texels, shadowed ), regionMean( texels, behind ) ), 1e-9 );
			Check( idMath::Fabs( static_cast<float>( sum - 1.0 ) ) <= sumError && ratio >= contrast, va( "%s: the floor's sum %g of the "
																										 "reference's (%g off allowed), before the wall %g times beside or behind it (%g at least)",
																										 label, sum, sumError, ratio, contrast ) );
		};
		// a first frame is NRD's spatial passes alone: 0.99 of the sum, as bright beside the wall as before it
		// right after the sky at the same stride: a cut keeps nothing of it (NRD's RESTART left 4.3 times the light)
		runFrames( throughNrd, 8, base );
		checkRoom( "the room, a first frame through NRD", runFrames( whiteNrd, 1, dark ), 0.03, 0.0 );
		// 0.94 of the sum and 1.5 times
		std::vector<idVec4> texels = runFrames( whiteNrd, 32, dark );
		checkRoom( "the room, 32 frames through NRD", texels, 0.1, 1.3 );
		const std::vector<idVec4> again = runFrames( whiteNrd, 32, dark );
		Check( sameBytes( texels, again ), va( "NRD: the same frames of another epoch give the same bytes" ) );
		// a screenshot's instance starts anew and leaves the eye's as it is
		const std::vector<idVec4> shot = run( whiteNrd, 32, dark, false );
		const std::vector<idVec4> nextStored = run( whiteNrd, 32, dark );
		runFrames( whiteNrd, 32, dark );
		Check( !shot.empty() && sameBytes( nextStored, run( whiteNrd, 32, dark ) ), va( "NRD: the frame after a screenshot is the one "
																						"without it" ) );
		// NRD's last output stands while nothing can be traced, and with none of the epoch nothing is added
		scene.rt.Invalidate();
		const std::vector<idVec4> held = run( whiteNrd, 33, dark );
		Check( sameBytes( held, nextStored ), va( "NRD: a frame that cannot trace shows NRD's last output" ) );
		epoch++;
		const std::vector<idVec4> empty = run( whiteNrd, 0, base );
		report( "the room through NRD, nothing to trace and no output", { "the floor", 0, 63, 0, 63 },
			compare( empty, { "the floor", 0, 63, 0, 63 }, 1.0f, [&]( int, int ) { return base.ToVec3(); } ), 1e-3f, 1e-3f );
	}

	// two lamps of other colours: one is picked per ray, and the mean is their sum
	const std::array<lamp_t, 2> twoLamps = { { { idVec3( 0.0f, 0.0f, 12.0f ), idVec3( 0.25f, 0.25f, 0.5f ) },
		{ idVec3( 0.0f, 10.0f, 6.0f ), idVec3( 0.75f, 0.5f, 0.25f ) } } };
	const idVec3 whiteWall( 1.0f, 1.0f, 1.0f );
	if ( apply( twoLamps, whiteWall ) ) {
		whiteReference.stride = 2;
		const std::vector<idVec4> texels = runFrames( whiteReference, 128, dark );
		// the blue comes with the lamp picked less often, a few rays per pixel: only the mean tells
		report( "two lamps, 128 frames of the reference", lit, compare( texels, lit, 1e-3f, [&]( int column, int row ) { return roomAt( column, row, twoLamps, whiteWall ); } ), 1.0f, 0.03f );
		report( "two lamps, 128 frames of the reference", shadowed, compare( texels, shadowed, 1.0f, nothing ), 1e-5f, 1e-5f );
	}

	release();
	CheckNoLayerErrors( gpu );
}

/*
	idD3D12RtPasses::Reflections (R20) with glossy pixels, over a floor at z = 0 that an eye at ( shift, 0, 64 ) sees
	straight down with perspective: a pixel of the floor a unit, x its column - 31.5 + shift, y its row - 31.5, at
	clip w 64. Its G-buffer holds the normal +z, an F0 and, per band, a roughness k / 255.

	  sky      an emissive quad over all of it at z = 40: every ray brings the same, so one frame is exact at any
	           roughness: the sky times the pixel's Fresnel and the fade toward the roughest that reflects
	  ceiling  at z = 16, emissive where x < 0 and black beyond. A mirror shows the line; a rougher band the part of
	           its lobe that meets the emissive half, which the CPU sums over the lobe's facets as the eye sees them

	Under an eye that moves along x the line's image moves a fifth slower than the floor does: a history taken only
	where the floor was would smear it over the pixels beside the line.
*/
void RtGlossy( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	idTestCopies & fixture = scene.rays.fixture;
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr float PRE_EXPOSURE = 2.0f;
	constexpr float EYE = 64.0f;
	constexpr float NEAR_PLANE = 1.0f;
	constexpr float FAR_PLANE = 256.0f;
	constexpr float DEPTH_A = ( FAR_PLANE + NEAR_PLANE ) / ( FAR_PLANE - NEAR_PLANE );
	constexpr float DEPTH_B = -2.0f * FAR_PLANE * NEAR_PLANE / ( FAR_PLANE - NEAR_PLANE );
	constexpr float FLOOR_DEPTH = 0.5f * ( DEPTH_A + DEPTH_B / EYE ) + 0.5f;
	constexpr float CEILING = 16.0f;
	constexpr float EXTENT = 1024.0f; // of the ceiling's halves
	// rtReflectionSettings_t's defaults and the backend's fade
	constexpr float MAX_ROUGHNESS = 0.6f;
	constexpr float FADE = 0.15f;
	constexpr float MIRROR = 0.08f;
	const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;
	const idVec4 base( 0.1f, 0.2f, 0.3f, 0.5f );
	const idVec4 dark( 0.0f, 0.0f, 0.0f, 0.5f );
	const idVec3 sky( 1.0f, R_SRGBToLinear( 0.25f ), 0.0f );
	// what an sRGB target holds exactly
	const idVec3 tint( 1.0f, R_SRGBToLinear( 188.0f / 255.0f ), R_SRGBToLinear( 137.0f / 255.0f ) );
	const idVec3 whole( 1.0f, 1.0f, 1.0f );
	const idVec3 leaning( idMath::Sin( DEG2RAD( 60.0f ) ), 0.0f, idMath::Cos( DEG2RAD( 60.0f ) ) );

	// the quad of corners 0..4 with its normal toward the side Doom 3 draws, -z
	std::array<idDrawVert, 4> verts;
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz = corners[i];
		verts[i].SetTexCoord( corners[i].x * 0.25f, corners[i].y * 0.25f );
		verts[i].SetNormal( idVec3( 0.0f, 0.0f, -1.0f ) );
		verts[i].SetTangent( idVec3( 1.0f, 0.0f, 0.0f ) );
		verts[i].SetBiTangentSign( 1.0f );
	}
	const bufferHandle_t vertexBuffer = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, sizeof( verts ), verts.data() );
	const bufferHandle_t indexBuffer = gpu.buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC,
		static_cast<int>( idTestRayScene::INDEXES.size() * sizeof( triIndex_t ) ), idTestRayScene::INDEXES.data() );
	const auto texture = [&]( std::array<byte, 4> texel, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		if ( handle != textureHandle_t::NONE ) {
			gpu.textures.Upload( handle, 0, 0, 1, 1, texel.data(), 0 );
		}
		return handle;
	};
	const textureHandle_t diffuse = texture( { 128, 128, 0, 255 }, "test glossy diffuse" );
	const textureHandle_t bump = texture( { 128, 128, 128, 128 }, "test glossy bump" );
	const textureHandle_t white = texture( { 255, 255, 255, 255 }, "test glossy white" );
	idD3D12RtPasses rtPasses( gpu.device, scene.rays.computeRoot, fixture.passes, gpu.samplers, gpu.buffers, gpu.textures, gpu.barriers );
	idD3D12RtHistory history( gpu.device, gpu.graveyard, gpu.srvPool );
	idD3D12Nrd nrd( gpu.device, gpu.library, gpu.graveyard, gpu.srvPool, fixture.passes, scene.rays.computeRoot );
	rtPasses.CreateDefaults();
	rtPasses.SetNrd( &nrd );
	const auto release = [&]() {
		gpu.WaitIdle();
		history.Drop();
		nrd.Drop();
		rtPasses.DestroyDefaults();
		gpu.buffers.Destroy( vertexBuffer );
		gpu.buffers.Destroy( indexBuffer );
		gpu.textures.Destroy( diffuse );
		gpu.textures.Destroy( bump );
		gpu.textures.Destroy( white );
	};
	idD3D12SceneTarget & target = fixture.scene;
	target.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && diffuse != textureHandle_t::NONE
				 && bump != textureHandle_t::NONE && white != textureHandle_t::NONE && target.Color( true ).resource != nullptr && target.EnsureGBuffer(),
			 va( "the geometry, the textures, the HDR scene and the G-buffer" ) ) ) {
		release();
		return;
	}

	constexpr int DIFFUSE = static_cast<int>( gpuSceneTexture_t::DIFFUSE );
	constexpr int BUMP = static_cast<int>( gpuSceneTexture_t::BUMP );
	constexpr int EMISSIVE = static_cast<int>( gpuSceneTexture_t::EMISSIVE );
	constexpr uint32 CASTER = gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW;
	uint32 sceneSequence = 0;
	std::array<gpuSceneLightWrite_t, 2> lights;
	// The sky, or the ceiling of two halves: a full update, built. Without lamps only what is emitted comes back;
	// with them the half that glowed is white under a red and a blue lamp at one place.
	const auto apply = [&]( bool ceiling, bool lamps = false ) {
		rtTestFrame_t frame( ++sceneSequence, true );
		// a quad of the model over x0..x1 and all of y at z, its drawn side down
		const auto quad = [&]( int record, float x0, float x1, float y, float z ) -> gpuSceneTestWrite_t & {
			frame.Write( record, 0, 6, CASTER );
			gpuSceneInstance_t & instance = frame.Instance( static_cast<uint32>( record ), GpuScene_InstanceMask( GpuScene_Group( CASTER ), true, true ),
				0x700, idVec3( x0, -y, z ) );
			instance.transform[0][0] = ( x1 - x0 ) * 0.25f;
			instance.transform[1][1] = y * 0.5f;
			gpuSceneTestWrite_t & write = frame.writes.back();
			write.record.flags = CASTER;
			for ( auto & rows : write.material.matrices ) {
				rows[0] = idVec4( 1.0f, 0.0f, 0.0f, 0.0f );
				rows[1] = idVec4( 0.0f, 1.0f, 0.0f, 0.0f );
			}
			return write;
		};
		const auto emits = []( gpuSceneTestWrite_t & write, textureHandle_t image ) {
			write.textures[EMISSIVE] = image;
			write.material.colors[2] = idVec4( 1.0f, 0.25f, 0.0f, 1.0f );
		};
		if ( ceiling ) {
			gpuSceneTestWrite_t & bright = quad( 0, -EXTENT, 0.0f, EXTENT, CEILING );
			if ( lamps ) {
				bright.textures[DIFFUSE] = diffuse;
				bright.textures[BUMP] = bump;
				bright.material.colors[0] = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
			} else {
				emits( bright, white );
			}
			gpuSceneTestWrite_t & black = quad( 1, 0.0f, EXTENT, EXTENT, CEILING );
			black.textures[DIFFUSE] = diffuse;
			black.textures[BUMP] = bump;
		} else {
			// so wide that a ray a hundredth off the floor's plane still meets it
			constexpr float REACH = 1e6f;
			emits( quad( 0, -REACH, REACH, REACH, 40.0f ), white );
		}
		const int numLamps = ( ceiling && lamps ) ? 2 : 0;
		for ( int i = 0; i < numLamps; i++ ) {
			// a point light of radius 80 under the lit half: its projection and falloff map its bounds onto [0, 1]
			constexpr float RADIUS = 80.0f;
			const idVec3 origin( -16.0f, 0.0f, 2.0f );
			gpuSceneLightWrite_t & light = lights[i];
			memset( &light, 0, sizeof( light ) );
			light.light.origin.Set( origin.x, origin.y, origin.z, 1.0f );
			light.light.project[0].Set( 0.5f / RADIUS, 0.0f, 0.0f, 0.5f - origin.x * 0.5f / RADIUS );
			light.light.project[1].Set( 0.0f, 0.5f / RADIUS, 0.0f, 0.5f - origin.y * 0.5f / RADIUS );
			light.light.project[2].Set( 0.0f, 0.0f, 0.0f, 1.0f );
			light.light.project[3].Set( 0.0f, 0.0f, 0.5f / RADIUS, 0.5f - origin.z * 0.5f / RADIUS );
			light.light.color.Set( ( i == 0 ) ? 1.0f : 0.0f, 0.0f, ( i == 0 ) ? 0.0f : 1.0f, 1.0f );
			light.light.boundsMin.Set( origin.x - RADIUS, origin.y - RADIUS, origin.z - RADIUS, 0.0f );
			light.light.boundsMax.Set( origin.x + RADIUS, origin.y + RADIUS, origin.z + RADIUS, 0.0f );
			light.textures[0] = white;
			light.textures[1] = white;
		}
		frame.frame.lights = ( numLamps > 0 ) ? lights.data() : nullptr;
		frame.frame.numLights = numLamps;
		gpuSceneStats_t stats;
		fixture.Bind();
		const int instances = static_cast<int>( frame.instances.size() );
		return Check( scene.gpuScene.Update( frame.Update( vertexBuffer, indexBuffer ) ) && scene.gpuScene.NumLights() == numLamps
				&& scene.rt.Build( scene.rays.graph, scene.gpuScene, nullptr, stats ) && stats.tlasInstances == instances && stats.waiting == 0,
			va( "update %u and its build: %s", sceneSequence, RtStats( stats ).c_str() ) );
	};

	// columns or rows [first, end) of the G-buffer's material
	struct band_t {
		int first, end;
		idVec3 f0;
		float roughness;
		bool lean; // the normal 60 degrees toward +x
	};
	// the floor: its depth, the G-buffer's bands, its motion against the frame before, the scene's colour
	const float leanCode = OctahedralRef( leaning ).x;
	const auto prepare = [&]( const idVec4 & color, std::span<const band_t> bands, bool rows, float motion ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & depth = target.Depth();
		idD3D12SceneTarget::surface_t & sceneColor = target.Color( true );
		gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Transition( *sceneColor.resource.Get(), sceneColor.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
			idD3D12SceneTarget::surface_t & g = target.GBuffer( i );
			gpu.barriers.Transition( *g.resource.Get(), g.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		ID3D12GraphicsCommandList4 & list = gpu.List();
		list.ClearDepthStencilView( target.Dsv(), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, FLOOR_DEPTH, 0, 0, nullptr );
		list.ClearRenderTargetView( target.Rtv( false, true ), color.ToFloatPtr(), 0, nullptr );
		const auto rtvs = target.GBufferRtvs();
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const float moved[4] = { motion, 0.0f, 0.0f, 0.0f };
		const float drawn[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		const float lean[4] = { leanCode, 0.0f, 0.0f, 0.0f };
		list.ClearRenderTargetView( rtvs[0], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[1], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[2], moved, 0, nullptr );
		list.ClearRenderTargetView( rtvs[3], drawn, 0, nullptr );
		list.ClearRenderTargetView( rtvs[idD3D12SceneTarget::GBUFFER_ID], zero, 0, nullptr );
		for ( const band_t & band : bands ) {
			const D3D12_RECT rect = rows ? D3D12_RECT{ 0, band.first, SIZE, band.end } : D3D12_RECT{ band.first, 0, band.end, SIZE };
			const float material[4] = { band.f0.x, band.f0.y, band.f0.z, band.roughness };
			list.ClearRenderTargetView( rtvs[1], material, 1, &rect );
			if ( band.lean ) {
				list.ClearRenderTargetView( rtvs[0], lean, 1, &rect );
			}
		}
	};
	const auto worldToClip = [&]( float shift ) {
		const float scale = EYE / 32.0f;
		return idRenderMatrix( scale, 0.0f, 0.0f, -scale * shift,
			0.0f, scale, 0.0f, 0.0f,
			0.0f, 0.0f, -DEPTH_A, DEPTH_A * EYE + DEPTH_B,
			0.0f, 0.0f, -1.0f, EYE );
	};
	const auto viewOf = [&]( float shift, float before, uint32 epoch, uint32 sequence, bool store ) {
		rtView_t view;
		const idRenderMatrix now = worldToClip( shift );
		const idRenderMatrix then = worldToClip( before );
		// worldToClip's two halves as GL has them, columns one after the other: the eye looks down -z
		const auto modelView = []( float x, float ( &m )[16] ) {
			memset( m, 0, sizeof( m ) );
			m[0] = m[5] = m[10] = m[15] = 1.0f;
			m[12] = -x;
			m[14] = -EYE;
		};
		const auto projection = []( float ( &m )[16] ) {
			memset( m, 0, sizeof( m ) );
			m[0] = m[5] = EYE / 32.0f;
			m[10] = -DEPTH_A;
			m[11] = -1.0f;
			m[14] = DEPTH_B;
		};
		modelView( shift, view.worldToView );
		modelView( before, view.prevWorldToView );
		projection( view.viewToClip );
		projection( view.prevViewToClip );
		view.frameMs = ( sequence > 0 ) ? 1000.0f / 60.0f : 0.0f;
		idRenderMatrix inverse;
		if ( !idRenderMatrix::Inverse( now, inverse ) ) {
			Check( false, "the view inverts" );
		}
		for ( int row = 0; row < 4; row++ ) {
			for ( int column = 0; column < 4; column++ ) {
				view.clipToWorld[row][column] = inverse[row][column];
				view.worldToClip[row][column] = now[row][column];
				view.prevWorldToClip[row][column] = then[row][column];
			}
		}
		view.origin[0] = shift;
		view.origin[2] = EYE;
		view.pixelSpread = 1.0f / EYE;
		view.epoch = epoch;
		view.sequence = sequence;
		view.store = store;
		return view;
	};
	struct shot_t {
		std::span<const band_t> bands;
		bool rows = false;
		uint32 sequence = 0;
		idVec4 color = vec4_zero;
		bool store = true;
		float shift = 0.0f;	 // of the eye along x
		float before = 0.0f; // its shift the frame before
		int width = SIZE;	 // of the viewport, a part of the scene from its left
	};
	uint32 epoch = 0;
	const auto run = [&]( const rtReflectionSettings_t & settings, const shot_t & shot ) {
		// the floor was where the eye was not: GL's motion, this frame's pixel less the one before's
		prepare( shot.color, shot.bands, shot.rows, shot.before - shot.shift );
		const rtView_t view = viewOf( shot.shift, shot.before, epoch, shot.sequence, shot.store );
		const renderRect_t rect = { 0, 0, shot.width, SIZE };
		scene.rays.TraceAndComposite(
			[&]() { rtPasses.TraceReflections( scene.rays.graph, target, history, scene.rt, scene.gpuScene, settings, view, rect, nullptr ); },
			[&]() { rtPasses.CompositeReflections( scene.rays.graph, target, settings, view, rect, PRE_EXPOSURE, nullptr ); } );
		std::vector<idVec4> texels = ReadFloatSurface( gpu, target.Color( true ) );
		// the read waited for the GPU: what the frame took of the ring is free again
		fixture.constants.CloseChunk( gpu.WaitedFence() );
		fixture.constants.Retire( gpu.WaitedFence() );
		return texels;
	};
	// frames 0 .. count - 1 of a new epoch: the last one's scene
	const auto runFrames = [&]( const rtReflectionSettings_t & settings, shot_t shot, int count ) {
		epoch++;
		std::vector<idVec4> texels;
		for ( int i = 0; i < count; i++ ) {
			shot.sequence = static_cast<uint32>( i );
			texels = run( settings, shot );
		}
		return texels;
	};
	const auto sameRows = [&]( const std::vector<idVec4> & a, const std::vector<idVec4> & b, int first, int end ) {
		return a.size() == numTexels && b.size() == numTexels
			&& memcmp( &a[static_cast<size_t>( first ) * SIZE], &b[static_cast<size_t>( first ) * SIZE], static_cast<size_t>( end - first ) * SIZE * sizeof( idVec4 ) ) == 0;
	};

	struct region_t {
		const char * name;
		int column0, column1, row0, row1; // inclusive
	};
	struct error_t {
		float worst = 0.0f;		// of a pixel's channel, as a part of what is wanted or of least
		float mean = 0.0f;		// of the region's mean
		idVec4 got = vec4_zero; // the worst pixel
		idVec3 want = vec3_zero;
	};
	const auto compare = [&]( const std::vector<idVec4> & texels, const region_t & region, float least, auto && want ) {
		error_t result;
		if ( texels.size() != numTexels ) {
			result.worst = result.mean = idMath::INFINITY;
			return result;
		}
		double sumGot[3] = {};
		double sumWant[3] = {};
		int count = 0;
		for ( int row = region.row0; row <= region.row1; row++ ) {
			for ( int column = region.column0; column <= region.column1; column++ ) {
				const idVec3 wanted = want( column, row );
				const idVec4 & got = texels[static_cast<size_t>( row ) * SIZE + column];
				for ( int c = 0; c < 3; c++ ) {
					const float error = idMath::Fabs( got[c] - wanted[c] ) / Max( least, idMath::Fabs( wanted[c] ) );
					if ( error > result.worst ) {
						result.worst = error;
						result.got = got;
						result.want = wanted;
					}
					sumGot[c] += got[c];
					sumWant[c] += wanted[c];
				}
				count++;
			}
		}
		for ( int c = 0; c < 3; c++ ) {
			const double error = idMath::Fabs( static_cast<float>( sumGot[c] - sumWant[c] ) ) / Max( static_cast<double>( least ) * count, sumWant[c] );
			result.mean = Max( result.mean, static_cast<float>( error ) );
		}
		return result;
	};
	const auto report = [&]( const char * label, const region_t & region, const error_t & error, float worst, float mean ) {
		Check( error.worst <= worst && error.mean <= mean, va( "%s, %s: worst %g (%g allowed), mean %g (%g), %s for %s", label, region.name, error.worst, worst, error.mean, mean, error.got.ToString(), error.want.ToString() ) );
	};
	const auto bandAt = []( std::span<const band_t> bands, int at ) -> const band_t & {
		for ( const band_t & band : bands ) {
			if ( at >= band.first && at < band.end ) {
				return band;
			}
		}
		return bands.front();
	};
	const auto fadeOf = [&]( const band_t & band ) { return idMath::ClampFloat( 0.0f, 1.0f, ( MAX_ROUGHNESS - band.roughness ) / FADE ); };
	// The surface's part of what its rays met (internal/rtComposite.hlsl): Schlick's Fresnel times the fade.
	const auto surfacePart = [&]( const band_t & band, int column, int row ) {
		const float fade = fadeOf( band );
		if ( fade <= 0.0f || band.f0 == vec3_zero ) {
			return vec3_zero;
		}
		idVec3 view = idVec3( column - 31.5f, row - 31.5f, 0.0f ) - idVec3( 0.0f, 0.0f, EYE );
		view.Normalize();
		const float facing = idMath::ClampFloat( 0.0f, 1.0f, -( view * ( band.lean ? leaning : idVec3( 0.0f, 0.0f, 1.0f ) ) ) );
		const float grazing = idMath::Pow( 1.0f - facing, 5.0f );
		idVec3 part;
		for ( int c = 0; c < 3; c++ ) {
			part[c] = ( band.f0[c] + ( Max( 1.0f - band.roughness, band.f0[c] ) - band.f0[c] ) * grazing ) * fade;
		}
		return part;
	};

	// ---- the sky: the same from everywhere ----
	if ( !apply( false ) ) {
		release();
		return;
	}
	const std::array<band_t, 7> skyBands = { {
		{ 0, 8, tint, 0.0f, false },
		{ 8, 20, tint, 26.0f / 255.0f, false },
		{ 20, 32, tint, 77.0f / 255.0f, false },
		{ 32, 44, tint, 128.0f / 255.0f, false },
		{ 44, 52, tint, 77.0f / 255.0f, true },
		{ 52, 58, vec3_zero, 77.0f / 255.0f, false },
		{ 58, 64, tint, 204.0f / 255.0f, false },
	} };
	const std::array<region_t, 7> skyRegions = { {
		{ "a mirror", 0, 7, 0, 63 },
		{ "roughness 0.1", 8, 19, 0, 63 },
		{ "roughness 0.3", 20, 31, 0, 63 },
		{ "roughness 0.5, fading", 32, 43, 0, 63 },
		{ "a leaning normal", 44, 51, 0, 63 },
		{ "F0 0", 52, 57, 0, 63 },
		{ "too rough", 58, 63, 0, 63 },
	} };
	rtReflectionSettings_t single;
	single.enabled = true;
	single.denoiser = rtDenoiser_t::NONE;
	single.history = false;
	single.distance = 1e7f;
	rtReflectionSettings_t reference = single;
	reference.history = true;
	reference.reference = true;
	const shot_t skyShot = { skyBands, false, 0, base };
	// lost: WARP misses the sky with a ray or two of a pixel's 16 that leave almost along the floor
	const auto checkSky = [&]( const char * what, const rtReflectionSettings_t & settings, int frames, float lost = 2e-3f, float mean = 2e-3f ) {
		const std::vector<idVec4> texels = ( frames > 1 ) ? runFrames( settings, skyShot, frames ) : run( settings, skyShot );
		const idStr label = va( "the sky, %s", what );
		for ( const region_t & region : skyRegions ) {
			report( label.c_str(), region, compare( texels, region, 0.25f, [&]( int column, int row ) {
				const idVec3 part = surfacePart( bandAt( skyBands, column ), column, row ) * ( settings.scale * PRE_EXPOSURE );
				const idVec3 added( sky.x * part.x, sky.y * part.y, sky.z * part.z );
				return settings.alone ? added : base.ToVec3() + added;
			} ),
				lost, mean );
		}
		bool alpha = !texels.empty();
		for ( const idVec4 & texel : texels ) {
			alpha = alpha && texel.w == base.w;
		}
		Check( alpha, va( "%s: the alpha stays", label.c_str() ) );
	};
	checkSky( "one frame", single, 1 );
	rtReflectionSettings_t changed = single;
	changed.alone = true;
	checkSky( "alone", changed, 1 );
	changed = single;
	changed.scale = 3.0f;
	checkSky( "scaled", changed, 1 );
	changed = single;
	changed.glossy = false;
	checkSky( "every pixel a mirror", changed, 1 );
	// over the frames and the neighbours a constant stays what it is
	checkSky( "16 frames of the reference", reference, 16, gpu.device.Features().warp ? 0.13f : 2e-3f );
	rtReflectionSettings_t throughNrd = single;
	throughNrd.history = true;
	throughNrd.denoiser = rtDenoiser_t::NRD;
	if ( idD3D12Nrd::Available() ) {
		// measured: a pixel 0.005 and a region's mean 0.004 dark (REBLUR's YCoCg in half floats)
		checkSky( "8 frames through NRD", throughNrd, 8, 0.01f, 0.006f );
		// half the glossy pixels trace a frame, the mirrors all
		rtReflectionSettings_t checkered = throughNrd;
		checkered.checkerboard = true;
		checkSky( "8 frames through NRD's checkerboard", checkered, 8, 0.01f, 0.006f );
		rtReflectionSettings_t bare = throughNrd;
		bare.reblur = { false, false };
		checkSky( "8 frames through NRD without its stabilization and pre-pass", bare, 8, 0.01f, 0.006f );
		// a resolution scale: the viewport a part of the scene that changes, which makes NRD's textures again no more
		const uint32 made = nrd.Made();
		shot_t part = skyShot;
		part.width = SIZE - 8;
		runFrames( throughNrd, part, 4 );
		Check( nrd.Made() == made, va( "NRD keeps its textures for a part of the scene (%u made, %u before)", nrd.Made(), made ) );
		checkSky( "8 frames through NRD after a part of the scene", throughNrd, 8, 0.01f, 0.006f );
	}
	changed = single;
	changed.history = true;
	checkSky( "one frame unfiltered, with a history", changed, 1 );
	// ---- the ceiling of two halves ----
	const std::array<band_t, 4> ceilingBands = { {
		{ 0, 16, whole, 0.0f, false },
		{ 16, 32, whole, 26.0f / 255.0f, false },
		{ 32, 48, whole, 77.0f / 255.0f, false },
		{ 48, 64, whole, 128.0f / 255.0f, false },
	} };
	const std::array<const char *, 4> ceilingNames = { "the mirror", "roughness 0.1", "roughness 0.3", "roughness 0.5" };
	constexpr int MARGIN = 2;			   // rows of a band beside another one
	constexpr int PROFILE[2] = { 16, 48 }; // columns [first, end) about the line
	// The part of a pixel's rays that meets the emissive half, over the facets of its GGX lobe, reflected as
	// internal/rtReflect.hlsl does. Two ways: the facets drawn as the shader draws them (include/rtReflection.hlsli's
	// RtGgxVisibleNormal, the first `kept` of the lobe), and drawn by the lobe's own density, each as the eye sees
	// it (its cosine toward the eye over the one toward the normal). Of the whole lobe the two must agree.
	constexpr int FACETS = 192;
	constexpr int TURNS = 96;
	constexpr float LOBE_KEPT = 0.9f; // RT_REFLECT_LOBE
	std::array<float, TURNS> turnCos, turnSin;
	for ( int j = 0; j < TURNS; j++ ) {
		idMath::SinCos( idMath::TWO_PI * ( j + 0.5f ) / TURNS, turnSin[j], turnCos[j] );
	}
	const auto brightPart = [&]( int column, int row, float roughness, float kept, bool byDensity ) {
		const idVec3 position( column - 31.5f, row - 31.5f, 0.0f );
		idVec3 view = position - idVec3( 0.0f, 0.0f, EYE );
		const float eyeDistance = view.Normalize();
		const idVec3 from = position + idVec3( 0.0f, 0.0f, 0.02f + 0.001f * eyeDistance );
		const auto meets = [&]( idVec3 direction ) {
			if ( direction.z < 0.01f ) {
				direction.z = 0.01f;
				direction.Normalize();
			}
			const idVec3 hit = from + direction * ( ( CEILING - from.z ) / direction.z );
			return hit.x < 0.0f && hit.x > -EXTENT && idMath::Fabs( hit.y ) < EXTENT;
		};
		if ( roughness < MIRROR ) {
			return meets( idVec3( view.x, view.y, -view.z ) ) ? 1.0f : 0.0f;
		}
		// the shader's frame of the normal +z: right is -y, up is +x
		const float alpha = roughness * roughness;
		idVec3 toEye( view.y, -view.x, Max( -view.z, 0.05f ) );
		toEye.Normalize();
		idVec3 stretched( toEye.x * alpha, toEye.y * alpha, toEye.z );
		stretched.Normalize();
		double sum = 0.0;
		double total = 0.0;
		for ( int i = 0; i < FACETS; i++ ) {
			const float u = ( i + 0.5f ) / FACETS;
			const float tangent = alpha * idMath::Sqrt( u / ( 1.0f - u ) );
			const float cosine = 1.0f / idMath::Sqrt( 1.0f + tangent * tangent );
			// the shader's: a point of the sphere's cap above the stretched view's horizon
			const float capZ = ( 1.0f - u * kept ) * ( 1.0f + stretched.z ) - stretched.z;
			const float capSine = idMath::Sqrt( idMath::ClampFloat( 0.0f, 1.0f, 1.0f - capZ * capZ ) );
			for ( int j = 0; j < TURNS; j++ ) {
				idVec3 facet( tangent * cosine * turnCos[j], tangent * cosine * turnSin[j], cosine );
				float weight = 1.0f;
				if ( byDensity ) {
					weight = ( toEye * facet ) / cosine;
					if ( weight <= 0.0f ) {
						continue;
					}
				} else {
					const idVec3 cap( capSine * turnCos[j] + stretched.x, capSine * turnSin[j] + stretched.y, capZ + stretched.z );
					facet.Set( cap.x * alpha, cap.y * alpha, Max( cap.z, 1e-6f ) );
					facet.Normalize();
				}
				const idVec3 out = facet * ( 2.0f * ( toEye * facet ) ) - toEye;
				total += weight;
				if ( meets( idVec3( out.y, -out.x, out.z ) ) ) {
					sum += weight;
				}
			}
		}
		return static_cast<float>( sum / total );
	};
	std::vector<float> parts( numTexels, 0.0f );
	float apart = 0.0f;
	for ( const band_t & band : ceilingBands ) {
		for ( int row = band.first; row < band.end; row++ ) {
			for ( int column = PROFILE[0]; column < PROFILE[1]; column++ ) {
				parts[static_cast<size_t>( row ) * SIZE + column] = brightPart( column, row, band.roughness, LOBE_KEPT, false );
				// a row of each band: the shader's facets are the lobe's as the eye sees it
				if ( row == band.first + MARGIN ) {
					apart = Max( apart, idMath::Fabs( brightPart( column, row, band.roughness, 1.0f, false ) - brightPart( column, row, band.roughness, 1.0f, true ) ) );
				}
			}
		}
	}
	Check( apart < 0.01f, va( "the facets drawn as the shader draws them and by the lobe's density meet the emissive half alike: %g apart at most", apart ) );
	// the test's own ground: three pixels beside the line the roughest band shows a mix, a mirror would not
	{
		const float beside = parts[static_cast<size_t>( 56 ) * SIZE + 34];
		Check( beside > 0.05f && beside < 0.45f, va( "the roughest band's lobe meets %g of the emissive half 2.5 units beside the line", beside ) );
	}
	struct profile_t {
		float mean = 0.0f;	// the worst column's mean over the band's rows, as a part of the emissive half's
		float worst = 0.0f; // the worst pixel
		int meanAt = 0;
		int worstAt = 0;
	};
	// A band's rows clear of its neighbours, per column: the red they show (alone, F0 1) against the CPU's part.
	// gap: the columns that near the line are left out.
	const auto profile = [&]( const std::vector<idVec4> & texels, const band_t & band, int gap = 0 ) {
		profile_t result;
		if ( texels.size() != numTexels ) {
			result.mean = result.worst = idMath::INFINITY;
			return result;
		}
		const float full = fadeOf( band ) * PRE_EXPOSURE;
		for ( int column = PROFILE[0]; column < PROFILE[1]; column++ ) {
			if ( idMath::Fabs( column + 0.5f - SIZE / 2 ) < gap ) {
				continue;
			}
			double got = 0.0;
			double want = 0.0;
			int count = 0;
			for ( int row = band.first + MARGIN; row < band.end - MARGIN; row++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				const float shown = texels[at].x / full;
				const float error = idMath::Fabs( shown - parts[at] );
				if ( error > result.worst ) {
					result.worst = error;
					result.worstAt = column;
				}
				got += shown;
				want += parts[at];
				count++;
			}
			const float error = idMath::Fabs( static_cast<float>( got - want ) ) / count;
			if ( error > result.mean ) {
				result.mean = error;
				result.meanAt = column;
			}
		}
		return result;
	};
	const auto checkProfiles = [&]( const char * label, const std::vector<idVec4> & texels, float mean, float worst, int gap = 0 ) {
		for ( size_t i = 0; i < ceilingBands.size(); i++ ) {
			const profile_t got = profile( texels, ceilingBands[i], gap );
			// a mirror's image is one ray's: exact
			const bool mirror = ceilingBands[i].roughness < MIRROR;
			Check( got.mean <= ( mirror ? 2e-3f : mean ) && got.worst <= ( mirror ? 2e-3f : worst ), va( "%s, %s: a column's mean %g off at column %d "
																										 "(%g allowed), a pixel %g at column %d (%g)",
																										 label, ceilingNames[i], got.mean, got.meanAt, mirror ? 2e-3f : mean, got.worst, got.worstAt, mirror ? 2e-3f : worst ) );
		}
	};
	if ( !apply( true ) ) {
		release();
		return;
	}
	rtReflectionSettings_t plain = reference;
	plain.alone = true;
	plain.distance = 1e5f;
	rtReflectionSettings_t raw = plain;
	raw.reference = false;
	raw.history = false;
	const shot_t ceilingShot = { ceilingBands, true, 0, dark };

	// measured: a column's mean 0.002, 0.011 and 0.013 off, a pixel 0.03, 0.05 and 0.07
	checkProfiles( "the ceiling, 64 frames of the reference", runFrames( plain, ceilingShot, 64 ), 0.03f, 0.15f );
	{
		const std::vector<idVec4> first = run( raw, ceilingShot );
		shot_t later = ceilingShot;
		later.sequence = 7;
		Check( sameRows( first, run( raw, later ), 0, SIZE ), "without a history every frame is the same bytes" );
	}

	// NRD (r_rtDenoiser 1) as the game runs it
	rtReflectionSettings_t nrdGame = raw;
	nrdGame.history = true;
	nrdGame.denoiser = rtDenoiser_t::NRD;
	if ( idD3D12Nrd::Available() ) {
		const std::vector<idVec4> nrdFrames = runFrames( nrdGame, ceilingShot, 32 );
		// NRD's radii are pixels made for 1080p and more: over these 64 it blurs the line about 6 pixels wide.
		// Measured beyond them: a column's mean 0.009, 0.13 and 0.16 off, a pixel 0.03, 0.14 and 0.17.
		checkProfiles( "the ceiling, 32 frames through NRD, 6 pixels and more from the line", nrdFrames, 0.2f, 0.25f, 6 );
		Check( sameRows( nrdFrames, runFrames( nrdGame, ceilingShot, 32 ), 0, SIZE ), "NRD: the same frames of another epoch give the same bytes" );
		shot_t after = ceilingShot;
		after.sequence = 32;
		after.store = false;
		const std::vector<idVec4> shot = run( nrdGame, after );
		after.store = true;
		const std::vector<idVec4> kept = run( nrdGame, after );
		runFrames( nrdGame, ceilingShot, 32 );
		Check( !shot.empty() && sameRows( kept, run( nrdGame, after ), 0, SIZE ), "NRD: the frame after a screenshot is the one without it" );
	}

	// an eye that moves 4 units a frame, 8 frames, the last one where the still eye was: the line's image moved
	// 3.2 pixels a frame and the floor 4. The pixels three and more beside the line show their own half.
	constexpr int STRAFE_FRAMES = 8;
	const auto strafe = [&]( const rtReflectionSettings_t & settings ) {
		constexpr float STEP = 4.0f;
		epoch++;
		std::vector<idVec4> last;
		shot_t moving = ceilingShot;
		for ( int i = 0; i < STRAFE_FRAMES; i++ ) {
			moving.sequence = static_cast<uint32>( i );
			moving.shift = STEP * ( i + 1 - STRAFE_FRAMES );
			moving.before = ( i == 0 ) ? moving.shift : moving.shift - STEP;
			last = run( settings, moving );
		}
		return last;
	};
	const auto checkSides = [&]( const char * label, const std::vector<idVec4> & moved, float off ) {
		if ( !Check( moved.size() == numTexels, va( "%s: the scene is read", label ) ) ) {
			return;
		}
		const band_t & band = ceilingBands[1];
		const float full = fadeOf( band ) * PRE_EXPOSURE;
		float least = 1.0f;
		float most = 0.0f;
		for ( int row = band.first + MARGIN; row < band.end - MARGIN; row++ ) {
			for ( int column = 24; column < 29; column++ ) {
				least = Min( least, moved[static_cast<size_t>( row ) * SIZE + column].x / full );
			}
			for ( int column = 35; column < 40; column++ ) {
				most = Max( most, moved[static_cast<size_t>( row ) * SIZE + column].x / full );
			}
		}
		Check( least >= 1.0f - off && most <= off, va( "%s: beside the line the emissive half shows at least %g of itself, the black one at most %g "
													   "(%g allowed off)",
													   label, least, most, off ) );
	};
	if ( idD3D12Nrd::Available() ) {
		// measured 0.78: NRD's reflection trails the moving eye
		checkSides( "a moving eye, through NRD", strafe( nrdGame ), 0.25f );
	}
	// what a surface reflects depends on where the eye is: the reference of an eye that moved is that frame alone
	{
		const std::vector<idVec4> moved = strafe( plain );
		epoch++;
		shot_t alone = ceilingShot;
		alone.sequence = STRAFE_FRAMES - 1;
		Check( sameRows( moved, run( plain, alone ), 0, SIZE ), "the reference starts again when the eye moves" );
	}

	// nothing to trace: NRD's last output stands for the glossy pixels
	shot_t next = ceilingShot;
	if ( idD3D12Nrd::Available() ) {
		runFrames( nrdGame, ceilingShot, 32 );
		next.sequence = 32;
		const std::vector<idVec4> nrdTraced = run( nrdGame, next );
		scene.rt.Invalidate();
		next.sequence = 33;
		const std::vector<idVec4> nrdHeld = run( nrdGame, next );
		Check( sameRows( nrdHeld, nrdTraced, ceilingBands[1].first, SIZE ), "NRD: a frame that cannot trace shows its last output of the glossy pixels" );
		report( "NRD, nothing to trace", { "the mirror", 0, 63, 0, ceilingBands[0].end - 1 },
			compare( nrdHeld, { "the mirror", 0, 63, 0, ceilingBands[0].end - 1 }, 1.0f, []( int, int ) { return vec3_zero; } ), 1e-5f, 1e-5f );
		if ( !apply( true ) ) {
			release();
			return;
		}
	}
	// nothing to trace: the reference's mean stands, of every pixel, and without one nothing is added
	runFrames( plain, ceilingShot, 32 );
	next.sequence = 32;
	const std::vector<idVec4> traced = run( plain, next );
	scene.rt.Invalidate();
	next.sequence = 33;
	Check( sameRows( run( plain, next ), traced, 0, SIZE ), "the reference: a frame that cannot trace shows the mean" );
	epoch++;
	shot_t empty = ceilingShot;
	empty.color = base;
	rtReflectionSettings_t added = plain;
	added.alone = false;
	report( "nothing to trace and no mean", { "the floor", 0, 63, 0, 63 },
		compare( run( added, empty ), { "the floor", 0, 63, 0, 63 }, 1.0f, [&]( int, int ) { return base.ToVec3(); } ), 1e-3f, 1e-3f );

	// ---- the lit half under a red and a blue lamp ----
	// A glossy ray that meets the lit half takes one of the two lamps for both. A pixel beside the line is as red as
	// it is blue only if the number that picks the lamp does not move with the pair that draws the facet
	// (include/rtNoise.hlsli's steps): with one step for all a pixel keeps a colour of its own at any frame count.
	if ( apply( true, true ) ) {
		constexpr int FRAMES = 128;
		const std::vector<idVec4> texels = runFrames( plain, ceilingShot, FRAMES );
		float worst = 0.0f;
		double apart = 0.0;
		double shown = 0.0;
		int count = 0;
		if ( Check( texels.size() == numTexels, "two lamps: the scene is read" ) ) {
			for ( size_t i = 1; i < ceilingBands.size(); i++ ) {
				for ( int row = ceilingBands[i].first + MARGIN; row < ceilingBands[i].end - MARGIN; row++ ) {
					for ( int column = PROFILE[0]; column < PROFILE[1]; column++ ) {
						const size_t at = static_cast<size_t>( row ) * SIZE + column;
						// a quarter and more of the pixel's rays meet the lit half
						if ( parts[at] < 0.25f ) {
							continue;
						}
						const float both = texels[at].x + texels[at].z;
						const float off = idMath::Fabs( texels[at].x - texels[at].z ) / Max( both, 1e-6f );
						worst = Max( worst, off );
						apart += off;
						shown += both;
						count++;
					}
				}
			}
			// measured 0.40 and 0.038 (a pixel has as few as 32 rays that count); with one step for all pairs 1 and 0.125
			Check( count > 0 && shown / count > 0.01 && worst <= 0.6f && apart / count <= 0.07,
				va( "two lamps, %d frames of the reference: a pixel's red and blue %g of their sum apart at most, %g on average, over %d pixels "
					"that show %g",
					FRAMES, worst, apart / Max( count, 1 ), count, shown / Max( count, 1 ) ) );
		}
	}

	release();
	CheckNoLayerErrors( gpu );
}

/*
	idD3D12RtPasses::ScreenLights (R23) over RtGlossy's floor: the eye 64 above, a pixel a unit, the G-buffer the
	normal +z, F0 0 and an albedo under the id of record 3, but id 0, ID_FORWARD and ID_NO_REFLECT in columns 0-11.
	A point light at ( -4, 2, 16 ) and a two-sided caster over x 8..16, y -4..4 at z = 4.
*/
void ScreenLights( idTestGpu & gpu ) {
	idTestRtScene scene( gpu );
	if ( !scene.Ready() ) {
		return;
	}
	idTestCopies & fixture = scene.rays.fixture;
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr float PRE_EXPOSURE = 0.5f;
	constexpr float EYE = 64.0f;
	constexpr float DEPTH_A = 257.0f / 255.0f;
	constexpr float DEPTH_B = -512.0f / 255.0f;
	constexpr float FLOOR_DEPTH = 0.5f * ( DEPTH_A + DEPTH_B / EYE ) + 0.5f;
	constexpr float RADIUS = 40.0f;
	constexpr float CASTER_Z = 4.0f;
	constexpr int FLOOR = 3;
	constexpr int CASTER_RECORD = 5;
	constexpr int BANDS = 12; // columns 0-3 id 0, 4-7 ID_FORWARD, 8-11 ID_NO_REFLECT
	constexpr uint32 CASTER = gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW;
	constexpr uint32 PLATE = CASTER | gpuSceneGeometry_t::GEO_TWO_SIDED;
	const idVec3 lightOrigin( -4.0f, 2.0f, 16.0f );
	const idVec3 lightColor( 0.5f, 0.25f, 0.75f );
	const idVec3 tint( 1.0f, R_SRGBToLinear( 188.0f / 255.0f ), R_SRGBToLinear( 137.0f / 255.0f ) );
	const idVec4 base( 0.1f, 0.2f, 0.3f, 0.5f );
	const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;

	std::array<idDrawVert, 4> verts;
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz = corners[i];
		verts[i].SetNormal( idVec3( 0.0f, 0.0f, 1.0f ) );
	}
	const bufferHandle_t vertexBuffer = gpu.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, sizeof( verts ), verts.data() );
	const bufferHandle_t indexBuffer = gpu.buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC,
		static_cast<int>( idTestRayScene::INDEXES.size() * sizeof( triIndex_t ) ), idTestRayScene::INDEXES.data() );
	const std::array<byte, 4> whiteTexel = { 255, 255, 255, 255 };
	const textureHandle_t white = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, "test screen lights white" );
	if ( white != textureHandle_t::NONE ) {
		gpu.textures.Upload( white, 0, 0, 1, 1, whiteTexel.data(), 0 );
	}
	idD3D12RtPasses rtPasses( gpu.device, scene.rays.computeRoot, fixture.passes, gpu.samplers, gpu.buffers, gpu.textures, gpu.barriers );
	idD3D12LightClusters clusters( gpu.device, scene.rays.computeRoot, fixture.passes, gpu.graveyard, gpu.srvPool );
	rtPasses.CreateDefaults();
	const auto release = [&]() {
		gpu.WaitIdle();
		rtPasses.DestroyDefaults();
		gpu.buffers.Destroy( vertexBuffer );
		gpu.buffers.Destroy( indexBuffer );
		gpu.textures.Destroy( white );
	};
	if ( !Check( vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE && white != textureHandle_t::NONE, "the geometry and the texture" ) ) {
		release();
		return;
	}

	// a point light whose projection and falloff map its bounds onto [0, 1]
	const auto lightAt = [&]( const idVec3 & o, float radius, const idVec3 & color, uint32 flags ) {
		gpuSceneLightWrite_t light;
		memset( &light, 0, sizeof( light ) );
		light.light.origin.Set( o.x, o.y, o.z, 1.0f );
		light.light.project[0].Set( 0.5f / radius, 0.0f, 0.0f, 0.5f - o.x * 0.5f / radius );
		light.light.project[1].Set( 0.0f, 0.5f / radius, 0.0f, 0.5f - o.y * 0.5f / radius );
		light.light.project[2].Set( 0.0f, 0.0f, 0.0f, 1.0f );
		light.light.project[3].Set( 0.0f, 0.0f, 0.5f / radius, 0.5f - o.z * 0.5f / radius );
		light.light.color.Set( color.x, color.y, color.z, 1.0f );
		light.light.boundsMin.Set( o.x - radius, o.y - radius, o.z - radius, 0.0f );
		light.light.boundsMax.Set( o.x + radius, o.y + radius, o.z + radius, 0.0f );
		light.light.flags = flags;
		light.textures[0] = white;
		light.textures[1] = white;
		return light;
	};
	const auto lightOf = [&]( uint32 flags ) { return lightAt( lightOrigin, RADIUS, lightColor, flags ); };
	// a second light over x 2..22, y -22..-2 of the floor, which only some clusters hold
	const idVec3 secondOrigin( 12.0f, -12.0f, 6.0f );
	const idVec3 secondColor( 0.25f, 0.5f, 0.125f );
	constexpr float SECOND_RADIUS = 10.0f;
	uint32 sceneSequence = 0;
	std::vector<gpuSceneLightWrite_t> lights;
	const auto apply = [&]( bool caster ) {
		rtTestFrame_t frame( ++sceneSequence, true );
		const auto quad = [&]( int record, uint32 flags, uint64 blasKey, const idVec3 & origin, float size ) {
			frame.Write( record, 0, 6, flags );
			frame.writes.back().record.flags = flags;
			frame.writes.back().material.colors[0] = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
			gpuSceneInstance_t & instance = frame.Instance( static_cast<uint32>( record ), GpuScene_InstanceMask( GpuScene_Group( flags ), true, true ), blasKey, origin );
			instance.transform[0][0] = instance.transform[1][1] = size * 0.25f;
		};
		quad( FLOOR, CASTER, 0x700, idVec3( -32.0f, -32.0f, 0.0f ), 64.0f );
		if ( caster ) {
			quad( CASTER_RECORD, PLATE, 0x720, idVec3( 8.0f, -4.0f, CASTER_Z ), 8.0f );
		}
		frame.frame.lights = lights.empty() ? nullptr : lights.data();
		frame.frame.numLights = static_cast<int>( lights.size() );
		gpuSceneStats_t stats;
		fixture.Bind();
		return Check( scene.gpuScene.Update( frame.Update( vertexBuffer, indexBuffer ) ) && scene.gpuScene.NumLights() == frame.frame.numLights
				&& scene.rt.Build( scene.rays.graph, scene.gpuScene, nullptr, stats ) && stats.tlasInstances == static_cast<int>( frame.instances.size() ) && stats.waiting == 0,
			va( "update %u and its build: %s", sceneSequence, RtStats( stats ).c_str() ) );
	};

	// RtGlossy's view: GL's model view and projection, the eye looking down -z
	const auto viewOf = [&]( bool nearPlane ) {
		rtView_t view;
		const idRenderMatrix worldToClip( EYE / 32.0f, 0.0f, 0.0f, 0.0f,
			0.0f, EYE / 32.0f, 0.0f, 0.0f,
			0.0f, 0.0f, -DEPTH_A, DEPTH_A * EYE + DEPTH_B,
			0.0f, 0.0f, -1.0f, EYE );
		memset( view.worldToView, 0, sizeof( view.worldToView ) );
		view.worldToView[0] = view.worldToView[5] = view.worldToView[10] = view.worldToView[15] = 1.0f;
		view.worldToView[14] = -EYE;
		memset( view.viewToClip, 0, sizeof( view.viewToClip ) );
		view.viewToClip[0] = view.viewToClip[5] = EYE / 32.0f;
		view.viewToClip[10] = -DEPTH_A;
		view.viewToClip[11] = -1.0f;
		view.viewToClip[14] = nearPlane ? DEPTH_B : 0.0f;
		idRenderMatrix inverse;
		Check( idRenderMatrix::Inverse( worldToClip, inverse ), "the view inverts" );
		for ( int row = 0; row < 4; row++ ) {
			for ( int column = 0; column < 4; column++ ) {
				view.clipToWorld[row][column] = inverse[row][column];
				view.worldToClip[row][column] = worldToClip[row][column];
			}
		}
		view.origin[2] = EYE;
		view.pixelSpread = 1.0f / EYE;
		return view;
	};

	idD3D12SceneTarget & target = fixture.scene;
	const auto prepare = [&]() {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & depth = target.Depth();
		idD3D12SceneTarget::surface_t & color = target.Color( true );
		gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
			idD3D12SceneTarget::surface_t & g = target.GBuffer( i );
			gpu.barriers.Transition( *g.resource.Get(), g.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		ID3D12GraphicsCommandList4 & list = gpu.List();
		list.ClearDepthStencilView( target.Dsv(), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, FLOOR_DEPTH, 0, 0, nullptr );
		list.ClearRenderTargetView( target.Rtv( false, true ), base.ToFloatPtr(), 0, nullptr );
		const auto rtvs = target.GBufferRtvs();
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		const float albedo[4] = { tint.x, tint.y, tint.z, 1.0f };
		list.ClearRenderTargetView( rtvs[0], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[1], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[2], zero, 0, nullptr );
		list.ClearRenderTargetView( rtvs[3], albedo, 0, nullptr );
		// a UINT target takes the float's integer: these are exact in a float
		const float ids[4] = { 0.0f, static_cast<float>( GBUFFER_ID_FORWARD | ( FLOOR + 1 ) ), static_cast<float>( GBUFFER_ID_NO_REFLECT | ( FLOOR + 1 ) ),
			static_cast<float>( FLOOR + 1 ) };
		for ( int band = 0; band < 4; band++ ) {
			const float value[4] = { ids[band], 0.0f, 0.0f, 0.0f };
			const D3D12_RECT rect = { band * 4, 0, ( band == 3 ) ? SIZE : band * 4 + 4, SIZE };
			list.ClearRenderTargetView( rtvs[idD3D12SceneTarget::GBUFFER_ID], value, 1, &rect );
		}
		target.ClearLights( gpu.barriers, list, { 0, 0, SIZE, SIZE } );
	};
	struct shot_t {
		bool drawn = false;
		std::vector<idVec4> scene, lights;
	};
	const auto run = [&]( const rtView_t & view, const renderRect_t & viewport ) {
		shot_t shot;
		prepare();
		shot.drawn = rtPasses.ScreenLights( scene.rays.graph, target, scene.rt, scene.gpuScene, clusters, screenLightSettings_t(), view, viewport, PRE_EXPOSURE, nullptr );
		shot.scene = ReadFloatSurface( gpu, target.Color( true ) );
		shot.lights = ReadFloatSurface( gpu, target.Lights() );
		fixture.constants.CloseChunk( gpu.WaitedFence() );
		fixture.constants.Retire( gpu.WaitedFence() );
		return shot;
	};
	const auto matches = []( const idVec4 & got, const idVec4 & want ) {
		for ( int c = 0; c < 4; c++ ) {
			if ( idMath::Fabs( got[c] - want[c] ) > 2e-3f * Max( 0.25f, idMath::Fabs( want[c] ) ) ) {
				return false;
			}
		}
		return true;
	};
	// the shader's sum for F0 0: albedo x StageFactor x nDotL x the white images x preExposure
	const auto litBy = [&]( const idVec3 & origin, const idVec3 & color, int column, int row ) {
		idVec3 toLight = origin - idVec3( column - 31.5f, row - 31.5f, 0.0f );
		toLight.Normalize();
		idVec3 lit;
		for ( int c = 0; c < 3; c++ ) {
			lit[c] = tint[c] * R_SRGBToLinear( color[c] ) * toLight.z * PRE_EXPOSURE;
		}
		return lit;
	};
	const auto litAt = [&]( int column, int row ) { return litBy( lightOrigin, lightColor, column, row ); };
	// How far inside the second light's bounds a floor pixel lies, in floor units; negative outside.
	const auto secondDepth = [&]( int column, int row ) {
		const float x = column - 31.5f - secondOrigin.x;
		const float y = row - 31.5f - secondOrigin.y;
		return SECOND_RADIUS - Max( idMath::Fabs( x ), idMath::Fabs( y ) );
	};
	// How deep a floor pixel lies in the caster's hard shadow, in floor units; negative outside.
	const auto shadowDepth = [&]( int column, int row ) {
		const float x = column - 31.5f;
		const float y = row - 31.5f;
		const float t = CASTER_Z / lightOrigin.z;
		const float hx = x + ( lightOrigin.x - x ) * t;
		const float hy = y + ( lightOrigin.y - y ) * t;
		return Min( Min( hx - 8.0f, 16.0f - hx ), Min( hy + 4.0f, 4.0f - hy ) ) / ( 1.0f - t );
	};
	// lit: the light adds to the scene; shadowed: the caster takes it, into the light target; second: the second light
	// adds where it reaches, without a caster.
	const auto checkShot = [&]( const char * label, const shot_t & shot, bool lit, bool shadowed, bool second = false ) {
		if ( !Check( shot.scene.size() == numTexels && shot.lights.size() == numTexels, va( "%s: read", label ) ) ) {
			return;
		}
		int wrongScene = 0, wrongLights = 0, inShadow = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				const bool shaded = lit && column >= BANDS;
				const float reach = secondDepth( column, row );
				if ( shaded && second && idMath::Fabs( reach ) < 1.0f ) {
					continue;
				}
				const idVec3 added = shaded ? litAt( column, row ) + ( ( second && reach > 0.0f ) ? litBy( secondOrigin, secondColor, column, row ) : vec3_zero ) : vec3_zero;
				// alpha as an interaction leaves a float scene: the larger of it and 1
				const idVec4 want( base.x + added.x, base.y + added.y, base.z + added.z, shaded ? Max( base.w, 1.0f ) : base.w );
				if ( !matches( shot.scene[at], want ) && wrongScene++ == 0 ) {
					first = va( "scene ( %d, %d ) holds %s, not %s", column, row, shot.scene[at].ToString( 4 ), want.ToString( 4 ) );
				}
				const float depth = shadowDepth( column, row );
				if ( shaded && shadowed && idMath::Fabs( depth ) < 0.75f ) {
					continue;
				}
				const bool taken = shaded && shadowed && depth > 0.0f;
				inShadow += taken ? 1 : 0;
				const idVec4 blocked = taken ? idVec4( added.x, added.y, added.z, 0.0f ) : vec4_zero;
				if ( !matches( shot.lights[at], blocked ) && wrongLights++ == 0 && first.IsEmpty() ) {
					first = va( "light target ( %d, %d ) holds %s, not %s", column, row, shot.lights[at].ToString( 4 ), blocked.ToString( 4 ) );
				}
			}
		}
		Check( wrongScene == 0 && wrongLights == 0, va( "%s: %d pixels of the scene and %d of the light target are wrong; %s", label, wrongScene, wrongLights, first.c_str() ) );
		Check( shadowed == ( inShadow > 50 ), va( "%s: %d pixels in the caster's shadow", label, inShadow ) );
	};

	const rtView_t view = viewOf( true );
	const renderRect_t viewport = { 0, 0, SIZE, SIZE };
	const auto refused = [&]( const rtView_t & v, const renderRect_t & r ) {
		return !rtPasses.ScreenLights( scene.rays.graph, target, scene.rt, scene.gpuScene, clusters, screenLightSettings_t(), v, r, PRE_EXPOSURE, nullptr );
	};
	lights = { lightOf( gpuSceneLight_t::LIGHT_SHADOWS ) };
	target.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( target.Color( true ).resource != nullptr, "the HDR scene" ) || !apply( false ) ) {
		release();
		return;
	}
	Check( refused( view, viewport ), "nothing is drawn without the G-buffer" );
	if ( !Check( target.EnsureGBuffer(), "the G-buffer" ) ) {
		release();
		return;
	}
	Check( refused( view, viewport ), "nor without the light target" );
	if ( !Check( target.EnsureLights(), "the light target" ) ) {
		release();
		return;
	}
	const shot_t empty = run( view, { 0, 0, 0, SIZE } );
	Check( !empty.drawn, "nor for an empty viewport" );
	checkShot( "an empty viewport", empty, false, false );
	const shot_t flat = run( viewOf( false ), viewport );
	Check( !flat.drawn, "nor without clusters, of a projection without a near plane" );
	checkShot( "no clusters", flat, false, false );
	scene.rt.Invalidate();
	Check( refused( view, viewport ), "nor when the last build cannot be traced" );

	const auto drawn = [&]( const char * label, bool caster, bool lit, bool shadowed, bool second = false ) {
		if ( apply( caster ) ) {
			const shot_t shot = run( view, viewport );
			Check( shot.drawn, va( "%s: drawn", label ) );
			checkShot( label, shot, lit, shadowed, second );
		}
	};
	drawn( "a light that casts shadows", false, true, false );
	drawn( "a caster under it", true, true, true );
	// the sum of both where both reach, the scene's alpha still 1
	lights = { lightOf( gpuSceneLight_t::LIGHT_SHADOWS ), lightAt( secondOrigin, SECOND_RADIUS, secondColor, gpuSceneLight_t::LIGHT_SHADOWS ) };
	drawn( "a second light over part of the floor", false, true, false, true );
	lights = { lightOf( 0 ) };
	drawn( "a light without shadows", true, false, false );
	lights = { lightOf( gpuSceneLight_t::LIGHT_SHADOWS | gpuSceneLight_t::LIGHT_AMBIENT ) };
	drawn( "an ambient light", true, false, false );
	lights.clear();
	if ( apply( true ) ) {
		const shot_t none = run( view, viewport );
		Check( !none.drawn, "nor without a light in the table" );
		checkShot( "no lights", none, false, false );
	}

	release();
	CheckNoLayerErrors( gpu );
}

/*
	idD3D12ScreenFog (R24) over RtGlossy's floor without ray tracing: the eye 64 above, a pixel a unit (x = column
	- 31.5, y = row - 31.5), the G-buffer's id record 7's but id 0, ID_NO_REFLECT alone and ID_NO_FOG in columns
	0-11, rows 56-63 at depth 1. The CPU gives the shader's fog of a point; a pixel within 2 units of a change is not checked.
*/
void ScreenFog( idTestGpu & gpu ) {
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr float EYE = 64.0f;
	constexpr float DEPTH_A = 257.0f / 255.0f;
	constexpr float DEPTH_B = -512.0f / 255.0f;
	constexpr float FLOOR_DEPTH = 0.5f * ( DEPTH_A + DEPTH_B / EYE ) + 0.5f;
	constexpr uint32 RECORD_ID = 8; // record 7 + 1: under bit 26 still exact in a float
	constexpr int BANDS = 12;		// columns 0-3 id 0, 4-7 ID_NO_REFLECT alone, 8-11 ID_NO_FOG; 12-15 the other two flags
	constexpr int SKY = 56;			// rows 56-63 at depth 1
	constexpr float AROUND = 2.0f;	// world units
	const idVec4 base( 0.1f, 0.2f, 0.3f, 0.5f );
	const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;

	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12ScreenFog fog( gpu.device, fixture.passes, gpu.textures );

	// RGBA8 under POINT_CLAMP, its sRGB bytes read as they are; the CPU keeps the texels, rows in v's order
	struct map_t {
		int width = 0;
		int height = 0;
		std::vector<byte> texels;
		textureHandle_t handle = textureHandle_t::NONE;
	};
	const auto makeMap = [&]( int width, int height, std::vector<byte> texels, const char * name ) {
		map_t map;
		map.width = width;
		map.height = height;
		map.texels = std::move( texels );
		map.handle = gpu.textures.Create( Opts( FMT_RGBA8, width, height, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		if ( map.handle != textureHandle_t::NONE ) {
			gpu.textures.Upload( map.handle, 0, 0, width, height, map.texels.data(), 0 );
		}
		return map;
	};
	const map_t fogMap = makeMap( 1, 1, { 230, 153, 77, 204 }, "test screen fog" );
	const map_t enterMap = makeMap( 1, 1, { 255, 204, 128, 191 }, "test screen fog enter" );
	// a texel a quadrant of ( u, v )
	const map_t fogQuads = makeMap( 2, 2, { 255, 64, 32, 255, 32, 255, 64, 191, 64, 32, 255, 128, 200, 200, 200, 64 }, "test screen fog quads" );
	const map_t enterQuads = makeMap( 2, 2, { 255, 255, 255, 255, 128, 255, 64, 255, 255, 128, 255, 200, 64, 64, 255, 160 }, "test screen fog enter quads" );
	// a texel a half of u
	const map_t projection = makeMap( 2, 1, { 255, 128, 32, 255, 32, 192, 255, 128 }, "test screen fog projection" );
	const map_t falloff = makeMap( 2, 1, { 255, 255, 255, 255, 128, 64, 255, 192 }, "test screen fog falloff" );
	const textureHandle_t cube = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1, TT_CUBIC ), textureRole_t::SAMPLED, POINT_CLAMP, "test screen fog cube" );
	const std::array<textureHandle_t, 7> handles = { fogMap.handle, enterMap.handle, fogQuads.handle, enterQuads.handle, projection.handle, falloff.handle, cube };
	const auto release = [&]() {
		gpu.WaitIdle();
		for ( const textureHandle_t handle : handles ) {
			gpu.textures.Destroy( handle );
		}
	};
	if ( !Check( std::ranges::none_of( handles, []( textureHandle_t handle ) { return handle == textureHandle_t::NONE; } ), "the maps" ) ) {
		release();
		return;
	}

	// RtGlossy's view: GL's projection, the eye looking down -z
	rtView_t view;
	const idRenderMatrix worldToClip( EYE / 32.0f, 0.0f, 0.0f, 0.0f,
		0.0f, EYE / 32.0f, 0.0f, 0.0f,
		0.0f, 0.0f, -DEPTH_A, DEPTH_A * EYE + DEPTH_B,
		0.0f, 0.0f, -1.0f, EYE );
	idRenderMatrix clipToWorld;
	if ( !Check( idRenderMatrix::Inverse( worldToClip, clipToWorld ), "the view inverts" ) ) {
		release();
		return;
	}
	for ( int row = 0; row < 4; row++ ) {
		for ( int column = 0; column < 4; column++ ) {
			view.clipToWorld[row][column] = clipToWorld[row][column];
			view.worldToClip[row][column] = worldToClip[row][column];
		}
	}
	view.origin[2] = EYE;
	const renderRect_t viewport = { 0, 0, SIZE, SIZE };

	idD3D12SceneTarget & target = fixture.scene;
	// the floor's depth with the sky's rows, the base, and the id's bands once the G-buffer is there
	const auto prepare = [&]() {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & depth = target.Depth();
		idD3D12SceneTarget::surface_t & color = target.Color( true );
		idD3D12SceneTarget::surface_t & ids = target.GBuffer( idD3D12SceneTarget::GBUFFER_ID );
		gpu.barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		if ( ids.resource ) {
			gpu.barriers.Transition( *ids.resource.Get(), ids.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		ID3D12GraphicsCommandList4 & list = gpu.List();
		list.ClearDepthStencilView( target.Dsv(), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, FLOOR_DEPTH, 0, 0, nullptr );
		const D3D12_RECT sky = { 0, SKY, SIZE, SIZE };
		list.ClearDepthStencilView( target.Dsv(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &sky );
		list.ClearRenderTargetView( target.Rtv( false, true ), base.ToFloatPtr(), 0, nullptr );
		if ( !ids.resource ) {
			return;
		}
		// a UINT target takes the float's integer
		const uint32 bands[5] = { 0, GBUFFER_ID_NO_REFLECT, gpuSceneDraw_t::ID_NO_FOG | RECORD_ID, GBUFFER_ID_FORWARD | GBUFFER_ID_NO_REFLECT | RECORD_ID, RECORD_ID };
		for ( int band = 0; band < 5; band++ ) {
			const float value[4] = { static_cast<float>( bands[band] ), 0.0f, 0.0f, 0.0f };
			const D3D12_RECT rect = { band * 4, 0, ( band == 4 ) ? SIZE : band * 4 + 4, SIZE };
			list.ClearRenderTargetView( target.GBufferRtvs()[idD3D12SceneTarget::GBUFFER_ID], value, 1, &rect );
		}
	};
	struct shot_t {
		bool drawn = false;
		std::vector<idVec4> scene;
	};
	const auto run = [&]( const screenFog_t & parms, float preExposure ) {
		shot_t shot;
		prepare();
		shot.drawn = fog.Draw( graph, target, parms, view, viewport, preExposure, nullptr );
		shot.scene = ReadFloatSurface( gpu, target.Color( true ) );
		fixture.constants.CloseChunk( gpu.WaitedFence() );
		fixture.constants.Retire( gpu.WaitedFence() );
		return shot;
	};
	const auto matches = []( const idVec4 & got, const idVec4 & want ) {
		for ( int c = 0; c < 4; c++ ) {
			if ( idMath::Fabs( got[c] - want[c] ) > 2e-3f * Max( 0.25f, idMath::Fabs( want[c] ) ) ) {
				return false;
			}
		}
		return true;
	};
	const auto times = []( const idVec4 & a, const idVec4 & b ) { return idVec4( a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w ); };
	const auto texel = []( const map_t & map, float u, float v ) {
		const int i = std::clamp( static_cast<int>( std::floor( u * map.width ) ), 0, map.width - 1 );
		const int j = std::clamp( static_cast<int>( std::floor( v * map.height ) ), 0, map.height - 1 );
		const byte * t = &map.texels[( static_cast<size_t>( j ) * map.width + i ) * 4];
		return idVec4( t[0] / 255.0f, t[1] / 255.0f, t[2] / 255.0f, t[3] / 255.0f );
	};
	// the shader's colour of the floor's point ( x, y ) before the blend; nullopt: discarded
	const auto shaded = [&]( const screenFog_t & parms, const map_t & map0, const map_t & map1, float preExposure, float x, float y ) -> std::optional<idVec4> {
		const auto at = [&]( const float ( &plane )[4] ) { return plane[0] * x + plane[1] * y + plane[3]; };
		const auto normal = []( const float ( &plane )[4] ) { return idVec3( plane[0], plane[1], plane[2] ); };
		const float q = at( parms.volume[2] );
		if ( q <= 0.0f ) {
			return std::nullopt;
		}
		const float s = at( parms.volume[0] ) / q;
		const float t = at( parms.volume[1] ) / q;
		const float f = at( parms.volume[3] );
		const float marginS = ( normal( parms.volume[0] ) - s * normal( parms.volume[2] ) ).Length() / q;
		const float marginT = ( normal( parms.volume[1] ) - t * normal( parms.volume[2] ) ).Length() / q;
		const float marginF = normal( parms.volume[3] ).Length();
		if ( f < -marginF || f > 1.0f + marginF || s < -marginS || s > 1.0f + marginS || t < -marginT || t > 1.0f + marginT ) {
			return std::nullopt;
		}
		idVec4 c;
		if ( parms.blendLight ) {
			const float w = at( parms.texGen[2] );
			c = times( texel( map0, at( parms.texGen[0] ) / w, at( parms.texGen[1] ) / w ), texel( map1, at( parms.texGen[3] ), 0.5f ) );
		} else {
			c = times( texel( map0, at( parms.texGen[0] ), at( parms.texGen[1] ) ), texel( map1, at( parms.texGen[3] ), at( parms.texGen[2] ) ) );
		}
		c = times( c, idVec4( parms.color[0], parms.color[1], parms.color[2], parms.color[3] ) );
		for ( int i = 0; i < 3; i++ ) {
			c[i] = Max( c[i], 0.0f );
			if ( preExposure != 1.0f ) {
				c[i] = R_LinearToSRGB( R_SRGBToLinear( c[i] ) * preExposure );
			}
			c[i] = Min( c[i], 65504.0f );
		}
		c.w = idMath::ClampFloat( 0.0f, 1.0f, c.w );
		return c;
	};
	// ALPHA is GL's SRC_ALPHA, ONE_MINUS_SRC_ALPHA on all four channels
	const auto blended = []( screenFog_t::blend_t blend, const idVec4 & dst, const idVec4 & src ) {
		switch ( blend ) {
			case screenFog_t::blend_t::ADD:
				return dst + src;
			case screenFog_t::blend_t::MULTIPLY:
				return idVec4( dst.x * src.x, dst.y * src.y, dst.z * src.z, dst.w * src.w );
			case screenFog_t::blend_t::ALPHA:
				break;
		}
		return src * src.w + dst * ( 1.0f - src.w );
	};
	struct verdict_t {
		int taken = 0; // checked pixels the fog changes
		int kept = 0;  // checked pixels of the record in the rect above the sky that it leaves
		int apart = 0; // taken pixels where the other parms' fog is not this one's
	};
	// every pixel against the CPU's: the bands, the sky and what lies outside the rect keep the base
	const auto checkShot = [&]( const char * label, const shot_t & shot, const screenFog_t & parms, const map_t & map0, const map_t & map1,
							   float preExposure, const screenFog_t * other ) {
		verdict_t verdict;
		Check( shot.drawn, va( "%s: drawn", label ) );
		if ( !Check( shot.scene.size() == numTexels, va( "%s: read", label ) ) ) {
			return verdict;
		}
		const int x0 = Max( parms.rect.x, 0 );
		const int y0 = Max( parms.rect.y, 0 );
		const int x1 = Min( parms.rect.x + parms.rect.width, SIZE );
		const int y1 = Min( parms.rect.y + parms.rect.height, SIZE );
		constexpr float SLANT = AROUND * 0.7071f;
		const idVec2 around[8] = { idVec2( AROUND, 0.0f ), idVec2( -AROUND, 0.0f ), idVec2( 0.0f, AROUND ), idVec2( 0.0f, -AROUND ), idVec2( SLANT, SLANT ),
			idVec2( SLANT, -SLANT ), idVec2( -SLANT, SLANT ), idVec2( -SLANT, -SLANT ) };
		int wrong = 0;
		int skipped = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				std::optional<idVec4> fogged;
				if ( column >= BANDS && row < SKY && column >= x0 && column < x1 && row >= y0 && row < y1 ) {
					const float x = column - 31.5f;
					const float y = row - 31.5f;
					fogged = shaded( parms, map0, map1, preExposure, x, y );
					const bool changes = std::ranges::any_of( around, [&]( const idVec2 & step ) {
						const std::optional<idVec4> beside = shaded( parms, map0, map1, preExposure, x + step.x, y + step.y );
						return beside.has_value() != fogged.has_value() || ( beside && !matches( *beside, *fogged ) );
					} );
					if ( changes ) {
						skipped++;
						continue;
					}
					verdict.taken += fogged ? 1 : 0;
					verdict.kept += fogged ? 0 : 1;
					if ( fogged && other != nullptr ) {
						const std::optional<idVec4> theirs = shaded( *other, map0, map1, preExposure, x, y );
						verdict.apart += ( !theirs || !matches( *theirs, *fogged ) ) ? 1 : 0;
					}
				}
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				const idVec4 want = fogged ? blended( parms.blend, base, *fogged ) : base;
				if ( !matches( shot.scene[at], want ) && wrong++ == 0 ) {
					first = va( "( %d, %d ) holds %s, not %s", column, row, shot.scene[at].ToString( 4 ), want.ToString( 4 ) );
				}
			}
		}
		Check( wrong == 0, va( "%s: %d of %d pixels wrong (%d took it, %d within %g units of a change unchecked); %s", label, wrong, static_cast<int>( numTexels ) - skipped, verdict.taken, skipped, AROUND, first.c_str() ) );
		return verdict;
	};
	const auto refused = [&]( const char * label, const screenFog_t & parms ) {
		const shot_t shot = run( parms, 1.0f );
		const auto changed = std::ranges::count_if( shot.scene, [&]( const idVec4 & pixel ) { return !matches( pixel, base ); } );
		Check( !shot.drawn && shot.scene.size() == numTexels && changed == 0, va( "%s: refused, %d pixels changed", label, static_cast<int>( changed ) ) );
	};
	const auto plane = []( float ( &row )[4], float a, float b, float c, float d ) {
		row[0] = a;
		row[1] = b;
		row[2] = c;
		row[3] = d;
	};

	// the fog: image 0's u crosses 0.5 at x = 0, its v at y = 0; image 1's u (S1) at x = 8, its v (T1) at y = -8.
	// The volume holds the floor: S and T over -64..64, the falloff over z -32..32.
	screenFog_t fogLight;
	fogLight.blend = screenFog_t::blend_t::ALPHA;
	plane( fogLight.texGen[0], -1.0f / 32.0f, 0.0f, 0.0f, 0.5f );
	plane( fogLight.texGen[1], 0.0f, 1.0f / 32.0f, 0.0f, 0.5f );
	plane( fogLight.texGen[2], 0.0f, -1.0f / 32.0f, 0.0f, 0.25f );
	plane( fogLight.texGen[3], 1.0f / 32.0f, 0.0f, 0.0f, 0.25f );
	plane( fogLight.volume[0], 1.0f / 128.0f, 0.0f, 0.0f, 0.5f );
	plane( fogLight.volume[1], 0.0f, 1.0f / 128.0f, 0.0f, 0.5f );
	plane( fogLight.volume[2], 0.0f, 0.0f, 0.0f, 1.0f );
	plane( fogLight.volume[3], 0.0f, 0.0f, 1.0f / 64.0f, 0.5f );
	const float fogColor[4] = { 0.5f, 0.75f, 1.0f, 1.0f };
	memcpy( fogLight.color, fogColor, sizeof( fogColor ) );
	fogLight.images[0] = fogMap.handle;
	fogLight.images[1] = enterMap.handle;
	fogLight.rect = viewport;

	target.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( target.Color( true ).resource != nullptr, "the HDR scene" ) ) {
		release();
		return;
	}
	refused( "no G-buffer", fogLight );
	if ( !Check( target.EnsureGBuffer(), "the G-buffer" ) ) {
		release();
		return;
	}

	const verdict_t whole = checkShot( "the fog", run( fogLight, 1.0f ), fogLight, fogMap, enterMap, 1.0f, nullptr );
	Check( whole.taken == ( SIZE - BANDS ) * SKY, va( "the fog: all %d pixels of the record above the sky take it (%d)", ( SIZE - BANDS ) * SKY, whole.taken ) );

	screenFog_t quads = fogLight;
	quads.images[0] = fogQuads.handle;
	quads.images[1] = enterQuads.handle;
	screenFog_t swapped = quads;
	memcpy( swapped.texGen[2], quads.texGen[3], sizeof( swapped.texGen[2] ) );
	memcpy( swapped.texGen[3], quads.texGen[2], sizeof( swapped.texGen[3] ) );
	const verdict_t planes = checkShot( "the fog's maps by its planes", run( quads, 1.0f ), quads, fogQuads, enterQuads, 1.0f, &swapped );
	Check( planes.taken > 1000 && planes.apart > 300, va( "the fog's maps: %d pixels checked, %d of them other with image 1's planes swapped", planes.taken, planes.apart ) );

	// a point a unit out of the volume still takes it: the CPU's margin is the shader's
	screenFog_t part = fogLight;
	plane( part.volume[0], 1.0f / 32.0f, 0.0f, 0.0f, 0.5f );
	const verdict_t sideS = checkShot( "S over x -16..16", run( part, 1.0f ), part, fogMap, enterMap, 1.0f, nullptr );
	Check( sideS.taken > 1000 && sideS.kept > 500, va( "S over x -16..16: %d pixels in, %d out", sideS.taken, sideS.kept ) );
	part = fogLight;
	plane( part.volume[3], 0.0f, 1.0f / 32.0f, 0.0f, 0.5f );
	const verdict_t sideF = checkShot( "the falloff over y -16..16", run( part, 1.0f ), part, fogMap, enterMap, 1.0f, nullptr );
	Check( sideF.taken > 1000 && sideF.kept > 500, va( "the falloff over y -16..16: %d pixels in, %d out", sideF.taken, sideF.kept ) );
	// S / Q and T / Q 0.5 wherever Q > 0, which is x > 0
	part = fogLight;
	plane( part.volume[0], 1.0f / 32.0f, 0.0f, 0.0f, 0.0f );
	plane( part.volume[1], 1.0f / 32.0f, 0.0f, 0.0f, 0.0f );
	plane( part.volume[2], 1.0f / 16.0f, 0.0f, 0.0f, 0.0f );
	const verdict_t sideQ = checkShot( "Q over x > 0", run( part, 1.0f ), part, fogMap, enterMap, 1.0f, nullptr );
	Check( sideQ.taken > 1000 && sideQ.kept > 500, va( "Q over x > 0: %d pixels in, %d out", sideQ.taken, sideQ.kept ) );

	part = fogLight;
	part.rect = { 16, 8, 32, 40 };
	const verdict_t inner = checkShot( "a rect", run( part, 1.0f ), part, fogMap, enterMap, 1.0f, nullptr );
	Check( inner.taken == 32 * 40, va( "a rect: its %d pixels take it (%d)", 32 * 40, inner.taken ) );
	part.rect = { 50, -10, 40, 30 };
	const verdict_t clipped = checkShot( "a rect past the scene", run( part, 1.0f ), part, fogMap, enterMap, 1.0f, nullptr );
	Check( clipped.taken == 14 * 20, va( "a rect past the scene: the %d pixels of it in the scene take it (%d)", 14 * 20, clipped.taken ) );

	// a blend light's stage: S / Q crosses 0.5 on x = 8 + y / 3, S alone would on x = 8; the falloff's u at y = 8.
	// Red over 1, blue below 0 and the alpha over 1 meet the shader's clamps.
	screenFog_t stage = fogLight;
	stage.blendLight = true;
	stage.blend = screenFog_t::blend_t::ADD;
	plane( stage.texGen[0], 1.0f / 32.0f, 0.0f, 0.0f, 0.25f );
	plane( stage.texGen[1], 0.0f, 0.0f, 0.0f, 0.5f );
	plane( stage.texGen[2], 0.0f, 1.0f / 48.0f, 0.0f, 1.0f );
	plane( stage.texGen[3], 0.0f, 1.0f / 32.0f, 0.0f, 0.25f );
	const float addColor[4] = { 1.5f, 0.75f, -0.25f, 2.0f };
	memcpy( stage.color, addColor, sizeof( addColor ) );
	stage.images[0] = projection.handle;
	stage.images[1] = falloff.handle;
	screenFog_t affine = stage;
	plane( affine.texGen[2], 0.0f, 0.0f, 0.0f, 1.0f );
	const verdict_t added = checkShot( "a blend light added at preExposure 0.5", run( stage, 0.5f ), stage, projection, falloff, 0.5f, &affine );
	Check( added.taken > 1000 && added.apart > 100, va( "a blend light: %d pixels checked, %d of them other without the divide by Q", added.taken, added.apart ) );
	stage.blend = screenFog_t::blend_t::MULTIPLY;
	const float filterColor[4] = { 0.75f, 1.0f, 0.5f, 0.5f };
	memcpy( stage.color, filterColor, sizeof( filterColor ) );
	const verdict_t multiplied = checkShot( "a blend light multiplied", run( stage, 1.0f ), stage, projection, falloff, 1.0f, nullptr );
	Check( multiplied.taken > 1000, va( "a blend light multiplied: %d pixels checked", multiplied.taken ) );

	screenFog_t refusal = fogLight;
	refusal.rect = { 10, 10, 0, 20 };
	refused( "an empty rect", refusal );
	refusal.rect = { SIZE, 0, 8, 8 };
	refused( "a rect off the scene", refusal );
	refusal = fogLight;
	refusal.images[0] = textureHandle_t::NONE;
	refused( "no image 0", refusal );
	refusal = fogLight;
	refusal.images[1] = cube;
	refused( "a cube for image 1", refusal );

	release();
	CheckNoLayerErrors( gpu );
}

/*
	interaction_rt through the draw recorder, in the bracket of the light target, over a GPU scene whose static
	buffers are the ones drawn. Quads seen from below without perspective, a pixel a unit: x = column - 31.5,
	y = row - 31.5. A light is below them, at z = -16. The floor's drawn side faces down, toward it; A, G and N's
	faces up, away from it (their instances mirror z): the side a stencil volume comes from, where a ray stops.

	  floor   z = 0, x and y -32..32: drawn, and in the scene
	  A       z = -4, x -22..-10, y -6..6, local (MF_NOSELFSHADOW)
	  G       z = -4, x 8..20, y 4..14
	  N       z = -4, x -4..6, y -24..-14, noshadows: no shadow ray stops at it
	  F       z = -4, x -4..6, y 16..26, its drawn side toward the light: the shadow rays pass it

	A shadow ray starts 0.12 under the floor (0.02 and a tenth of the pixel), so a caster's hard shadow is its
	rectangle seen from the light on the plane z = -0.12.
*/
class idTestTracedFloor {
public:
	static constexpr int SIZE = idTestRecorder::SIZE;
	static constexpr float PRE_EXPOSURE = 0.5f;
	static constexpr float CASTER_Z = -4.0f;
	static constexpr float START = 0.02f + 0.1f;
	struct rect_t {
		float x0, x1, y0, y1;
	};
	static constexpr rect_t FLOOR = { -32.0f, 32.0f, -32.0f, 32.0f };
	static constexpr rect_t LOCAL_CASTER = { -22.0f, -10.0f, -6.0f, 6.0f };
	static constexpr rect_t GLOBAL_CASTER = { 8.0f, 20.0f, 4.0f, 14.0f };
	static constexpr rect_t NO_SHADOWS = { -4.0f, 6.0f, -24.0f, -14.0f };
	static constexpr rect_t FACES_LIGHT = { -4.0f, 6.0f, 16.0f, 26.0f };
	struct pair_t {
		std::vector<idVec4> scene, lights;
	};
	struct light_t {
		idVec3 origin;
		idVec3 color; // the diffuse modifier; the light's images are white all over
		float radius;
	};

	explicit idTestTracedFloor( idTestGpu & gpu );
	~idTestTracedFloor();
	idTestTracedFloor( const idTestTracedFloor & ) = delete;
	idTestTracedFloor & operator=( const idTestTracedFloor & ) = delete;
	[[nodiscard]] bool Ready() const { return ready; }
	// A and G shift units along x from where they are named: the scene's next update, built. Between two frames.
	[[nodiscard]] bool MoveCasters( float shift );
	// The scene at zero; bracket: the light target at zero too, and open.
	[[nodiscard]] bool Begin( bool bracket );
	// The floor under one light, added to what the targets hold.
	void Draw( programHandle_t program, const light_t & light, uint32 mask, uint32 noiseIndex,
		uint64 depthFunc = GLS_DEPTHFUNC_ALWAYS );
	// The quad with the parms and textures as they are.
	void DrawQuad( programHandle_t program, uint64 stateBits );
	// R26: from here on the floor draws from its vertices skinned under one joint at rest, which the rays read too.
	[[nodiscard]] bool Skin();
	[[nodiscard]] pair_t Read( bool lights );
	// How deep ( x, y ) of the floor lies in the hard shadows casters throw from origin, in units of the floor;
	// negative outside.
	[[nodiscard]] static float DepthIn( float x, float y, const idVec3 & origin, std::span<const rect_t> casters );
	// The part of the light's disk, which faces ( x, y ) of the floor, that casters hide from it.
	[[nodiscard]] static float Hidden( float x, float y, const light_t & light, std::span<const rect_t> casters );
	[[nodiscard]] static bool Same( const idVec4 & a, const idVec3 & b, float tolerance );

	idTestGpu & gpu;
	idTestRecorder fixture;
	idD3D12ComputeRootSignature computeRoot;
	idD3D12ResourcePool pool;
	idD3D12RenderGraph graph;
	idD3D12GpuScene gpuScene;
	idD3D12RayTracing rt;
	idD3D12RtPasses rtPasses;
	idD3D12RtHistory history;
	idD3D12Skinning skinning;
	programHandle_t traced = programHandle_t::NONE; // interaction_rt
	programHandle_t plain = programHandle_t::NONE;	// interaction
	bool traceable = true;							// false: the recorder is told that nothing may be traced
	float least = 0.0f;								// rpRtShadow.w: no ray where the light adds less to every channel
	int asked = 0;									// how often it asked
	bool leans = false;								// the bump leans toward +x: a light above the floor lights it
	float penumbraScale = 0.0f;						// rpRtShadow.z: NRD's penumbrae into the light target's alpha
	std::array<idVec4, MAX_RENDER_PARMS> parms;
	renderLatch_t latch;

private:
	bufferHandle_t vertexBuffer = bufferHandle_t::NONE;
	bufferHandle_t indexBuffer = bufferHandle_t::NONE;
	bufferHandle_t joints = bufferHandle_t::NONE;
	textureHandle_t diffuse = textureHandle_t::NONE;
	textureHandle_t bump = textureHandle_t::NONE;
	textureHandle_t leaning = textureHandle_t::NONE;
	textureHandle_t white = textureHandle_t::NONE;
	drawCall_t dc = {};
	uint32 sceneSequence = 0; // of the GPU scene's last update
	bool defaults = false;	  // rtPasses holds its noise texture
	bool ready = false;
};

idTestTracedFloor::idTestTracedFloor( idTestGpu & owner ) : gpu( owner ),
															fixture( owner, d3d12BufferPlacement_t::UPLOAD ),
															computeRoot( owner.device, owner.library ),
															pool( owner.device, owner.graveyard, owner.srvPool, owner.rtvPool ),
															graph( owner.device, owner, owner.barriers, pool, owner.srvPool, owner.rtvPool, fixture.constants, computeRoot ),
															gpuScene( owner.device, owner, owner.graveyard, owner.srvPool, owner.barriers, owner.uploader, owner.textures, owner.samplers ),
															rt( owner.device, owner, owner.graveyard, owner.srvPool, owner.barriers, owner.uploader, fixture.buffers ),
															rtPasses( owner.device, computeRoot, fixture.passes, owner.samplers, fixture.buffers, owner.textures, owner.barriers ),
															history( owner.device, owner.graveyard, owner.srvPool ),
															skinning( owner.device, computeRoot, fixture.passes, owner.graveyard, owner.barriers, owner.srvPool, fixture.buffers ) {
	if ( !fixture.Ready() ) {
		return;
	}
	traced = fixture.Program( "interaction_rt" );
	plain = fixture.Program( "interaction" );
	if ( traced == programHandle_t::NONE || plain == programHandle_t::NONE ) {
		return;
	}

	// the quad of corners 0..4, its drawn side -z; STATIC, so the recorder's store stages it as the vertex cache's
	std::array<idDrawVert, 4> verts;
	const idVec3 corners[4] = { idVec3( 0.0f, 0.0f, 0.0f ), idVec3( 4.0f, 0.0f, 0.0f ), idVec3( 4.0f, 4.0f, 0.0f ), idVec3( 0.0f, 4.0f, 0.0f ) };
	for ( size_t i = 0; i < verts.size(); i++ ) {
		verts[i].Clear();
		verts[i].xyz = corners[i];
		verts[i].SetTexCoord( corners[i].x * 0.25f, corners[i].y * 0.25f );
		verts[i].SetNormal( idVec3( 0.0f, 0.0f, -1.0f ) );
		verts[i].SetTangent( idVec3( 1.0f, 0.0f, 0.0f ) );
		verts[i].SetBiTangentSign( 1.0f );
		verts[i].color2[0] = 255; // all on joint 0 when skinned; interaction reads only the first colour
	}
	fixture.NewList();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	vertexBuffer = fixture.buffers.Create( bufferType_t::VERTEX, bufferUsage_t::STATIC, sizeof( verts ), verts.data() );
	indexBuffer = fixture.buffers.Create( bufferType_t::INDEX, bufferUsage_t::STATIC,
		static_cast<int>( idTestRayScene::INDEXES.size() * sizeof( triIndex_t ) ), idTestRayScene::INDEXES.data() );
	const auto texture = [&]( std::array<byte, 4> texel, const char * name ) {
		const textureHandle_t handle = gpu.textures.Create( Opts( FMT_RGBA8, 1, 1, 1 ), textureRole_t::SAMPLED, POINT_CLAMP, name );
		if ( handle != textureHandle_t::NONE ) {
			gpu.textures.Upload( handle, 0, 0, 1, 1, texel.data(), 0 );
		}
		return handle;
	};
	diffuse = texture( { 128, 128, 0, 255 }, "test rt draw diffuse" );
	bump = texture( { 128, 128, 128, 128 }, "test rt draw bump" );
	leaning = texture( { 128, 128, 128, 230 }, "test rt draw leaning bump" );
	white = texture( { 255, 255, 255, 255 }, "test rt draw white" );
	rt.CreateDefaults();
	rtPasses.CreateDefaults();
	defaults = true;
	if ( !Check( fixture.scene.Color( true ).resource != nullptr && vertexBuffer != bufferHandle_t::NONE && indexBuffer != bufferHandle_t::NONE
				 && diffuse != textureHandle_t::NONE && bump != textureHandle_t::NONE && leaning != textureHandle_t::NONE
				 && white != textureHandle_t::NONE,
			 va( "the HDR scene, the quad and the textures" ) ) ) {
		return;
	}

	if ( !MoveCasters( 0.0f ) ) {
		return;
	}
	fixture.recorder.SetTraceSource( [this]( std::vector<d3d12GraphRead_t> & reads ) {
		asked++;
		return traceable ? rtPasses.DrawResources( graph, rt, gpuScene, reads ) : d3d12TraceResources_t();
	} );

	parms.fill( vec4_zero );
	parms[RENDERPARM_LOCALVIEWORIGIN].Set( 2.0f, 2.0f, -1000.0f, 1.0f );
	parms[RENDERPARM_LIGHTPROJECTION_Q].Set( 0.0f, 0.0f, 0.0f, 1.0f );
	for ( const int s : { RENDERPARM_BUMPMATRIX_S, RENDERPARM_DIFFUSEMATRIX_S, RENDERPARM_SPECULARMATRIX_S } ) {
		parms[s].Set( 1.0f, 0.0f, 0.0f, 0.0f );
		parms[s + 1].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	}
	parms[RENDERPARM_VERTEXCOLOR_ADD].Set( 1.0f, 1.0f, 1.0f, 1.0f );
	parms[RENDERPARM_MVPMATRIX_X].Set( 0.5f, 0.0f, 0.0f, -1.0f );
	parms[RENDERPARM_MVPMATRIX_Y].Set( 0.0f, 0.5f, 0.0f, -1.0f );
	parms[RENDERPARM_MVPMATRIX_W].Set( 0.0f, 0.0f, 0.0f, 1.0f );
	parms[RENDERPARM_MODELMATRIX_X].Set( 16.0f, 0.0f, 0.0f, -32.0f );
	parms[RENDERPARM_MODELMATRIX_Y].Set( 0.0f, 16.0f, 0.0f, -32.0f );
	parms[RENDERPARM_MODELMATRIX_Z].Set( 0.0f, 0.0f, 1.0f, 0.0f );

	latch.viewport = { 0, 0, SIZE, SIZE };
	latch.scissor = latch.viewport;
	constexpr size_t TEX_2D = static_cast<size_t>( textureKind_t::TEX_2D );
	latch.textures[0][TEX_2D] = bump;
	latch.textures[1][TEX_2D] = white;
	latch.textures[2][TEX_2D] = white;
	latch.textures[3][TEX_2D] = diffuse;
	latch.textures[4][TEX_2D] = white;
	dc.vertexBuffer = vertexBuffer;
	dc.indexBuffer = indexBuffer;
	dc.numIndexes = 6;
	dc.layout = LAYOUT_DRAW_VERT;
	dc.topology = primitive_t::TRIANGLES;
	dc.parms = parms.data();
	ready = true;
}

idTestTracedFloor::~idTestTracedFloor() {
	if ( !fixture.Ready() || gpu.device.IsLost() ) {
		return;
	}
	fixture.recorder.EndScenePass();
	fixture.recorder.SetTraceSource( {} );
	fixture.recorder.SetSkinning( nullptr );
	fixture.recorder.EndPass();
	gpu.WaitIdle();
	history.Drop();
	if ( joints != bufferHandle_t::NONE ) {
		fixture.buffers.Destroy( joints );
	}
	if ( defaults ) {
		rtPasses.DestroyDefaults();
	}
	if ( vertexBuffer != bufferHandle_t::NONE ) {
		fixture.buffers.Destroy( vertexBuffer );
	}
	if ( indexBuffer != bufferHandle_t::NONE ) {
		fixture.buffers.Destroy( indexBuffer );
	}
	for ( const textureHandle_t handle : { diffuse, bump, leaning, white } ) {
		if ( handle != textureHandle_t::NONE ) {
			gpu.textures.Destroy( handle );
		}
	}
	pool.FreeAll();
	CheckNoLayerErrors( gpu );
}

// The first update is the full one with the records; a later one holds the instances alone, as a frame's does.
bool idTestTracedFloor::MoveCasters( float shift ) {
	// N's instance may cast, its geometry does not: the BLAS holds it not opaque, and the ray asks its record
	constexpr uint32 CASTER = gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW;
	const bool first = ( sceneSequence == 0 );
	rtTestFrame_t frame( ++sceneSequence, first );
	const auto quad = [&]( int record, uint32 flags, const rect_t & rect, float x, float z, bool towardLight ) {
		if ( first ) {
			frame.Write( record, 0, 6, flags );
			frame.writes.back().record.flags = flags;
		}
		const uint64 blasKey = ( ( flags & gpuSceneGeometry_t::GEO_CASTS_SHADOW ) != 0 ) ? 0x700 : 0x710;
		gpuSceneInstance_t & instance = frame.Instance( static_cast<uint32>( record ), GpuScene_InstanceMask( GpuScene_Group( flags ), true, true ), blasKey,
			idVec3( rect.x0 + x, rect.y0, z ) );
		instance.transform[0][0] = ( rect.x1 - rect.x0 ) * 0.25f;
		instance.transform[1][1] = ( rect.y1 - rect.y0 ) * 0.25f;
		// a triangle's side is its object's: a mirrored instance shows a ray the other one
		instance.transform[2][2] = towardLight ? 1.0f : -1.0f;
	};
	quad( 0, CASTER, FLOOR, 0.0f, 0.0f, true );
	quad( 1, CASTER | gpuSceneGeometry_t::GEO_NO_SELF_SHADOW, LOCAL_CASTER, shift, CASTER_Z, false );
	quad( 2, CASTER, GLOBAL_CASTER, shift, CASTER_Z, false );
	quad( 3, gpuSceneGeometry_t::GEO_OPAQUE, NO_SHADOWS, 0.0f, CASTER_Z, false );
	quad( 4, CASTER, FACES_LIGHT, 0.0f, CASTER_Z, true );
	if ( !first ) {
		fixture.recorder.EndPass();
	}
	gpuSceneStats_t stats;
	const bool built = gpuScene.Update( frame.Update( vertexBuffer, indexBuffer ) ) && rt.Build( graph, gpuScene, nullptr, stats )
		&& stats.tlasInstances == 5 && stats.waiting == 0 && stats.traceable;
	fixture.recorder.Invalidate();
	return Check( built, va( "the casters at %.1f, update %u and its build: %s", shift, sceneSequence, RtStats( stats ).c_str() ) );
}

bool idTestTracedFloor::Begin( bool bracket ) {
	fixture.recorder.EndScenePass();
	fixture.recorder.SetHdr( true, PRE_EXPOSURE );
	clearDesc_t clear = {};
	clear.rect = latch.viewport;
	clear.color = true;
	clear.colorWriteMask = 0xF;
	renderLatch_t clearLatch = latch;
	clearLatch.stateBits = 0;
	fixture.recorder.Clear( clearLatch, clear );
	if ( !bracket ) {
		return true;
	}
	fixture.recorder.EndPass();
	if ( !Check( fixture.scene.EnsureLights(), va( "the light target" ) ) ) {
		return false;
	}
	fixture.scene.ClearLights( gpu.barriers, gpu.List(), { 0, 0, SIZE, SIZE } );
	fixture.recorder.BeginScenePass( "traced lights", d3d12PassTarget_t::LIGHTS );
	return true;
}

// The floor's object space is its x and y over 16.
void idTestTracedFloor::Draw( programHandle_t program, const light_t & light, uint32 mask, uint32 noiseIndex, uint64 depthFunc ) {
	parms[RENDERPARM_LOCALLIGHTORIGIN].Set( ( light.origin.x + 32.0f ) / 16.0f, ( light.origin.y + 32.0f ) / 16.0f, light.origin.z, 1.0f );
	parms[RENDERPARM_DIFFUSEMODIFIER].Set( light.color.x, light.color.y, light.color.z, 1.0f );
	parms[RENDERPARM_RT_LIGHT].Set( light.origin.x, light.origin.y, light.origin.z, light.radius );
	parms[RENDERPARM_RT_SHADOW].Set( static_cast<float>( mask ), static_cast<float>( noiseIndex ), penumbraScale, least );
	latch.textures[0][static_cast<size_t>( textureKind_t::TEX_2D )] = leans ? leaning : bump;
	DrawQuad( program, depthFunc | GLS_DEPTHMASK | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE );
}

void idTestTracedFloor::DrawQuad( programHandle_t program, uint64 stateBits ) {
	latch.program = program;
	latch.stateBits = stateBits;
	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = dc.layout;
	fixture.recorder.Draw( latch, key, dc );
}

bool idTestTracedFloor::Skin() {
	idJointMat rest;
	rest.SetRotation( mat3_identity );
	rest.SetTranslation( vec3_origin );
	joints = fixture.buffers.Create( bufferType_t::JOINT, bufferUsage_t::FRAME, sizeof( rest ), &rest );
	if ( !Check( joints != bufferHandle_t::NONE, "the joint at rest" ) ) {
		return false;
	}
	const skinJob_t job = { vertexBuffer, 0, 4, joints, 0, 0 };
	fixture.recorder.EndPass();
	const bool skinned = skinning.Begin( graph, std::span( &job, 1 ), nullptr );
	fixture.recorder.Invalidate();
	if ( !Check( skinned && skinning.Find( vertexBuffer, 0, joints, 0 ) == 0u, "the floor skinned" ) ) {
		return false;
	}
	fixture.recorder.SetSkinning( &skinning );
	rt.SetSkinning( &skinning );
	dc.layout = LAYOUT_SKINNED_VERT;
	dc.jointBuffer = joints;
	dc.jointOffset = 0;
	return true;
}

idTestTracedFloor::pair_t idTestTracedFloor::Read( bool lights ) {
	fixture.recorder.EndPass();
	pair_t texels;
	texels.scene = ReadFloatSurface( gpu, fixture.scene.Color( true ) );
	fixture.NewList();
	if ( lights ) {
		texels.lights = ReadFloatSurface( gpu, fixture.scene.Lights() );
		fixture.NewList();
	}
	// the reads waited for the GPU: what the frame's lists took of the ring is free again
	fixture.constants.CloseChunk( gpu.WaitedFence() );
	fixture.constants.Retire( gpu.WaitedFence() );
	return texels;
}

float idTestTracedFloor::DepthIn( float x, float y, const idVec3 & origin, std::span<const rect_t> casters ) {
	const float t = ( -START - CASTER_Z ) / ( -START - origin.z );
	const float hx = x + ( origin.x - x ) * t;
	const float hy = y + ( origin.y - y ) * t;
	float deepest = -idMath::INFINITY;
	for ( const rect_t & caster : casters ) {
		deepest = Max( deepest, Min( Min( hx - caster.x0, caster.x1 - hx ), Min( hy - caster.y0, caster.y1 - hy ) ) / ( 1.0f - t ) );
	}
	return deepest;
}

// Rings of equal area, so every point stands for the same part of the disk, as RtDisk's do.
float idTestTracedFloor::Hidden( float x, float y, const light_t & light, std::span<const rect_t> casters ) {
	constexpr int RINGS = 16;
	constexpr int SPOKES = 64;
	const idVec3 start( x, y, -START );
	idVec3 axis = light.origin - idVec3( x, y, 0.0f );
	axis.Normalize();
	idVec3 right, up;
	axis.NormalVectors( right, up );
	int hidden = 0;
	for ( int ring = 0; ring < RINGS; ring++ ) {
		const float radius = light.radius * idMath::Sqrt( ( ring + 0.5f ) / RINGS );
		for ( int spoke = 0; spoke < SPOKES; spoke++ ) {
			float s, c;
			idMath::SinCos( ( spoke + 0.5f ) * idMath::TWO_PI / SPOKES, s, c );
			const idVec3 path = light.origin + ( right * c + up * s ) * radius - start;
			const float t = ( CASTER_Z - start.z ) / path.z;
			const float hx = start.x + path.x * t;
			const float hy = start.y + path.y * t;
			for ( const rect_t & caster : casters ) {
				if ( hx > caster.x0 && hx < caster.x1 && hy > caster.y0 && hy < caster.y1 ) {
					hidden++;
					break;
				}
			}
		}
	}
	return static_cast<float>( hidden ) / ( RINGS * SPOKES );
}

bool idTestTracedFloor::Same( const idVec4 & a, const idVec3 & b, float tolerance ) {
	for ( int c = 0; c < 3; c++ ) {
		if ( idMath::Fabs( a[c] - b[c] ) > tolerance * Max( 0.01f, idMath::Fabs( b[c] ) ) ) {
			return false;
		}
	}
	return true;
}

// What one draw of interaction_rt leaves in both targets: the light target holds the scene's colour inside the
// shadows and nothing outside; the scene is what interaction.vfp draws, shadowed or not.
void RtDraw( idTestGpu & gpu ) {
	using bed_t = idTestTracedFloor;
	using rect_t = bed_t::rect_t;
	using pair_t = bed_t::pair_t;
	constexpr int SIZE = bed_t::SIZE;
	constexpr float CASTER_Z = bed_t::CASTER_Z;
	constexpr float START = bed_t::START;
	constexpr float LIGHT_RADIUS = 6.0f;
	constexpr rect_t LOCAL_CASTER = bed_t::LOCAL_CASTER;
	constexpr rect_t GLOBAL_CASTER = bed_t::GLOBAL_CASTER;
	const idVec3 lightOrigin( 0.0f, 0.0f, -16.0f );
	const idVec3 lightColor( 0.5f, 0.25f, 0.125f );

	bed_t bed( gpu );
	if ( !bed.Ready() ) {
		return;
	}
	idTestRecorder & fixture = bed.fixture;
	const programHandle_t traced = bed.traced;
	const programHandle_t plain = bed.plain;
	bool & traceable = bed.traceable;
	int & asked = bed.asked;
	Check( fixture.shaders.Program( traced ).traces && !fixture.shaders.Program( plain ).traces, "only interaction_rt asks for the trace source" );
	// the TLAS is a structure read of the draw's pass: in one batch with its build, the build's UAV barrier comes first
	std::vector<d3d12GraphRead_t> traceReads;
	static_cast<void>( bed.rtPasses.DrawResources( bed.graph, bed.rt, bed.gpuScene, traceReads ) );
	Check( std::ranges::count_if( traceReads, [&bed]( const d3d12GraphRead_t & read ) {
		return read.import.resource == bed.rt.Tlas() && read.access == d3d12GraphAccess_t::AS_READ;
	} ) == 1,
		"a traced draw reads the TLAS as a structure" );

	const auto draw = [&]( programHandle_t program, uint32 mask, float radius, uint32 noiseIndex ) {
		bed.Draw( program, { lightOrigin, lightColor, radius }, mask, noiseIndex );
	};
	const auto begin = [&]( bool bracket ) {
		return bed.Begin( bracket );
	};
	const auto read = [&]( bool lights ) {
		return bed.Read( lights );
	};
	const auto depthIn = [&]( float x, float y, std::span<const rect_t> casters ) {
		return bed_t::DepthIn( x, y, lightOrigin, casters );
	};
	const auto same = &bed_t::Same;
	const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;
	// The light target is the scene inside the shadows of casters and zero outside, a quarter unit clear of their
	// edges; the scene is times what interaction.vfp drew, and lit everywhere.
	const auto checkHard = [&]( const char * label, const pair_t & texels, std::span<const rect_t> casters, const std::vector<idVec4> & reference,
							   float times, float least = 0.0f ) {
		if ( !Check( texels.scene.size() == numTexels && texels.lights.size() == numTexels && reference.size() == numTexels,
				 va( "%s: read", label ) ) ) {
			return;
		}
		int wrongLights = 0, wrongScene = 0, dark = 0, shadowed = 0, unsent = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				const idVec4 & scene = texels.scene[at];
				dark += ( scene.x > 0.0f && scene.y > 0.0f && scene.z > 0.0f ) ? 0 : 1;
				wrongScene += same( scene, reference[at].ToVec3() * times, 2e-3f ) ? 0 : 1;
				const float depth = depthIn( column - 31.5f, row - 31.5f, casters );
				if ( idMath::Fabs( depth ) < 0.25f ) {
					continue;
				}
				const bool sent = Max( Max( scene.x, scene.y ), scene.z ) > least;
				const idVec3 want = ( depth > 0.0f && sent ) ? scene.ToVec3() : vec3_zero;
				shadowed += ( depth > 0.0f && sent ) ? 1 : 0;
				unsent += ( depth > 0.0f && !sent ) ? 1 : 0;
				if ( !same( texels.lights[at], want, 1e-3f ) && wrongLights++ == 0 ) {
					first = va( "( %d, %d ) holds %s, not %s", column, row, texels.lights[at].ToString( 4 ), want.ToString( 4 ) );
				}
			}
		}
		Check( wrongLights == 0, va( "%s: %d pixels of the light target are wrong; %s", label, wrongLights, first.c_str() ) );
		Check( wrongScene == 0 && dark == 0, va( "%s: %d pixels of the scene unlike interaction.vfp's, %d dark", label, wrongScene, dark ) );
		Check( casters.empty() == ( shadowed + unsent == 0 ), va( "%s: %d pixels in shadow, %d of them under the least light", label, shadowed + unsent, unsent ) );
	};

	constexpr rect_t BOTH[] = { LOCAL_CASTER, GLOBAL_CASTER };
	constexpr rect_t GLOBAL[] = { GLOBAL_CASTER };
	constexpr uint32 EVERY = gpuSceneInstance_t::MASK_SHADOW;
	if ( !begin( false ) ) {
		return;
	}
	draw( plain, EVERY, 0.0f, 0 );
	const std::vector<idVec4> reference = read( false ).scene;
	Check( asked == 0, "interaction.vfp does not ask for the trace source" );

	if ( begin( true ) ) {
		draw( traced, EVERY, 0.0f, 0 );
		checkHard( "every caster", read( true ), BOTH, reference, 1.0f );
		Check( asked == 1, va( "a traced draw asks once: %d", asked ) );
	}
	// no ray where the light adds less than least to every channel: a hundredth over the shadows' brightest
	// pixel none of them is shadowed, a hundredth under their darkest all are
	float dimmest = idMath::INFINITY, brightest = 0.0f;
	for ( int row = 0; row < SIZE; row++ ) {
		for ( int column = 0; column < SIZE; column++ ) {
			const idVec4 & c = reference[static_cast<size_t>( row ) * SIZE + column];
			if ( depthIn( column - 31.5f, row - 31.5f, BOTH ) > 0.25f ) {
				dimmest = Min( dimmest, Max( Max( c.x, c.y ), c.z ) );
				brightest = Max( brightest, Max( Max( c.x, c.y ), c.z ) );
			}
		}
	}
	for ( const float least : { brightest * 1.01f, dimmest * 0.99f } ) {
		if ( begin( true ) ) {
			bed.least = least;
			draw( traced, EVERY, 0.0f, 0 );
			bed.least = 0.0f;
			checkHard( ( least > brightest ) ? "a light under the least" : "a light over the least", read( true ), BOTH, reference, 1.0f, least );
		}
	}
	// a local surface takes only the shadows of the casters that are not local
	if ( begin( true ) ) {
		draw( traced, gpuSceneInstance_t::MASK_SHADOW_GLOBAL, 0.0f, 0 );
		checkHard( "the casters of a local surface", read( true ), GLOBAL, reference, 1.0f );
	}
	// nothing built, an update refused: the draw lights and shadows nothing
	if ( begin( true ) ) {
		traceable = false;
		draw( traced, EVERY, 0.0f, 0 );
		traceable = true;
		checkHard( "nothing to trace", read( true ), {}, reference, 1.0f );
	}
	// a list submitted between two draws: the buffers decay, b4 is gone, and the second draw has both again
	if ( begin( true ) ) {
		draw( traced, EVERY, 0.0f, 0 );
		fixture.NextList();
		draw( traced, EVERY, 0.0f, 0 );
		checkHard( "two draws across a submit", read( true ), BOTH, reference, 2.0f );
	}

	// interaction_rt_hard (R17) outside the bracket: interaction.vfp's colour, black inside the shadows
	const programHandle_t hard = fixture.Program( "interaction_rt_hard" );
	Check( hard != programHandle_t::NONE && fixture.shaders.Program( hard ).traces, "interaction_rt_hard traces" );
	const auto checkScene = [&]( const char * label, std::span<const rect_t> casters ) {
		const std::vector<idVec4> scene = read( false ).scene;
		if ( !Check( scene.size() == numTexels, va( "%s: read", label ) ) ) {
			return;
		}
		int wrong = 0, shadowed = 0;
		idStr first;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				const float depth = depthIn( column - 31.5f, row - 31.5f, casters );
				if ( idMath::Fabs( depth ) < 0.25f ) {
					continue;
				}
				shadowed += ( depth > 0.0f ) ? 1 : 0;
				const idVec3 want = ( depth > 0.0f ) ? vec3_zero : reference[at].ToVec3();
				if ( !same( scene[at], want, 2e-3f ) && wrong++ == 0 ) {
					first = va( "( %d, %d ) holds %s, not %s", column, row, scene[at].ToString( 4 ), want.ToString( 4 ) );
				}
			}
		}
		Check( wrong == 0 && casters.empty() == ( shadowed == 0 ), va( "%s: %d pixels wrong, %d in shadow; %s", label, wrong, shadowed, first.c_str() ) );
	};
	if ( hard != programHandle_t::NONE ) {
		if ( begin( false ) ) {
			draw( hard, EVERY, 0.0f, 0 );
			checkScene( "hard, every caster", BOTH );
		}
		if ( begin( false ) ) {
			draw( hard, gpuSceneInstance_t::MASK_SHADOW_GLOBAL, 0.0f, 0 );
			checkScene( "hard, the casters of a local surface", GLOBAL );
		}
		if ( begin( false ) ) {
			traceable = false;
			draw( hard, EVERY, 0.0f, 0 );
			traceable = true;
			checkScene( "hard, nothing to trace", {} );
		}
		// The ray ends the disk's radius short of the centre, as interaction_rt's: a lamp 2 units under G lights
		// the floor straight above it past G when its radius is 3, and is hidden by G when it is 0.
		const bed_t::light_t lamp = { idVec3( 14.0f, 9.0f, -6.0f ), lightColor, 3.0f };
		const size_t above = static_cast<size_t>( 40 ) * SIZE + 45;
		std::vector<idVec4> lampLit, mounted, point;
		if ( begin( false ) ) {
			bed.Draw( plain, lamp, EVERY, 0 );
			lampLit = read( false ).scene;
		}
		if ( begin( false ) ) {
			bed.Draw( hard, lamp, EVERY, 0 );
			mounted = read( false ).scene;
		}
		if ( begin( false ) ) {
			bed.Draw( hard, { lamp.origin, lamp.color, 0.0f }, EVERY, 0 );
			point = read( false ).scene;
		}
		if ( Check( lampLit.size() == numTexels && mounted.size() == numTexels && point.size() == numTexels, "the lamp's frames are read" ) ) {
			Check( lampLit[above].x > 0.0f && same( mounted[above], lampLit[above].ToVec3(), 2e-3f ) && point[above].ToVec3() == vec3_zero,
				va( "a lamp of radius 3 lights past its mount, of radius 0 not: %s, %s, %s", lampLit[above].ToString( 4 ), mounted[above].ToString( 4 ),
					point[above].ToString( 4 ) ) );
		}
	}

	// A light of radius 6 is a disk that faces the pixel: 1 where the casters stop every ray to it, -1 where none,
	// 0 in the penumbra. The disk's image on the casters' plane is convex, so its rim decides; the casters are
	// shrunk and grown by half a unit for the pixel's own size.
	const auto softKind = [&]( float x, float y ) {
		constexpr float MARGIN = 0.5f;
		constexpr int SPOKES = 64;
		const idVec3 origin( x, y, -START );
		idVec3 axis = lightOrigin - idVec3( x, y, 0.0f );
		axis.Normalize();
		idVec3 right, up;
		axis.NormalVectors( right, up );
		int stopped = 0, passed = 0, rays = 0;
		for ( int ring = 0; ring < 3; ring++ ) {
			for ( int spoke = 0; spoke < SPOKES; spoke++ ) {
				float s, c;
				idMath::SinCos( spoke * idMath::TWO_PI / SPOKES, s, c );
				const idVec3 path = lightOrigin + ( right * c + up * s ) * ( LIGHT_RADIUS * ( 1.0f - 0.5f * ring ) ) - origin;
				const float t = ( CASTER_Z - origin.z ) / path.z;
				const float hx = origin.x + path.x * t;
				const float hy = origin.y + path.y * t;
				float deepest = -idMath::INFINITY;
				for ( const rect_t & caster : { LOCAL_CASTER, GLOBAL_CASTER } ) {
					deepest = Max( deepest, Min( Min( hx - caster.x0, caster.x1 - hx ), Min( hy - caster.y0, caster.y1 - hy ) ) );
				}
				rays++;
				stopped += ( deepest > MARGIN ) ? 1 : 0;
				passed += ( deepest < -MARGIN ) ? 1 : 0;
			}
		}
		return ( stopped == rays ) ? 1 : ( passed == rays ) ? -1
															: 0;
	};
	// In the penumbra about half of the pixels are shadowed, and another noise index moves the pattern there only.
	const auto soft = [&]( uint32 noiseIndex ) {
		pair_t texels;
		if ( begin( true ) ) {
			draw( traced, EVERY, LIGHT_RADIUS, noiseIndex );
			texels = read( true );
		}
		return texels;
	};
	const pair_t first = soft( 0 );
	const pair_t again = soft( 0 );
	const pair_t other = soft( 1 );
	if ( Check( first.lights.size() == numTexels && again.lights.size() == numTexels && other.lights.size() == numTexels, va( "the soft shadows are read" ) ) ) {
		int wrong = 0, umbra = 0, edge = 0, edgeShadowed = 0, moved = 0, movedOutside = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				const int kind = softKind( column - 31.5f, row - 31.5f );
				const bool shadowed = first.lights[at].x > 0.0f;
				const bool differs = ( other.lights[at].x > 0.0f ) != shadowed;
				if ( kind != 0 ) {
					umbra += ( kind > 0 ) ? 1 : 0;
					wrong += ( shadowed == ( kind > 0 ) ) ? 0 : 1;
					movedOutside += differs ? 1 : 0;
				} else {
					edge++;
					edgeShadowed += shadowed ? 1 : 0;
					moved += differs ? 1 : 0;
				}
				// all of the light or none
				const bool whole = !shadowed || same( first.lights[at], first.scene[at].ToVec3(), 1e-3f );
				wrong += whole ? 0 : 1;
			}
		}
		Check( wrong == 0 && umbra > 50, va( "radius %g: %d pixels wrong outside the penumbra, %d in the umbra", LIGHT_RADIUS, wrong, umbra ) );
		Check( edgeShadowed * 5 > edge && edgeShadowed * 5 < edge * 4, va( "radius %g: %d of %d penumbra pixels in shadow", LIGHT_RADIUS, edgeShadowed, edge ) );
		Check( moved * 10 > edge && movedOutside == 0, va( "noise index 1 moves %d of %d penumbra pixels and %d others", moved, edge, movedOutside ) );
		Check( first.lights == again.lights && first.scene == again.scene, va( "the same noise index gives the same frame" ) );
	}

	// a skinned draw of interaction_rt reads the vertices the rays read, in one state (the layer would say)
	if ( bed.Skin() && begin( true ) ) {
		draw( traced, EVERY, 0.0f, 0 );
		checkHard( "every caster, the floor skinned", read( true ), BOTH, reference, 1.0f );
	}
}

/*
	The traced lights end to end over idTestTracedFloor, as RB_DrawTracedLights runs them: the bracket, a draw of
	interaction_rt per light, the resolve. The scene then holds every light but inside its own shadows, whatever
	the other lights do there.
*/
void RtShadows( idTestGpu & gpu ) {
	using bed_t = idTestTracedFloor;
	using rect_t = bed_t::rect_t;
	using light_t = bed_t::light_t;
	constexpr int SIZE = bed_t::SIZE;
	constexpr rect_t BOTH[] = { bed_t::LOCAL_CASTER, bed_t::GLOBAL_CASTER };
	constexpr rect_t GLOBAL[] = { bed_t::GLOBAL_CASTER };
	constexpr uint32 EVERY = gpuSceneInstance_t::MASK_SHADOW;
	// the two share the green channel and nothing else
	const light_t first = { idVec3( 0.0f, 0.0f, -16.0f ), idVec3( 0.5f, 0.25f, 0.0f ), 0.0f };
	const light_t second = { idVec3( 0.0f, 24.0f, -16.0f ), idVec3( 0.0f, 0.25f, 0.125f ), 0.0f };

	bed_t bed( gpu );
	if ( !bed.Ready() ) {
		return;
	}
	const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;
	// a light alone and unshadowed, as interaction.vfp draws it
	const auto alone = [&]( const light_t & light ) {
		std::vector<idVec4> texels;
		if ( bed.Begin( false ) ) {
			bed.Draw( bed.plain, light, EVERY, 0 );
			texels = bed.Read( false ).scene;
		}
		return texels;
	};
	// the end of the bracket and the resolve, as the context runs them
	const auto resolve = [&]( bool show ) {
		bed.fixture.recorder.EndScenePass();
		bed.fixture.recorder.EndPass();
		rtShadowSettings_t settings;
		settings.enabled = true;
		settings.show = show;
		settings.denoiser = rtDenoiser_t::NONE;
		settings.history = false;
		bed.rtPasses.Shadows( bed.graph, bed.fixture.scene, bed.history, settings, rtView_t(), { 0, 0, SIZE, SIZE }, bed_t::PRE_EXPOSURE, nullptr );
		bed.fixture.recorder.Invalidate();
		return bed.Read( false ).scene;
	};
	const std::vector<idVec4> firstAlone = alone( first );
	const std::vector<idVec4> secondAlone = alone( second );
	if ( !Check( firstAlone.size() == numTexels && secondAlone.size() == numTexels, va( "the lights alone" ) ) ) {
		return;
	}

	struct drawn_t {
		const light_t * light;
		const std::vector<idVec4> * alone;
		std::span<const rect_t> casters; // whose shadows the floor takes of it
		uint32 mask;
		bool above = false; // the light stands above the floor, which then shadows all of itself
	};
	// A quarter unit clear of the shadows' edges, the scene is the sum of the lights that no caster hides.
	const auto checkHard = [&]( const char * label, std::span<const drawn_t> lights ) {
		if ( !bed.Begin( true ) ) {
			return;
		}
		uint32 noise = 0;
		bool casts = false;
		for ( const drawn_t & drawn : lights ) {
			bed.Draw( bed.traced, *drawn.light, drawn.mask, noise++ );
			casts = casts || !drawn.casters.empty() || drawn.above;
		}
		const std::vector<idVec4> scene = resolve( false );
		if ( !Check( scene.size() == numTexels, va( "%s: read", label ) ) ) {
			return;
		}
		int wrong = 0, shadowed = 0;
		idStr firstWrong;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				idVec3 want = vec3_zero;
				bool edge = false, hidden = false;
				for ( const drawn_t & drawn : lights ) {
					const float depth = drawn.above ? 1.0f : bed_t::DepthIn( column - 31.5f, row - 31.5f, drawn.light->origin, drawn.casters );
					// on the floor's diagonal that point lies on the seam of its two triangles, where WARP lets some rays pass
					edge = edge || idMath::Fabs( depth ) < 0.25f || ( drawn.above && column == row );
					hidden = hidden || depth > 0.0f;
					if ( depth <= 0.0f ) {
						want += ( *drawn.alone )[at].ToVec3();
					}
				}
				if ( edge ) {
					continue;
				}
				shadowed += hidden ? 1 : 0;
				if ( !bed_t::Same( scene[at], want, 5e-3f ) && wrong++ == 0 ) {
					firstWrong = va( "( %d, %d ) holds %s, not %s", column, row, scene[at].ToString( 4 ), want.ToString( 4 ) );
				}
			}
		}
		Check( wrong == 0, va( "%s: %d pixels of the scene are wrong; %s", label, wrong, firstWrong.c_str() ) );
		Check( casts == ( shadowed > 100 ), va( "%s: %d pixels in a shadow", label, shadowed ) );
	};

	// N and F stand between the light and the floor, and the floor under them is expected lit
	const auto under = [&]( const rect_t & quad ) {
		int pixels = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				pixels += ( bed_t::DepthIn( column - 31.5f, row - 31.5f, first.origin, std::span( &quad, 1 ) ) > 0.25f ) ? 1 : 0;
			}
		}
		return pixels;
	};
	Check( under( bed_t::NO_SHADOWS ) > 100, va( "the noshadows quad stands over %d pixels of the floor", under( bed_t::NO_SHADOWS ) ) );
	Check( under( bed_t::FACES_LIGHT ) > 100, va( "the quad that faces the light stands over %d pixels of the floor", under( bed_t::FACES_LIGHT ) ) );
	const drawn_t one[] = { { &first, &firstAlone, BOTH, EVERY } };
	checkHard( "one light", one );
	// where one light's shadow falls into the other's light, the scene keeps the other's, per channel
	const drawn_t two[] = { { &first, &firstAlone, BOTH, EVERY }, { &second, &secondAlone, BOTH, EVERY } };
	checkHard( "two lights", two );
	// a local surface takes no shadow of a local caster
	const drawn_t local[] = { { &first, &firstAlone, GLOBAL, gpuSceneInstance_t::MASK_SHADOW_GLOBAL } };
	checkHard( "a local surface", local );
	// nothing may be traced: the lights stay whole
	bed.traceable = false;
	const drawn_t untraced[] = { { &first, &firstAlone, {}, EVERY } };
	checkHard( "nothing to trace", untraced );
	bed.traceable = true;
	// A light above the floor, which a leaning bump still turns toward it: the floor's own side stands between
	// them, as the cap of its stencil volume would. Each ray comes back through its pixel's point, up to the edge.
	const light_t above = { idVec3( 48.0f, 0.0f, 1.0f ), idVec3( 0.5f, 0.5f, 0.5f ), 0.0f };
	bed.leans = true;
	const std::vector<idVec4> aboveAlone = alone( above );
	if ( Check( aboveAlone.size() == numTexels, va( "the light above the floor alone" ) ) ) {
		int lit = 0;
		for ( const idVec4 & texel : aboveAlone ) {
			lit += ( texel.x > 1e-3f ) ? 1 : 0;
		}
		Check( lit == SIZE * SIZE, va( "the leaning bump takes the light above the floor in %d pixels", lit ) );
		const drawn_t own[] = { { &above, &aboveAlone, {}, EVERY, true } };
		checkHard( "a light above the floor", own );
	}
	bed.leans = false;

	// r_rtDebug 6: what is left of the lights in the scene's place, white where all of it is
	if ( bed.Begin( true ) ) {
		bed.Draw( bed.traced, first, EVERY, 0 );
		const std::vector<idVec4> shown = resolve( true );
		if ( Check( shown.size() == numTexels, va( "shown: read" ) ) ) {
			int wrong = 0;
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const float depth = bed_t::DepthIn( column - 31.5f, row - 31.5f, first.origin, BOTH );
					const float want = ( depth > 0.0f ) ? 0.0f : bed_t::PRE_EXPOSURE;
					const bool right = bed_t::Same( shown[static_cast<size_t>( row ) * SIZE + column], idVec3( want, want, want ), 1e-3f );
					wrong += ( right || idMath::Fabs( depth ) < 0.25f ) ? 0 : 1;
				}
			}
			Check( wrong == 0, va( "shown: %d pixels are neither all of the light nor none", wrong ) );
		}
	}

	// A light of radius 6: over 64 noise indices a pixel loses the part of the light's disk that the casters hide.
	constexpr uint32 ROUNDS = 64;
	light_t wide = first;
	wide.radius = 6.0f;
	std::vector<float> left( numTexels, 0.0f );
	bool read = true;
	for ( uint32 round = 0; round < ROUNDS && read; round++ ) {
		read = bed.Begin( true );
		if ( read ) {
			bed.Draw( bed.traced, wide, EVERY, round );
			const std::vector<idVec4> scene = resolve( false );
			read = ( scene.size() == numTexels );
			for ( size_t at = 0; at < numTexels && read; at++ ) {
				left[at] += scene[at].x / Max( firstAlone[at].x, 1e-6f );
			}
		}
	}
	if ( Check( read, va( "the soft shadows are read" ) ) ) {
		float worst = 0.0f, total = 0.0f;
		int penumbra = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const float hidden = bed_t::Hidden( column - 31.5f, row - 31.5f, wide, BOTH );
				const float error = idMath::Fabs( 1.0f - left[static_cast<size_t>( row ) * SIZE + column] / static_cast<float>( ROUNDS ) - hidden );
				worst = Max( worst, error );
				total += error;
				penumbra += ( hidden > 0.05f && hidden < 0.95f ) ? 1 : 0;
			}
		}
		const float mean = total / static_cast<float>( numTexels );
		Check( worst < 0.12f && mean < 0.006f && penumbra > 200, va( "radius %g over %u noise indices: the shadow is off the hidden part of "
																	 "the light by %.3f at most and %.4f on average, %d pixels of penumbra",
																	 wide.radius, ROUNDS, worst, mean, penumbra ) );
	}

	// NRD's penumbrae: where a caster takes the light, the light target's alpha holds the luminance taken times the
	// radius of the nearest caster's penumbra, SIGMA's for a local light; without them it holds nothing. The disk
	// faces the pixel: its point lies within 6 sin of the axis' tilt above or below the light, which bounds the radius.
	const auto alphaOf = [&]( float scale ) {
		std::vector<idVec4> lights;
		bed.penumbraScale = scale;
		if ( bed.Begin( true ) ) {
			bed.Draw( bed.traced, wide, EVERY, 0 );
			bed.fixture.recorder.EndScenePass();
			lights = bed.Read( true ).lights;
		}
		bed.penumbraScale = 0.0f;
		return lights;
	};
	const std::vector<idVec4> plainAlpha = alphaOf( 0.0f );
	const std::vector<idVec4> penumbrae = alphaOf( rtShadowSettings_t::PENUMBRA_SCALE );
	if ( Check( plainAlpha.size() == numTexels && penumbrae.size() == numTexels, va( "the light target's alpha is read" ) ) ) {
		int nonzero = 0, taken = 0, wrong = 0;
		idStr firstWrong;
		const float lift = bed_t::START;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				nonzero += ( plainAlpha[at].w != 0.0f ) ? 1 : 0;
				const idVec4 & texel = penumbrae[at];
				const float luminance = 0.2126f * texel.x + 0.7152f * texel.y + 0.0722f * texel.z;
				if ( luminance <= 1e-6f ) {
					continue;
				}
				taken++;
				const float x = column - 31.5f;
				const float y = row - 31.5f;
				const float reach = idMath::Sqrt( x * x + y * y );
				const float tilt = reach / idMath::Sqrt( reach * reach + wide.origin.z * wide.origin.z );
				const float toCaster = -bed_t::CASTER_Z - lift;
				const auto radiusAt = [&]( float toEmitter ) { return wide.radius * toCaster / ( toEmitter - toCaster ); };
				const float least = radiusAt( -wide.origin.z - lift + wide.radius * tilt );
				const float most = radiusAt( -wide.origin.z - lift - wide.radius * tilt );
				const float radius = texel.w / ( luminance * rtShadowSettings_t::PENUMBRA_SCALE );
				if ( ( radius < least * 0.98f || radius > most * 1.02f ) && wrong++ == 0 ) {
					firstWrong = va( "( %d, %d ) holds %.3f, not %.3f .. %.3f", column, row, radius, least, most );
				}
			}
		}
		Check( nonzero == 0 && taken > 300 && wrong == 0, va( "without the penumbrae %d pixels of the light target's alpha are not 0; "
															  "with them %d of %d taken pixels hold another radius; %s",
															  nonzero, wrong, taken, firstWrong.c_str() ) );
	}
}

/*
	The traced shadows' histories (R18), over the traced floor seen with perspective: the eye 64 under it and a
	pixel of the floor a unit as before, so the floor lies at clip w 64. A frame is the depth pass, the G-buffer with
	its motion against the view before, the bracket of the light and the resolve; shift moves the eye along x, a
	pixel a unit.

	  the reference       the error against the hidden part of the light's disk falls with the frames in the mean; a
	                      sequence drawn twice, a screenshot and a moved eye (a frame alone) as R18 has them
	  nothing traced      a held frame shows the mean's shadows to the byte; without a mean the lights alone
	  NRD                 SIGMA's error after one frame and 16, a hard shadow softened only at its edges, the same
	                      bytes for another epoch, a held frame, a screenshot
*/
void RtHistory( idTestGpu & gpu ) {
	using bed_t = idTestTracedFloor;
	using rect_t = bed_t::rect_t;
	using light_t = bed_t::light_t;
	constexpr int SIZE = bed_t::SIZE;
	constexpr float EYE = 64.0f;
	constexpr float NEAR_PLANE = 1.0f;
	constexpr float FAR_PLANE = 256.0f;
	constexpr float DEPTH_A = ( FAR_PLANE + NEAR_PLANE ) / ( FAR_PLANE - NEAR_PLANE );
	constexpr float DEPTH_B = -2.0f * FAR_PLANE * NEAR_PLANE / ( FAR_PLANE - NEAR_PLANE );
	constexpr rect_t BOTH[] = { bed_t::LOCAL_CASTER, bed_t::GLOBAL_CASTER };
	constexpr uint32 EVERY = gpuSceneInstance_t::MASK_SHADOW;
	const light_t soft = { idVec3( 0.0f, 0.0f, -16.0f ), idVec3( 0.5f, 0.25f, 0.0f ), 6.0f };
	light_t hard = soft;
	hard.radius = 0.0f;

	bed_t bed( gpu );
	if ( !bed.Ready() ) {
		return;
	}
	const programHandle_t depthProgram = bed.fixture.Program( "depth" );
	const programHandle_t gbufferProgram = bed.fixture.Program( "gbuffer" );
	if ( !Check( depthProgram != programHandle_t::NONE && gbufferProgram != programHandle_t::NONE, va( "depth and gbuffer" ) ) ) {
		return;
	}
	const size_t numTexels = static_cast<size_t>( SIZE ) * SIZE;

	// a quad of the bed (object 0..4) over rect at z, seen by an eye shift units along x
	const auto setMvp = [&]( int firstRow, const rect_t & rect, float z, float shift ) {
		const float scale = EYE / 32.0f;
		bed.parms[firstRow + 0].Set( scale * ( rect.x1 - rect.x0 ) * 0.25f, 0.0f, 0.0f, scale * ( rect.x0 - shift ) );
		bed.parms[firstRow + 1].Set( 0.0f, scale * ( rect.y1 - rect.y0 ) * 0.25f, 0.0f, scale * rect.y0 );
		bed.parms[firstRow + 2].Set( 0.0f, 0.0f, DEPTH_A, DEPTH_A * ( z + EYE ) + DEPTH_B );
		bed.parms[firstRow + 3].Set( 0.0f, 0.0f, 1.0f, z + EYE );
	};
	const auto worldToClip = [&]( float shift ) {
		const float scale = EYE / 32.0f;
		return idRenderMatrix( scale, 0.0f, 0.0f, -scale * shift,
			0.0f, scale, 0.0f, 0.0f,
			0.0f, 0.0f, DEPTH_A, DEPTH_A * EYE + DEPTH_B,
			0.0f, 0.0f, 1.0f, EYE );
	};
	const auto viewOf = [&]( float shift, float before, uint32 epoch, uint32 sequence ) {
		rtView_t view;
		const idRenderMatrix now = worldToClip( shift );
		const idRenderMatrix then = worldToClip( before );
		// worldToClip's two halves as GL has them, columns one after the other: the eye looks down +z, so the model
		// view turns the world half a turn about x and the projection turns y back
		const auto modelView = []( float x, float ( &m )[16] ) {
			memset( m, 0, sizeof( m ) );
			m[0] = m[15] = 1.0f;
			m[5] = m[10] = -1.0f;
			m[12] = -x;
			m[14] = -EYE;
		};
		const auto projection = []( float ( &m )[16] ) {
			memset( m, 0, sizeof( m ) );
			m[0] = EYE / 32.0f;
			m[5] = -EYE / 32.0f;
			m[10] = -DEPTH_A;
			m[11] = -1.0f;
			m[14] = DEPTH_B;
		};
		modelView( shift, view.worldToView );
		modelView( before, view.prevWorldToView );
		projection( view.viewToClip );
		projection( view.prevViewToClip );
		view.frameMs = ( sequence > 0 ) ? 1000.0f / 60.0f : 0.0f;
		idRenderMatrix inverse;
		Check( idRenderMatrix::Inverse( now, inverse ), "the view inverts" );
		for ( int row = 0; row < 4; row++ ) {
			for ( int column = 0; column < 4; column++ ) {
				view.clipToWorld[row][column] = inverse[row][column];
				view.worldToClip[row][column] = now[row][column];
				view.prevWorldToClip[row][column] = then[row][column];
			}
		}
		view.origin[0] = shift;
		view.origin[2] = -EYE;
		view.epoch = epoch;
		view.sequence = sequence;
		return view;
	};

	struct shot_t {
		float shift = 0.0f;
		float before = 0.0f; // the shift of the frame before
		light_t light;
		uint32 noise = 0;
		uint32 epoch = 1;
		uint32 sequence = 0;
		bool store = true;
		bool held = false; // the frame traces nothing: no ray meets a caster (rtView_t::held)
		rtShadowSettings_t settings;
	};
	const auto frame = [&]( const shot_t & shot ) -> std::vector<idVec4> {
		bed.fixture.recorder.EndScenePass();
		bed.fixture.recorder.SetHdr( true, bed_t::PRE_EXPOSURE );
		clearDesc_t clear = {};
		clear.rect = bed.latch.viewport;
		clear.color = clear.depth = clear.stencil = true;
		clear.colorWriteMask = 0xF;
		renderLatch_t clearLatch = bed.latch;
		clearLatch.stateBits = 0;
		bed.fixture.recorder.Clear( clearLatch, clear );

		const auto quads = [&]( programHandle_t program, uint64 stateBits ) {
			setMvp( RENDERPARM_MVPMATRIX_X, bed_t::FLOOR, 0.0f, shot.shift );
			setMvp( RENDERPARM_PREVMVPMATRIX_X, bed_t::FLOOR, 0.0f, shot.before );
			bed.DrawQuad( program, stateBits );
		};
		quads( depthProgram, GLS_DEFAULT );
		if ( !BeginTestGBuffer( gpu, bed.fixture ) ) {
			return {};
		}
		bed.parms[RENDERPARM_GBUFFER].Set( 1.0f, 1.0f, SIZE * 0.5f, SIZE * 0.5f );
		quads( gbufferProgram, GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL );
		bed.fixture.recorder.EndScenePass();

		bed.fixture.recorder.EndPass();
		if ( !Check( bed.fixture.scene.EnsureLights(), va( "the light target" ) ) ) {
			return {};
		}
		bed.fixture.scene.ClearLights( gpu.barriers, gpu.List(), { 0, 0, SIZE, SIZE } );
		bed.fixture.recorder.BeginScenePass( "traced lights", d3d12PassTarget_t::LIGHTS );
		bed.Draw( bed.traced, shot.light, shot.held ? 0u : EVERY, shot.noise, GLS_DEPTHFUNC_EQUAL );
		bed.fixture.recorder.EndScenePass();
		bed.fixture.recorder.EndPass();

		rtView_t view = viewOf( shot.shift, shot.before, shot.epoch, shot.sequence );
		view.store = shot.store;
		view.held = shot.held;
		bed.rtPasses.Shadows( bed.graph, bed.fixture.scene, bed.history, shot.settings, view, { 0, 0, SIZE, SIZE }, bed_t::PRE_EXPOSURE, nullptr );
		bed.fixture.recorder.Invalidate();
		return bed.Read( false ).scene;
	};
	// the light alone and unshadowed, as interaction.vfp draws it
	const auto alone = [&]( const light_t & light, float shift ) {
		std::vector<idVec4> texels;
		setMvp( RENDERPARM_MVPMATRIX_X, bed_t::FLOOR, 0.0f, shift );
		if ( bed.Begin( false ) ) {
			bed.Draw( bed.plain, light, EVERY, 0 );
			texels = bed.Read( false ).scene;
		}
		return texels;
	};
	const std::vector<idVec4> softAlone = alone( soft, 0.0f );
	if ( !Check( softAlone.size() == numTexels, va( "the light alone" ) ) ) {
		return;
	}
	// what a frame left of the light, against the part of its disk no caster hides: the root mean square over the penumbra
	const auto penumbraErrorOf = [&]( const std::vector<idVec4> & scene, const std::vector<idVec4> & whole, float shift, std::span<const rect_t> casters,
									 int * pixels = nullptr ) {
		double squares = 0.0;
		int count = 0;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t at = static_cast<size_t>( row ) * SIZE + column;
				if ( scene.size() != numTexels || whole[at].x < 1e-5f ) {
					continue;
				}
				const float hidden = bed_t::Hidden( column - 31.5f + shift, row - 31.5f, soft, casters );
				if ( hidden > 0.05f && hidden < 0.95f ) {
					const double error = scene[at].x / whole[at].x - ( 1.0f - hidden );
					squares += error * error;
					count++;
				}
			}
		}
		if ( pixels != nullptr ) {
			*pixels = count;
		}
		return ( count > 0 ) ? static_cast<float>( sqrt( squares / count ) ) : 1.0f;
	};
	const auto penumbraError = [&]( const std::vector<idVec4> & scene, const std::vector<idVec4> & whole, float shift, int * pixels = nullptr ) {
		return penumbraErrorOf( scene, whole, shift, BOTH, pixels );
	};
	const auto sameBytes = []( const std::vector<idVec4> & a, const std::vector<idVec4> & b ) {
		return !a.empty() && a.size() == b.size() && memcmp( a.data(), b.data(), a.size() * sizeof( idVec4 ) ) == 0;
	};

	shot_t base;
	base.light = soft;
	base.settings.enabled = true;
	base.settings.denoiser = rtDenoiser_t::NONE;
	base.settings.history = true;
	uint32 epoch = 0;
	// frames first..last of a new epoch when first is 0; the noise is the sequence, as with a history
	const auto run = [&]( shot_t shot, uint32 first, uint32 last ) {
		std::vector<idVec4> scene;
		if ( first == 0 ) {
			epoch++;
		}
		shot.epoch = epoch;
		for ( uint32 sequence = first; sequence <= last; sequence++ ) {
			shot.sequence = sequence;
			shot.noise = shot.settings.history ? sequence : 0;
			scene = frame( shot );
		}
		return scene;
	};

	// r_rtReference: the plain mean over the frames, in 32-bit floats; more frames, less error
	int penumbra = 0;
	const float after1 = penumbraError( run( base, 0, 0 ), softAlone, 0.0f, &penumbra );
	shot_t reference = base;
	reference.settings.reference = true;
	Check( sameBytes( run( reference, 0, 0 ), run( base, 0, 0 ) ), va( "the reference's first frame is the frame alone" ) );
	const float after4 = penumbraError( run( reference, 1, 3 ), softAlone, 0.0f );
	const float after16 = penumbraError( run( reference, 4, 15 ), softAlone, 0.0f );
	const float after32 = penumbraError( run( reference, 16, 31 ), softAlone, 0.0f );
	Check( penumbra > 200 && after4 < after1 * 0.75f && after16 < after4 * 0.75f && after16 < 0.12f && after32 < after16, va( "over 1, "
																															  "4, 16 and 32 frames of the reference the penumbra's %d pixels are off by %.3f, %.3f, %.3f and %.3f",
																															  penumbra, after1, after4, after16, after32 ) );
	// the hard shadow of a frame alone, for NRD's below
	shot_t raw = base;
	raw.light = hard;
	raw.settings.history = false;
	const std::vector<idVec4> unfiltered = run( raw, 0, 0 );

	// a sequence drawn twice reads the same mean before and writes the same surface
	const std::vector<idVec4> once = run( reference, 0, 3 );
	Check( sameBytes( once, run( reference, 3, 3 ) ), va( "the reference: a sequence drawn twice gives the same bytes" ) );
	// a screenshot reads the mean and leaves it: the frame after it is the one without it
	shot_t screenshot = reference;
	screenshot.store = false;
	const std::vector<idVec4> captured = run( screenshot, 4, 4 );
	Check( sameBytes( captured, run( reference, 4, 4 ) ), va( "the reference: a screenshot's frame and the frame after it are the "
															  "same bytes" ) );
	// an eye that moved starts the mean again: that frame alone
	static_cast<void>( run( reference, 0, 7 ) );
	shot_t moved = reference;
	moved.shift = 3.0f;
	const std::vector<idVec4> movedMean = run( moved, 8, 8 );
	shot_t movedFirst = moved;
	movedFirst.before = moved.shift;
	movedFirst.epoch = ++epoch;
	movedFirst.sequence = movedFirst.noise = 8;
	Check( sameBytes( movedMean, frame( movedFirst ) ), va( "the reference starts again when the eye moves" ) );

	// A frame that traces nothing (R17: its update was refused) draws its lights
	// whole. Held, it shows the shadows of the mean, to the byte, and the frame after it goes on as if it had not
	// been; without a mean it is the lights alone, and the frame after it a first frame.
	const std::vector<idVec4> traced16 = run( reference, 0, 15 );
	shot_t heldShot = reference;
	heldShot.held = true;
	const std::vector<idVec4> held16 = run( heldShot, 16, 16 );
	const float afterHeld = penumbraError( run( reference, 17, 17 ), softAlone, 0.0f );
	Check( sameBytes( traced16, held16 ) && afterHeld < after16 * 1.1f, va( "the reference: a frame that traces nothing keeps the "
																			"shadows of the frame before; the one after is off by %.3f (%.3f after 16)",
																			afterHeld, after16 ) );
	const std::vector<idVec4> heldFirst = run( heldShot, 0, 0 );
	const std::vector<idVec4> afterHeldFirst = run( reference, 1, 1 );
	shot_t lone = reference;
	lone.epoch = ++epoch;
	lone.sequence = lone.noise = 1;
	const std::vector<idVec4> secondAlone = frame( lone );
	if ( Check( heldFirst.size() == numTexels, va( "the held first frame is read" ) ) ) {
		int shadowed = 0;
		for ( size_t at = 0; at < numTexels; at++ ) {
			shadowed += ( idMath::Fabs( heldFirst[at].x - softAlone[at].x ) > 0.002f * Max( softAlone[at].x, 1e-5f ) ) ? 1 : 0;
		}
		Check( shadowed == 0 && sameBytes( afterHeldFirst, secondAlone ), va( "held without a mean %d pixels are not the light alone; "
																			  "the frame after it is a first frame",
																			  shadowed ) );
	}

	// NRD (r_rtDenoiser 1): SIGMA_SHADOW_TRANSLUCENCY over the same frames, from the light target's penumbrae
	if ( idD3D12Nrd::Available() ) {
		idD3D12Nrd nrd( gpu.device, gpu.library, gpu.graveyard, gpu.srvPool, bed.fixture.passes, bed.computeRoot );
		bed.rtPasses.SetNrd( &nrd );
		bed.penumbraScale = rtShadowSettings_t::PENUMBRA_SCALE;
		shot_t sigma = base;
		sigma.settings.denoiser = rtDenoiser_t::NRD;
		// measured: a first frame 0.351 (0.425 unfiltered), 16 frames 0.070 (0.057 the reference's); a quarter of the
		// penumbra (SIGMA_PENUMBRA) is a few pixels here, so SIGMA blurs little
		const float sigma1 = penumbraError( run( sigma, 0, 0 ), softAlone, 0.0f );
		const std::vector<idVec4> sigma16 = run( sigma, 1, 15 );
		const float sigmaAfter16 = penumbraError( sigma16, softAlone, 0.0f );
		Check( sigma1 < after1 * 0.9f && sigmaAfter16 < after16 * 1.4f, va( "NRD leaves one frame off by %.3f (%.3f unfiltered) and 16 by "
																			"%.3f (%.3f the reference)",
																			sigma1, after1, sigmaAfter16, after16 ) );
		// A hard shadow is a penumbra of no width, but a lit pixel has none of its own: SIGMA's first 5x5 mixes its
		// neighbours in, and the edge softens by a pixel or two. Further off it nothing changes.
		shot_t sigmaSharp = sigma;
		sigmaSharp.light = hard;
		const std::vector<idVec4> sigmaHard = run( sigmaSharp, 0, 4 );
		if ( Check( sigmaHard.size() == numTexels && unfiltered.size() == numTexels, va( "NRD's hard shadow is read" ) ) ) {
			int blurred = 0, away = 0;
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const size_t at = static_cast<size_t>( row ) * SIZE + column;
					const bool differs = idMath::Fabs( sigmaHard[at].x - unfiltered[at].x ) > 0.02f * Max( softAlone[at].x, 1e-5f );
					const float depth = bed_t::DepthIn( column - 31.5f, row - 31.5f, hard.origin, BOTH );
					blurred += differs ? 1 : 0;
					away += ( differs && idMath::Fabs( depth ) > 2.5f ) ? 1 : 0;
				}
			}
			Check( away == 0 && blurred < 160, va( "NRD softens a hard shadow in %d pixels, %d of them over 2.5 pixels off its edges", blurred, away ) );
		}
		// the same bytes for another epoch; a held frame shows NRD's last output; a screenshot leaves the history
		const std::vector<idVec4> again16 = run( sigma, 0, 15 );
		shot_t sigmaHeld = sigma;
		sigmaHeld.held = true;
		const std::vector<idVec4> heldSigma = run( sigmaHeld, 16, 16 );
		const std::vector<idVec4> stored17 = run( sigma, 0, 17 );
		static_cast<void>( run( sigma, 0, 16 ) );
		shot_t sigmaShot = sigma;
		sigmaShot.store = false;
		static_cast<void>( run( sigmaShot, 17, 17 ) );
		const std::vector<idVec4> after17 = run( sigma, 17, 17 );
		Check( sameBytes( sigma16, again16 ) && sameBytes( again16, heldSigma ) && sameBytes( stored17, after17 ), va( "through NRD another "
																													   "epoch gives the same bytes %s, a held frame %s, a screenshot leaves the history %s",
																													   sameBytes( sigma16, again16 ) ? "yes" : "no", sameBytes( again16, heldSigma ) ? "yes" : "no", sameBytes( stored17, after17 ) ? "yes" : "no" ) );
		// a level load keeps the instances (Restart): their first frames are those of new ones
		nrd.Restart();
		Check( sameBytes( sigma16, run( sigma, 0, 15 ) ), va( "after a level load NRD gives the bytes of new instances" ) );
		bed.penumbraScale = 0.0f;
		bed.fixture.recorder.EndPass();
		gpu.WaitIdle();
		nrd.Drop();
		bed.rtPasses.SetNrd( nullptr );
	}

	bed.fixture.recorder.SetHdr( false, 1.0f );
	bed.fixture.recorder.EndPass();
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// A float copy of the HDR scene keeps its values; an LDR copy of the output into the same texture is UNORM as
// before; switching between the two formats swaps the spare in and creates nothing.
void HdrCopies( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( fixture.scene.Color( true ).resource != nullptr, "the HDR scene" ) ) {
		return;
	}
	const auto value = []( int column, int row ) {
		return idVec4( static_cast<float>( column / 4 ) * 0.25f, static_cast<float>( row / 4 ) * 0.5f, 3.0f, 0.5f );
	};
	for ( int row = 0; row < SIZE; row += 4 ) {
		for ( int column = 0; column < SIZE; column += 4 ) {
			const D3D12_RECT rect = { column, row, column + 4, row + 4 };
			const idVec4 rgba = value( column, row );
			gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba.ToFloatPtr(), 1, &rect );
		}
	}
	fixture.FillColor();
	const idTestCopies::box_t box = { 8, 4, 24, 20 };
	const textureHandle_t texture = gpu.textures.Create( Opts( FMT_RGBA8, box.width, box.height, 1 ), textureRole_t::COLOR_COPY, POINT_CLAMP,
		"test hdr copies" );
	d3d12Texture_t & made = gpu.textures.Get( texture );
	gpu.textures.ResetFrameCounters();

	fixture.copies.Color( texture, box.x, box.y, box.width, box.height, true );
	Check( made.surface.Linear() && made.surface.resource->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT,
		"a copy of the HDR scene: an RGBA16F surface, marked linear" );
	const std::vector<uint64> raw = ReadTexels<uint64>( gpu, *made.surface.resource.Get(), made.surface.state );
	int wrong = 0;
	for ( int row = 0; row < box.height && !raw.empty(); row++ ) {
		for ( int column = 0; column < box.width; column++ ) {
			wrong += HalfTexel( raw[static_cast<size_t>( row ) * box.width + column] ).Compare( value( box.x + column, box.y + row ) ) ? 0 : 1;
		}
	}
	Check( !raw.empty() && wrong == 0, va( "%d texels unlike the HDR scene", wrong ) );

	// the gamma composite over the box's left half: there the copy is the decoded scene, the scene elsewhere
	const D3D12_RECT encoded = { 0, 0, box.x + box.width / 2, SIZE };
	fixture.Bind();
	fixture.copies.Color( texture, box.x, box.y, box.width, box.height, true, encoded );
	const std::vector<uint64> decoded = ReadTexels<uint64>( gpu, *made.surface.resource.Get(), made.surface.state );
	wrong = 0;
	for ( int row = 0; row < box.height && !decoded.empty(); row++ ) {
		for ( int column = 0; column < box.width; column++ ) {
			idVec4 expected = value( box.x + column, box.y + row );
			if ( box.x + column < encoded.right ) {
				expected.Set( R_SRGBToLinear( expected.x ), R_SRGBToLinear( expected.y ), R_SRGBToLinear( expected.z ), expected.w );
			}
			wrong += HalfTexel( decoded[static_cast<size_t>( row ) * box.width + column] ).Compare( expected, 0.02f ) ? 0 : 1;
		}
	}
	Check( !decoded.empty() && wrong == 0, va( "%d texels unlike the decoded HDR scene", wrong ) );

	fixture.Bind();
	fixture.copies.Color( texture, box.x, box.y, box.width, box.height, false );
	Check( !made.surface.Float() && made.surface.resource->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM, "an LDR copy: the UNORM surface" );
	const std::vector<uint32> ldr = fixture.Read( *made.surface.resource.Get(), made.surface.state );
	wrong = 0;
	for ( int row = 0; row < box.height && !ldr.empty(); row++ ) {
		for ( int column = 0; column < box.width; column++ ) {
			wrong += ( ldr[static_cast<size_t>( row ) * box.width + column] != fixture.ColorAt( box.x + column, box.y + row ) ) ? 1 : 0;
		}
	}
	Check( !ldr.empty() && wrong == 0, va( "%d texels unlike the output", wrong ) );
	for ( int i = 0; i < 3; i++ ) {
		fixture.Bind();
		fixture.copies.Color( texture, box.x, box.y, box.width, box.height, ( i & 1 ) == 0 );
	}
	Check( gpu.textures.CopySurfacesThisFrame() == 1, va( "HDR, LDR and back create one surface (%d)", gpu.textures.CopySurfacesThisFrame() ) );
	gpu.WaitIdle();
	gpu.textures.Destroy( texture );
	CheckNoLayerErrors( gpu );
}

// The CPU's reference of internal/combineLut.hlsl, in double.
[[nodiscard]] idVec3 AgxRef( const idVec3 & input, bool punchy ) {
	constexpr double INSET[3][3] = { { 0.842479062253094, 0.0423282422610123, 0.0423756549057051 },
		{ 0.0784335999999992, 0.878468636469772, 0.0784336 }, { 0.0792237451477643, 0.0791661274605434, 0.879142973793104 } };
	constexpr double OUTSET[3][3] = { { 1.19687900512017, -0.0528968517574562, -0.0529716355144438 },
		{ -0.0980208811401368, 1.15190312990417, -0.0980434501171241 }, { -0.0990297440797205, -0.0989611768448433, 1.15107367264116 } };
	constexpr double MIN_EV = -12.47393;
	constexpr double MAX_EV = 4.026069;
	double c[3];
	for ( int j = 0; j < 3; j++ ) {
		c[j] = 0.0;
		for ( int i = 0; i < 3; i++ ) {
			c[j] += Max( static_cast<double>( input[i] ), 1e-10 ) * INSET[i][j];
		}
		const double x = ( std::clamp( std::log2( c[j] ), MIN_EV, MAX_EV ) - MIN_EV ) / ( MAX_EV - MIN_EV );
		const double x2 = x * x;
		const double x4 = x2 * x2;
		c[j] = 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
	}
	if ( punchy ) {
		const double luma = c[0] * 0.2126 + c[1] * 0.7152 + c[2] * 0.0722;
		for ( double & v : c ) {
			v = luma + 1.4 * ( std::pow( Max( v, 0.0 ), 1.35 ) - luma );
		}
	}
	idVec3 out;
	for ( int j = 0; j < 3; j++ ) {
		out[j] = static_cast<float>( c[0] * OUTSET[0][j] + c[1] * OUTSET[1][j] + c[2] * OUTSET[2][j] );
	}
	return out;
}

[[nodiscard]] idVec3 FilmicRef( const idVec3 & input ) {
	constexpr double TO_AP1[3][3] = { { 0.613097, 0.339523, 0.047379 }, { 0.070194, 0.916354, 0.013452 }, { 0.020616, 0.109570, 0.869815 } };
	constexpr double FROM_AP1[3][3] = { { 1.704859, -0.621715, -0.083299 }, { -0.130078, 1.140734, -0.010560 }, { -0.023964, -0.128975, 1.153013 } };
	constexpr double LUMA[3] = { 0.2722287168, 0.6740817658, 0.0536895174 };
	constexpr double SLOPE = 0.88, TOE = 0.55, SHOULDER = 0.26, BLACK = 0.0, WHITE = 0.04;
	double c[3];
	for ( int i = 0; i < 3; i++ ) {
		c[i] = Max( 0.0, TO_AP1[i][0] * input[0] + TO_AP1[i][1] * input[1] + TO_AP1[i][2] * input[2] );
	}
	double luma = c[0] * LUMA[0] + c[1] * LUMA[1] + c[2] * LUMA[2];
	for ( double & v : c ) {
		v = luma + 0.96 * ( v - luma );
	}
	const double toeScale = 1.0 + BLACK - TOE;
	const double shoulderScale = 1.0 + WHITE - SHOULDER;
	const double bt = ( 0.18 + BLACK ) / toeScale - 1.0;
	const double toeMatch = std::log10( 0.18 ) - 0.5 * std::log( ( 1.0 + bt ) / ( 1.0 - bt ) ) * ( toeScale / SLOPE );
	const double straightMatch = ( 1.0 - TOE ) / SLOPE - toeMatch;
	const double shoulderMatch = SHOULDER / SLOPE - straightMatch;
	for ( double & v : c ) {
		const double logColor = std::log10( Max( v, 1e-10 ) );
		const double straight = SLOPE * ( logColor + straightMatch );
		double toe = -BLACK + ( 2.0 * toeScale ) / ( 1.0 + std::exp( ( -2.0 * SLOPE / toeScale ) * ( logColor - toeMatch ) ) );
		double shoulder = ( 1.0 + WHITE ) - ( 2.0 * shoulderScale ) / ( 1.0 + std::exp( ( 2.0 * SLOPE / shoulderScale ) * ( logColor - shoulderMatch ) ) );
		toe = ( logColor < toeMatch ) ? toe : straight;
		shoulder = ( logColor > shoulderMatch ) ? shoulder : straight;
		double t = std::clamp( ( logColor - toeMatch ) / ( shoulderMatch - toeMatch ), 0.0, 1.0 );
		t = ( shoulderMatch < toeMatch ) ? 1.0 - t : t;
		t = ( 3.0 - 2.0 * t ) * t * t;
		v = toe + ( shoulder - toe ) * t;
	}
	luma = c[0] * LUMA[0] + c[1] * LUMA[1] + c[2] * LUMA[2];
	for ( double & v : c ) {
		v = Max( 0.0, luma + 0.93 * ( v - luma ) );
	}
	idVec3 out;
	for ( int i = 0; i < 3; i++ ) {
		out[i] = static_cast<float>( Max( 0.0, FROM_AP1[i][0] * c[0] + FROM_AP1[i][1] * c[1] + FROM_AP1[i][2] * c[2] ) );
	}
	return out;
}

[[nodiscard]] int ToByte( double encoded ) {
	return static_cast<int>( std::floor( std::clamp( encoded, 0.0, 1.0 ) * 255.0 + 0.5 ) );
}

/*
	The HDR resolve on a test scene of 8 x 8 blocks, each one colour, through the Combine LUT and the tonemap
	into the output:

	  clamp, neutral    the sRGB encoding of the clamped colour within 1 of 255, also between LUT texels
	  AgX, filmic       the CPU's curves within 1 of 255 for colours on LUT texels
	  the viewport      the pixels outside it keep the output's clear
	  the LUT           built once for the same parms, again when they change
*/
void CombineLut( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int BLOCK = 8;
	constexpr int BLOCKS = SIZE / BLOCK;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource, "the compute root signature and the HDR scene" ) ) {
		return;
	}
	const auto onTexel = []( int i ) { return d3d12Lut::Value( static_cast<float>( i ) / 31.0f ); };
	// grey and coloured; the first half lies on LUT texels in every channel
	std::array<idVec3, BLOCKS * BLOCKS> colors;
	for ( int i = 0; i < BLOCKS * BLOCKS; i++ ) {
		if ( i < 32 ) {
			colors[i] = ( i < 16 ) ? idVec3( onTexel( i * 2 ), onTexel( i * 2 ), onTexel( i * 2 ) )
								   : idVec3( onTexel( ( i * 7 ) % 32 ), onTexel( ( i * 13 ) % 32 ), onTexel( ( i * 3 ) % 32 ) );
		} else {
			const float v = 0.0005f * std::pow( 1.25f, static_cast<float>( i - 32 ) ); // 0.0005 to 600, between texels
			colors[i] = idVec3( v, v * 0.6f, v * 1.3f );
		}
	}
	const auto colorAt = [&]( int column, int row ) -> const idVec3 & { return colors[( row / BLOCK ) * BLOCKS + column / BLOCK]; };
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	const auto fill = [&]() {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		for ( int row = 0; row < SIZE; row += BLOCK ) {
			for ( int column = 0; column < SIZE; column += BLOCK ) {
				const D3D12_RECT rect = { column, row, column + BLOCK, row + BLOCK };
				const idVec3 & c = colorAt( column, row );
				const float rgba[4] = { c.x, c.y, c.z, 1.0f };
				gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, 1, &rect );
			}
		}
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
	};
	const auto run = [&]( const postProcessSettings_t & settings, const renderRect_t & viewport ) {
		fill();
		hdr.Resolve( graph, fixture.scene, settings, viewport, 1.0f, hdrExposureStep_t(), nullptr, nullptr, nullptr );
		idD3D12SceneTarget::surface_t & resolved = fixture.scene.Color();
		return fixture.Read( *resolved.resource.Get(), resolved.state );
	};
	const auto compare = [&]( const std::vector<uint32> & texels, const char * what, int blocks, auto expected ) {
		int worst = 0;
		int worstBlock = -1;
		for ( int row = 0; row < SIZE && !texels.empty(); row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const int block = ( row / BLOCK ) * BLOCKS + column / BLOCK;
				if ( block >= blocks ) {
					continue;
				}
				const idVec3 want = expected( colorAt( column, row ) );
				const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column];
				for ( int c = 0; c < 3; c++ ) {
					const int difference = std::abs( static_cast<int>( ( texel >> ( c * 8 ) ) & 0xFF ) - ToByte( want[c] ) );
					if ( difference > worst ) {
						worst = difference;
						worstBlock = block;
					}
				}
			}
		}
		Check( !texels.empty() && worst <= 1, va( "%s: %d of 255 from the CPU's (block %d)", what, worst, worstBlock ) );
	};
	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	postProcessSettings_t settings;
	settings.autoExposure = false;
	settings.bloomQuality = 0;
	settings.localExposure = false;
	settings.agxLook = 0;
	settings.dither = false;
	settings.tonemapper = hdrTonemapper_t::CLAMP;
	compare( run( settings, whole ), "clamp", BLOCKS * BLOCKS, []( const idVec3 & c ) {
		return idVec3( static_cast<float>( SrgbEncodeRef( std::clamp( c.x, 0.0f, 1.0f ) ) ), static_cast<float>( SrgbEncodeRef( std::clamp( c.y, 0.0f, 1.0f ) ) ),
			static_cast<float>( SrgbEncodeRef( std::clamp( c.z, 0.0f, 1.0f ) ) ) );
	} );
	static_cast<void>( run( settings, whole ) );
	Check( hdr.LutBuilds() == 1, va( "the same parms build the LUT once (%d)", hdr.LutBuilds() ) );
	settings.tonemapper = hdrTonemapper_t::AGX;
	compare( run( settings, whole ), "AgX", 32, []( const idVec3 & c ) { return AgxRef( c * d3d12Lut::CurveScale( hdrTonemapper_t::AGX, 0 ), false ); } );
	settings.agxLook = 1;
	compare( run( settings, whole ), "AgX punchy", 32, []( const idVec3 & c ) { return AgxRef( c * d3d12Lut::CurveScale( hdrTonemapper_t::AGX, 1 ), true ); } );
	settings.agxLook = 0;
	settings.tonemapper = hdrTonemapper_t::FILMIC;
	compare( run( settings, whole ), "filmic", 32, []( const idVec3 & c ) {
		const idVec3 toned = FilmicRef( c * d3d12Lut::CurveScale( hdrTonemapper_t::FILMIC, 0 ) );
		return idVec3( static_cast<float>( SrgbEncodeRef( std::clamp( toned.x, 0.0f, 1.0f ) ) ), static_cast<float>( SrgbEncodeRef( std::clamp( toned.y, 0.0f, 1.0f ) ) ),
			static_cast<float>( SrgbEncodeRef( std::clamp( toned.z, 0.0f, 1.0f ) ) ) );
	} );
	Check( hdr.LutBuilds() == 4, va( "each new curve builds the LUT again (%d)", hdr.LutBuilds() ) );
	settings.tonemapper = hdrTonemapper_t::ACES2;
	const aces2Tables_t aces = Aces2_BuildTables( aces2Parms_t() );
	compare( run( settings, whole ), "ACES 2.0", 32, [&aces]( const idVec3 & c ) {
		const idVec3 scaled = c * d3d12Lut::CurveScale( hdrTonemapper_t::ACES2, 0 );
		float toned[3];
		Aces2_OutputTransform( aces, scaled.ToFloatPtr(), toned );
		return idVec3( static_cast<float>( SrgbEncodeRef( std::clamp( toned[0], 0.0f, 1.0f ) ) ), static_cast<float>( SrgbEncodeRef( std::clamp( toned[1], 0.0f, 1.0f ) ) ),
			static_cast<float>( SrgbEncodeRef( std::clamp( toned[2], 0.0f, 1.0f ) ) ) );
	} );

	settings.tonemapper = hdrTonemapper_t::CLAMP;
	const renderRect_t inner = { 16, 8, 24, 40 };
	const std::vector<uint32> part = run( settings, inner );
	int outside = 0;
	for ( int row = 0; row < SIZE && !part.empty(); row++ ) {
		for ( int column = 0; column < SIZE; column++ ) {
			const bool inside = column >= inner.x && column < inner.x + inner.width && row >= inner.y && row < inner.y + inner.height;
			outside += ( !inside && part[static_cast<size_t>( row ) * SIZE + column] != 0xFF808080u ) ? 1 : 0;
		}
	}
	Check( !part.empty() && outside == 0, va( "%d pixels outside the viewport were written", outside ) );

	settings.dither = true;
	const std::vector<uint32> dithered = run( settings, whole );
	const std::vector<uint32> again = run( settings, whole );
	settings.dither = false;
	const std::vector<uint32> plain = run( settings, whole );
	int worst = 0;
	for ( size_t i = 0; i < plain.size() && i < dithered.size(); i++ ) {
		for ( int c = 0; c < 3; c++ ) {
			worst = Max( worst, std::abs( static_cast<int>( ( dithered[i] >> ( c * 8 ) ) & 0xFF ) - static_cast<int>( ( plain[i] >> ( c * 8 ) ) & 0xFF ) ) );
		}
	}
	Check( !dithered.empty() && dithered == again && worst <= 1, va( "the dither repeats and moves a byte by at most 1 (%d)", worst ) );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The Combine LUT for an HDR display, into the float output: each curve is the SDR one up to its pivot and rises
// past white from there, never past the peak; the clamp is the CPU's to the half.
void CombineLutHdr( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int GREYS = 32;
	constexpr int WIDTH = SIZE / GREYS;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.scene.Create( SIZE, SIZE, true );
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource && fixture.scene.OutputFloat(), "the HDR scene and a float output" ) ) {
		return;
	}
	// a grey per LUT texel, in columns
	const auto grey = []( int i ) { return d3d12Lut::Value( static_cast<float>( i ) / 31.0f ); };
	using half4_t = std::array<uint16, 4>;
	const auto run = [&]( const postProcessSettings_t & settings ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		for ( int i = 0; i < GREYS; i++ ) {
			const D3D12_RECT rect = { i * WIDTH, 0, ( i + 1 ) * WIDTH, SIZE };
			const float rgba[4] = { grey( i ), grey( i ), grey( i ), 1.0f };
			gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, 1, &rect );
		}
		hdr.Resolve( graph, fixture.scene, settings, { 0, 0, SIZE, SIZE }, 1.0f, hdrExposureStep_t(), nullptr, nullptr, nullptr );
		idD3D12SceneTarget::surface_t & resolved = fixture.scene.Color();
		const std::vector<half4_t> texels = ReadTexels<half4_t>( gpu, *resolved.resource.Get(), resolved.state );
		std::array<float, GREYS> shown = {};
		for ( int i = 0; i < GREYS && texels.size() == static_cast<size_t>( SIZE ) * SIZE; i++ ) {
			shown[i] = HalfToFloat( texels[static_cast<size_t>( SIZE / 2 ) * SIZE + i * WIDTH][1] );
		}
		return shown;
	};
	postProcessSettings_t sdr;
	sdr.autoExposure = false;
	sdr.bloomQuality = 0;
	sdr.localExposure = false;
	sdr.dither = false;
	postProcessSettings_t wide = sdr;
	wide.output.hdr = true;
	wide.output.peakNits = 1000.0f;
	wide.output.sceneWhiteNits = 200.0f;
	wide.output.uiWhiteNits = 200.0f;
	const float white = wide.output.peakNits / wide.output.sceneWhiteNits;
	const float top = R_LinearToSRGB( white );

	const struct {
		const char * name;
		hdrTonemapper_t tonemapper;
		float pivot; // of the curve's input, combineLut.hlsl
	} CURVES[] = { { "clamp", hdrTonemapper_t::CLAMP, 1.0f }, { "AgX", hdrTonemapper_t::AGX, 0.2074f }, { "filmic", hdrTonemapper_t::FILMIC, 0.4372f } };
	for ( const auto & curve : CURVES ) {
		sdr.tonemapper = wide.tonemapper = curve.tonemapper;
		const std::array<float, GREYS> low = run( sdr );
		const std::array<float, GREYS> high = run( wide );
		const float scale = d3d12Lut::CurveScale( curve.tonemapper, 0 );
		float below = 0.0f;
		int falls = 0;
		int over = 0;
		for ( int i = 0; i < GREYS; i++ ) {
			if ( grey( i ) * scale <= curve.pivot * 0.999f ) {
				below = Max( below, idMath::Fabs( high[i] - low[i] ) );
			}
			falls += ( i > 0 && high[i] < high[i - 1] - 1e-4f ) ? 1 : 0;
			over += ( high[i] > top * 1.001f ) ? 1 : 0;
		}
		Check( below < 0.002f, va( "%s: up to its pivot the curve is the SDR one (%.4f apart)", curve.name, below ) );
		Check( falls == 0 && over == 0, va( "%s: %d greys fall, %d are above the peak's %.3f", curve.name, falls, over, top ) );
		Check( low[GREYS - 1] <= 1.0f && high[GREYS - 1] > 1.6f, va( "%s: the brightest grey is %.3f for SDR and %.3f for HDR", curve.name, low[GREYS - 1], high[GREYS - 1] ) );
		if ( curve.tonemapper == hdrTonemapper_t::CLAMP ) {
			// linear to the knee halfway between white and the peak, an exponential roll-off above
			const float knee = 0.5f * ( 1.0f + white );
			float worst = 0.0f;
			for ( int i = 0; i < GREYS; i++ ) {
				const float c = grey( i );
				const float display = ( c <= knee ) ? c : knee + ( white - knee ) * ( 1.0f - idMath::Exp( ( knee - c ) / ( white - knee ) ) );
				worst = Max( worst, idMath::Fabs( high[i] - R_LinearToSRGB( display ) ) );
			}
			Check( worst < 0.006f, va( "clamp: %.4f from the CPU's roll-off", worst ) ); // a half holds 0.002 there
		}
	}
	// the scene's white at twice the UI's: every value doubles before it is encoded
	wide.tonemapper = hdrTonemapper_t::CLAMP;
	wide.output.sceneWhiteNits = 400.0f;
	wide.output.peakNits = 2000.0f;
	const std::array<float, GREYS> doubled = run( wide );
	Check( idMath::Fabs( doubled[17] - R_LinearToSRGB( 2.0f ) ) < 0.003f, va( "scene white 1.0 at twice the UI's white is %.3f, 2.0 encoded", doubled[17] ) );
	// ACES 2.0: the transform of 2000 nits with white at 400 is the one of 500 nits, twice as bright
	wide.tonemapper = hdrTonemapper_t::ACES2;
	const std::array<float, GREYS> aces = run( wide );
	const aces2Tables_t tables = Aces2_BuildTables( { 500.0f, aces2Gamut_t::REC709 } );
	float worst = 0.0f;
	for ( int i = 0; i < GREYS; i++ ) {
		const float c = grey( i ) * d3d12Lut::CurveScale( hdrTonemapper_t::ACES2, 0 );
		const float in[3] = { c, c, c };
		float toned[3];
		Aces2_OutputTransform( tables, in, toned );
		worst = Max( worst, idMath::Fabs( aces[i] - R_LinearToSRGB( Min( toned[1], 5.0f ) * 2.0f ) ) );
	}
	Check( worst < 0.01f && aces[GREYS - 1] > R_LinearToSRGB( 8.0f ), va( "ACES 2.0: %.4f from the CPU's, the brightest grey %.3f", worst, aces[GREYS - 1] ) );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The gamma composite's conversion: inside the rectangle the sRGB encoding (above 1 too), outside nothing, and
// back to the values the scene had.
void HdrEncode( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int BLOCK = 8;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
	if ( !Check( scene.resource != nullptr, "the HDR scene" ) ) {
		return;
	}
	const auto value = []( int column, int row ) {
		const float bx = static_cast<float>( column / BLOCK );
		const float by = static_cast<float>( row / BLOCK );
		return idVec4( bx / 1024.0f, by * 0.25f, 0.25f + bx * by * 0.5f, 0.25f ); // exact in fp16: the toe, 0..1.75, to 24.75
	};
	gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
	gpu.barriers.Flush();
	for ( int row = 0; row < SIZE; row += BLOCK ) {
		for ( int column = 0; column < SIZE; column += BLOCK ) {
			const D3D12_RECT rect = { column, row, column + BLOCK, row + BLOCK };
			gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), value( column, row ).ToFloatPtr(), 1, &rect );
		}
	}
	const renderRect_t inner = { 16, 8, 32, 40 };
	const auto read = [&]() {
		idD3D12SceneTarget::surface_t & hdrColor = fixture.scene.Color( true );
		std::vector<idVec4> texels;
		for ( uint64 texel : ReadTexels<uint64>( gpu, *hdrColor.resource.Get(), hdrColor.state ) ) {
			texels.push_back( HalfTexel( texel ) );
		}
		fixture.Bind();
		return texels;
	};
	const auto check = [&]( const std::vector<idVec4> & texels, bool encoded, const char * what ) {
		float worst = 0.0f;
		int worstAt = -1;
		int outside = 0;
		for ( int row = 0; row < SIZE && !texels.empty(); row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const bool inside = column >= inner.x && column < inner.x + inner.width && row >= inner.y && row < inner.y + inner.height;
				const auto convert = [inside, encoded]( idVec4 v ) {
					if ( inside && encoded ) {
						v.Set( R_LinearToSRGB( v.x ), R_LinearToSRGB( v.y ), R_LinearToSRGB( v.z ), v.w );
					}
					return v;
				};
				const idVec4 want = convert( value( column, row ) );
				const idVec4 & got = texels[static_cast<size_t>( row ) * SIZE + column];
				for ( int c = 0; c < 4; c++ ) {
					// in the encoded space, where one fp16 step of the encoding is what the round trip may lose
					const float gotEncoded = ( c < 3 && !encoded ) ? R_LinearToSRGB( got[c] ) : got[c];
					const float wantEncoded = ( c < 3 && !encoded ) ? R_LinearToSRGB( want[c] ) : want[c];
					const float error = idMath::Fabs( gotEncoded - wantEncoded ) / Max( 1.0f, idMath::Fabs( wantEncoded ) );
					worstAt = ( error > worst ) ? row * SIZE * 4 + column * 4 + c : worstAt;
					worst = Max( worst, error );
					outside += ( !inside && error > 0.0f ) ? 1 : 0;
				}
			}
		}
		Check( !texels.empty() && worst < 2e-3f && outside == 0, va( "%s: worst %g (row %d, column %d, channel %d), %d changed outside", what, worst, worstAt / ( SIZE * 4 ), ( worstAt / 4 ) % SIZE, worstAt % 4, outside ) );
	};
	// as idD3D12Context::SetHdrSceneGamma does
	const auto encode = [&]( bool toGamma ) {
		if ( Check( hdr.Encode( graph, fixture.scene, toGamma, inner, nullptr ), va( "Encode drew" ) ) ) {
			gpu.barriers.Flush();
			fixture.scene.SwapHdr();
		}
	};
	encode( true );
	check( read(), true, "encoded" );
	encode( false );
	check( read(), false, "decoded again" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The mean EV100 of counts between low and high of their weight, as internal/exposureAdapt.hlsl takes it, for a
// histogram from EV100 -8 to 8.
[[nodiscard]] double ExposureMeanRef( const std::array<double, d3d12Exposure::BINS> & counts, double low, double high ) {
	double total = 0.0;
	for ( const double count : counts ) {
		total += count;
	}
	double below = 0.0;
	double sum = 0.0;
	double weight = 0.0;
	for ( uint32 bin = 0; bin < d3d12Exposure::BINS; bin++ ) {
		const double inside = Max( 0.0, Min( below + counts[bin], total * high ) - Max( below, total * low ) );
		sum += inside * ( -8.0 + ( bin + 0.5 ) * 0.25 );
		weight += inside;
		below += counts[bin];
	}
	return sum / weight;
}

/*
	The eye adaptation on a scene of 8 x 8 blocks, each a grey at the centre of a histogram bin (EV100 -8 to 8, a
	quarter EV a bin), drawn with preExposure 2:

	  histogram   the read-back counts are the CPU's: 32 per 2 x 2 pixels, black and darker than the range none,
	              brighter in the last bin, only inside the viewport
	  measured    the mean between the percents within 1e-3 EV of the CPU's; with a centre-weighted mask too
	  adapted     a reset is the target (measured, clamped), a step moves by 1 - 2^( -seconds * speed ) up and down
	  exposure    auto 2^( compensation + bias - adapted ) / 1.2, manual the CPU's; the tonemap shows radiance times it
	  visualize   1 and 2 change the output, without a layer message
*/
void Exposure( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int BLOCK = 8;
	constexpr int BLOCKS = SIZE / BLOCK;
	constexpr float PRE_EXPOSURE = 2.0f;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource, "the compute root signature and the HDR scene" ) ) {
		return;
	}
	// every bin once (37 is odd), then black, darker and brighter than the range
	std::array<float, BLOCKS * BLOCKS> radiance;
	for ( int i = 0; i < BLOCKS * BLOCKS; i++ ) {
		radiance[i] = std::exp2( -8.0f + ( static_cast<float>( ( i * 37 ) % 64 ) + 0.5f ) * 0.25f - 3.0f );
	}
	radiance[5] = 0.0f;
	radiance[17] = std::exp2( -9.0f - 3.0f );
	radiance[42] = std::exp2( 10.0f - 3.0f );
	const auto radianceAt = [&]( int column, int row ) { return radiance[( row / BLOCK ) * BLOCKS + column / BLOCK]; };
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	const auto fill = [&]() {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		for ( int row = 0; row < SIZE; row += BLOCK ) {
			for ( int column = 0; column < SIZE; column += BLOCK ) {
				const D3D12_RECT rect = { column, row, column + BLOCK, row + BLOCK };
				const float c = radianceAt( column, row ) * PRE_EXPOSURE;
				const float rgba[4] = { c, c, c, 1.0f };
				gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, 1, &rect );
			}
		}
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
	};
	const auto expectedCounts = [&]( const renderRect_t & rect, float mask ) {
		std::array<double, d3d12Exposure::BINS> counts = {};
		const int blocksX = ( rect.width + 1 ) / 2;
		const int blocksY = ( rect.height + 1 ) / 2;
		for ( int y = 0; y < blocksY; y++ ) {
			for ( int x = 0; x < blocksX; x++ ) {
				const float ev = std::log2( radianceAt( rect.x + x * 2, rect.y + y * 2 ) ) + 3.0f;
				if ( !( ev >= -8.0f ) ) {
					continue;
				}
				const float dx = ( static_cast<float>( x ) + 0.5f ) / static_cast<float>( blocksX ) * 2.0f - 1.0f;
				const float dy = ( static_cast<float>( y ) + 0.5f ) / static_cast<float>( blocksY ) * 2.0f - 1.0f;
				const float weight = 1.0f + ( std::exp( -( dx * dx + dy * dy ) ) - 1.0f ) * mask;
				counts[Min( static_cast<int>( ( ev + 8.0f ) * 4.0f ), 63 )] += static_cast<double>( static_cast<uint32>( weight * 32.0f + 0.5f ) );
			}
		}
		return counts;
	};
	const auto run = [&]( const postProcessSettings_t & settings, const renderRect_t & viewport, const hdrExposureStep_t & step ) {
		fill();
		hdr.Resolve( graph, fixture.scene, settings, viewport, PRE_EXPOSURE, step, nullptr, nullptr, nullptr );
		gpu.WaitIdle();
		hdr.Poll();
		return hdr.LastExposure().value_or( d3d12ExposureReadback_t() );
	};
	const auto readOutput = [&]() {
		idD3D12SceneTarget::surface_t & resolved = fixture.scene.Color();
		return fixture.Read( *resolved.resource.Get(), resolved.state );
	};
	const auto within = []( double value, double want, double tolerance ) { return std::abs( value - want ) <= tolerance * Max( 1.0, std::abs( want ) ); };
	const auto wrongBins = []( const d3d12ExposureReadback_t & read, const std::array<double, d3d12Exposure::BINS> & counts ) {
		int wrong = 0;
		for ( uint32 bin = 0; bin < d3d12Exposure::BINS; bin++ ) {
			wrong += ( static_cast<double>( read.histogram[bin] ) != counts[bin] ) ? 1 : 0;
		}
		return wrong;
	};

	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	postProcessSettings_t base;
	base.bloomQuality = 0;
	base.dither = false;
	base.tonemapper = hdrTonemapper_t::CLAMP;
	base.meteringMask = 0.0f;
	base.localExposure = false;
	base.autoExposureBias = 0.0f;
	base.minEV100 = -8.0f;
	base.maxEV100 = 8.0f;
	base.lowPercent = 0.0f;
	base.highPercent = 1.0f;
	const hdrExposureStep_t reset;
	postProcessSettings_t settings = base;
	d3d12ExposureReadback_t read = run( settings, whole, reset );
	Check( hdr.LastExposure().has_value() && read.exposure.preExposure == PRE_EXPOSURE, "the EyeAdaptation is read back with its preExposure" );
	const std::array<double, d3d12Exposure::BINS> counts = expectedCounts( whole, 0.0f );
	Check( wrongBins( read, counts ) == 0, va( "%d bins differ from the CPU's (the last %u, want %.0f)", wrongBins( read, counts ), read.histogram[63], counts[63] ) );
	const double mean = ExposureMeanRef( counts, 0.0, 1.0 );
	Check( within( read.exposure.measuredEV100, mean, 1e-3 ), va( "measured %.4f EV100, the CPU's %.4f", read.exposure.measuredEV100, mean ) );
	const float stepped = std::nearbyint( read.exposure.measuredEV100 * d3d12Exposure::TARGET_STEPS ) / d3d12Exposure::TARGET_STEPS;
	Check( read.exposure.targetEV100 == stepped && read.exposure.adaptedEV100 == stepped, va( "a reset adapts at once to the target in steps: %.5f, want %.5f", read.exposure.adaptedEV100, stepped ) );
	const float autoExposure = std::exp2( -read.exposure.adaptedEV100 ) / 1.2f;
	Check( within( read.exposure.exposure, autoExposure, 1e-4 ), va( "exposure %g, want %g", read.exposure.exposure, autoExposure ) );
	const std::vector<uint32> plain = readOutput();
	int worst = 0;
	for ( int row = 0; row < SIZE && !plain.empty(); row++ ) {
		for ( int column = 0; column < SIZE; column++ ) {
			const double shown = SrgbEncodeRef( std::clamp( static_cast<double>( radianceAt( column, row ) * read.exposure.exposure ), 0.0, 1.0 ) );
			worst = Max( worst, std::abs( static_cast<int>( plain[static_cast<size_t>( row ) * SIZE + column] & 0xFF ) - ToByte( shown ) ) );
		}
	}
	Check( !plain.empty() && worst <= 1, va( "the tonemap shows radiance times the exposure within %d of 255", worst ) );

	// frames in flight: Poll reads the newest resolve waited for, tagged with its preExposure, never an older one after it
	const auto resolveFrame = [&]( float framePreExposure ) {
		fill();
		hdr.Resolve( graph, fixture.scene, settings, whole, framePreExposure, reset, nullptr, nullptr, nullptr );
		return gpu.SubmitChunk();
	};
	const auto polled = [&]() {
		hdr.Poll();
		return hdr.LastExposure() ? hdr.LastExposure()->exposure.preExposure : 0.0f;
	};
	const uint64 firstFrame = resolveFrame( 1.0f );
	const uint64 secondFrame = resolveFrame( 3.0f );
	gpu.WaitFor( firstFrame );
	const float firstRead = polled();
	gpu.WaitFor( secondFrame );
	const float secondRead = polled();
	resolveFrame( 4.0f );
	gpu.WaitFor( resolveFrame( 5.0f ) );
	const float newestRead = polled();
	const float againRead = polled();
	Check( firstRead == 1.0f && secondRead == 3.0f && newestRead == 5.0f && againRead == 5.0f, va( "the readback ring gives %g %g %g %g, want 1 3 5 5", firstRead, secondRead, newestRead, againRead ) );

	settings.lowPercent = 0.25f;
	settings.highPercent = 0.75f;
	read = run( settings, whole, reset );
	const double middle = ExposureMeanRef( counts, 0.25, 0.75 );
	Check( within( read.exposure.measuredEV100, middle, 1e-3 ), va( "between 25 and 75 %%: %.4f EV100, the CPU's %.4f", read.exposure.measuredEV100, middle ) );
	settings.maxEV100 = read.exposure.measuredEV100 - 1.0f;
	read = run( settings, whole, reset );
	Check( read.exposure.targetEV100 == settings.maxEV100 && read.exposure.adaptedEV100 == settings.maxEV100, "the target stays at most maxEV100" );

	const float start = read.exposure.adaptedEV100;
	settings.minEV100 = settings.maxEV100 = start + 2.0f;
	settings.speedUp = 3.0f;
	settings.speedDown = 1.0f;
	read = run( settings, whole, { 0.25f, false } );
	const float up = start + 2.0f * ( 1.0f - std::exp2( -0.25f * 3.0f ) );
	Check( within( read.exposure.adaptedEV100, up, 1e-5 ), va( "toward a brighter target: %.5f, want %.5f", read.exposure.adaptedEV100, up ) );
	settings.minEV100 = settings.maxEV100 = start - 2.0f;
	read = run( settings, whole, { 0.25f, false } );
	const float down = up + ( start - 2.0f - up ) * ( 1.0f - std::exp2( -0.25f ) );
	Check( within( read.exposure.adaptedEV100, down, 1e-5 ), va( "toward a darker target: %.5f, want %.5f", read.exposure.adaptedEV100, down ) );
	read = run( settings, whole, { 0.0f, false } );
	Check( read.exposure.adaptedEV100 == down, "no time, no step" );
	settings.exposureCompensation = 1.0f;
	settings.autoExposureBias = -0.5f;
	read = run( settings, whole, reset );
	const float biased = std::exp2( 0.5f - read.exposure.adaptedEV100 ) / 1.2f;
	Check( read.exposure.adaptedEV100 == start - 2.0f && within( read.exposure.exposure, biased, 1e-4 ), "the compensation and the bias add to the auto exposure" );
	settings.autoExposure = false;
	settings.exposureCompensation = 1.5f;
	read = run( settings, whole, reset );
	Check( read.exposure.exposure == R_ManualExposure( settings ), "manual: the CPU's exposure" );

	settings = base;
	settings.meteringMask = 1.0f;
	read = run( settings, whole, reset );
	const double masked = ExposureMeanRef( expectedCounts( whole, 1.0f ), 0.0, 1.0 );
	Check( within( read.exposure.measuredEV100, masked, 0.01 ), va( "a centre-weighted mask: %.4f EV100, the CPU's %.4f (%.4f without)", read.exposure.measuredEV100, masked, mean ) );
	settings.meteringMask = 0.0f;
	const renderRect_t inner = { 16, 8, 32, 40 };
	read = run( settings, inner, reset );
	Check( wrongBins( read, expectedCounts( inner, 0.0f ) ) == 0, va( "only the viewport counts" ) );

	settings.visualize = 1;
	static_cast<void>( run( settings, whole, reset ) );
	const std::vector<uint32> overlay = readOutput();
	settings.visualize = 2;
	static_cast<void>( run( settings, whole, reset ) );
	const std::vector<uint32> falseColor = readOutput();
	Check( !overlay.empty() && overlay != plain && !falseColor.empty() && falseColor != plain, "visualize 1 and 2 draw" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// The 13-tap downsample of internal/bloomDownsample.hlsl without the Karis weights: ( w + 1 ) / 2 x ( h + 1 ) / 2
// texels from the w x h rect at x0, y0 of source (stride texels a row), the taps clamped to the rect's texel centres.
[[nodiscard]] std::vector<double> BloomDownsampleRef( const std::vector<double> & source, int stride, int x0, int y0, int w, int h ) {
	const auto tap = [&]( double x, double y ) {
		x = std::clamp( x, x0 + 0.5, x0 + w - 0.5 ) - 0.5;
		y = std::clamp( y, y0 + 0.5, y0 + h - 0.5 ) - 0.5;
		const int i = static_cast<int>( std::floor( x ) );
		const int j = static_cast<int>( std::floor( y ) );
		const double a = x - i;
		const double b = y - j;
		const auto at = [&]( int u, int v ) { return source[static_cast<size_t>( Min( v, y0 + h - 1 ) ) * stride + Min( u, x0 + w - 1 )]; };
		return ( at( i, j ) * ( 1.0 - a ) + at( i + 1, j ) * a ) * ( 1.0 - b ) + ( at( i, j + 1 ) * ( 1.0 - a ) + at( i + 1, j + 1 ) * a ) * b;
	};
	const int width = ( w + 1 ) / 2;
	const int height = ( h + 1 ) / 2;
	std::vector<double> target( static_cast<size_t>( width ) * height );
	for ( int v = 0; v < height; v++ ) {
		for ( int u = 0; u < width; u++ ) {
			const double x = x0 + ( u + 0.5 ) * 2.0;
			const double y = y0 + ( v + 0.5 ) * 2.0;
			const double corners = tap( x - 2, y - 2 ) + tap( x + 2, y - 2 ) + tap( x - 2, y + 2 ) + tap( x + 2, y + 2 );
			const double edges = tap( x, y - 2 ) + tap( x - 2, y ) + tap( x + 2, y ) + tap( x, y + 2 );
			const double inner = tap( x - 1, y - 1 ) + tap( x + 1, y - 1 ) + tap( x - 1, y + 1 ) + tap( x + 1, y + 1 );
			target[static_cast<size_t>( v ) * width + u] = tap( x, y ) * 0.125 + corners * 0.03125 + edges * 0.0625 + inner * 0.125;
		}
	}
	return target;
}

/*
	The bloom on a 64 x 64 scene (levels 32 x 32 down to 1 x 1), through the clamp curve at
	exposure 4; the blocks are dim, so the first level's Karis weights stay within 0.5 % of even:

	  flat       a flat field stays as it is with the bloom at intensity 1
	  block      the bloom alone of a centred 16 x 16 block is mirror-symmetric and spreads beyond the block; with
	             three levels, which stay off the edges, it keeps the block's energy (dithered, decoded) within 2 %
	  tints      only the last level's tint: one flat value, the 1 x 1 level of BloomDownsampleRef (from 4 x 4 on
	             the taps clamped at the edges lose a centred field's mean); only the first: nearly all of it
	             within 8 pixels of the block
	  viewport   a bright scene outside the viewport does not reach the bloom inside it
	  off        quality 0 and intensity 0 give the same bytes as no bloom; visualize 3 without levels the frame
*/
void Bloom( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource, "the compute root signature and the HDR scene" ) ) {
		return;
	}
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	struct block_t {
		D3D12_RECT rect;
		float radiance;
	};
	// the scene: background, then the blocks; the output grey
	const auto run = [&]( const postProcessSettings_t & settings, const renderRect_t & viewport, float background, std::initializer_list<block_t> blocks ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float back[4] = { background, background, background, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), back, 0, nullptr );
		for ( const block_t & block : blocks ) {
			const float rgba[4] = { block.radiance, block.radiance, block.radiance, 1.0f };
			gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, 1, &block.rect );
		}
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
		hdr.Resolve( graph, fixture.scene, settings, viewport, 1.0f, hdrExposureStep_t(), nullptr, nullptr, nullptr );
		gpu.WaitIdle();
		idD3D12SceneTarget::surface_t & resolved = fixture.scene.Color();
		return fixture.Read( *resolved.resource.Get(), resolved.state );
	};
	const auto channel = []( const std::vector<uint32> & texels, int x, int y, int c ) {
		return static_cast<int>( ( texels[static_cast<size_t>( y ) * SIZE + x] >> ( c * 8 ) ) & 0xFF );
	};
	const auto energy = [&]( const std::vector<uint32> & texels, int x0, int y0, int x1, int y1 ) {
		double sum = 0.0;
		for ( int y = y0; y < y1; y++ ) {
			for ( int x = x0; x < x1; x++ ) {
				sum += SrgbDecodeRef( channel( texels, x, y, 0 ) / 255.0 );
			}
		}
		return sum;
	};

	constexpr float RADIANCE = 0.05f;
	constexpr float EXPOSURE = 4.0f;
	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	postProcessSettings_t base;
	base.autoExposure = false;
	base.exposureCompensation = 2.0f;
	base.tonemapper = hdrTonemapper_t::CLAMP;
	base.dither = false;
	base.localExposure = false;
	base.bloomIntensity = 1.0f;
	Check( d3d12Bloom::Levels( base, SIZE, SIZE ) == 6 && d3d12Bloom::Levels( base, 3, 3 ) == 2 && d3d12Bloom::Levels( base, 2, 2 ) == 1,
		"six levels for 64 x 64, as many as the mips of a small viewport" );

	postProcessSettings_t none = base;
	none.bloomQuality = 0;
	const std::vector<uint32> flatPlain = run( none, whole, RADIANCE, {} );
	const std::vector<uint32> flatBloom = run( base, whole, RADIANCE, {} );
	int worst = 0;
	for ( size_t i = 0; i < flatPlain.size() && flatPlain.size() == flatBloom.size(); i++ ) {
		for ( int c = 0; c < 3; c++ ) {
			worst = Max( worst, std::abs( static_cast<int>( ( flatPlain[i] >> ( c * 8 ) ) & 0xFF ) - static_cast<int>( ( flatBloom[i] >> ( c * 8 ) ) & 0xFF ) ) );
		}
	}
	Check( !flatBloom.empty() && worst <= 2, va( "a flat field under a full bloom moves by %d of 255", worst ) );

	const D3D12_RECT square = { 24, 24, 40, 40 };
	postProcessSettings_t alone = base;
	alone.visualize = 3;
	const std::vector<uint32> block = run( alone, whole, 0.0f, { { square, RADIANCE } } );
	int asymmetry = 0;
	for ( int y = 0; y < SIZE && !block.empty(); y++ ) {
		for ( int x = 0; x < SIZE; x++ ) {
			asymmetry = Max( asymmetry, std::abs( channel( block, x, y, 0 ) - channel( block, SIZE - 1 - x, y, 0 ) ) );
			asymmetry = Max( asymmetry, std::abs( channel( block, x, y, 0 ) - channel( block, x, SIZE - 1 - y, 0 ) ) );
		}
	}
	Check( !block.empty() && asymmetry <= 1, va( "the bloom of a centred block is symmetric within %d of 255", asymmetry ) );
	Check( !block.empty() && channel( block, 0, 0, 0 ) > 0 && channel( block, 20, 32, 0 ) > channel( block, 10, 32, 0 ), "the bloom spreads beyond the block" );
	postProcessSettings_t dithered = alone;
	dithered.dither = true;
	dithered.bloomQuality = 2;
	const std::vector<uint32> spread = run( dithered, whole, 0.0f, { { square, RADIANCE } } );
	const double blockEnergy = 16.0 * 16.0 * RADIANCE * EXPOSURE;
	const double spreadEnergy = spread.empty() ? 0.0 : energy( spread, 0, 0, SIZE, SIZE );
	Check( std::abs( spreadEnergy / blockEnergy - 1.0 ) <= 0.02, va( "the bloom keeps %.4f of the block's energy", spreadEnergy / blockEnergy ) );

	postProcessSettings_t last = alone;
	last.bloomTints.fill( vec3_zero );
	last.bloomTints[5] = idVec3( 1.0f, 1.0f, 1.0f );
	const std::vector<uint32> flat = run( last, whole, 0.0f, { { square, RADIANCE } } );
	int lowest = 255;
	int highest = 0;
	for ( int y = 0; y < SIZE && !flat.empty(); y++ ) {
		for ( int x = 0; x < SIZE; x++ ) {
			lowest = Min( lowest, channel( flat, x, y, 0 ) );
			highest = Max( highest, channel( flat, x, y, 0 ) );
		}
	}
	std::vector<double> level( static_cast<size_t>( SIZE ) * SIZE, 0.0 );
	for ( int y = square.top; y < square.bottom; y++ ) {
		for ( int x = square.left; x < square.right; x++ ) {
			level[static_cast<size_t>( y ) * SIZE + x] = RADIANCE;
		}
	}
	for ( int size = SIZE; size > 1; size /= 2 ) {
		level = BloomDownsampleRef( level, size, 0, 0, size, size );
	}
	const int smallest = ToByte( SrgbEncodeRef( level[0] * EXPOSURE ) );
	Check( !flat.empty() && highest - lowest <= 0 && std::abs( highest - smallest ) <= 1, va( "only the last level: one value %d .. %d, the CPU's %d (the mean %.5f, "
																							  "the 1 x 1 level %.5f)",
																							  lowest, highest, smallest, blockEnergy / EXPOSURE / ( SIZE * SIZE ), level[0] ) );
	postProcessSettings_t first = alone;
	first.bloomTints.fill( vec3_zero );
	first.bloomTints[0] = idVec3( 1.0f, 1.0f, 1.0f );
	first.dither = true;
	const std::vector<uint32> narrow = run( first, whole, 0.0f, { { square, RADIANCE } } );
	const double close = narrow.empty() ? 0.0 : energy( narrow, 16, 16, 48, 48 ) / Max( energy( narrow, 0, 0, SIZE, SIZE ), 1e-9 );
	Check( close >= 0.97, va( "only the first level: %.4f of the energy within 8 pixels of the block", close ) );

	const renderRect_t inner = { 16, 16, 32, 32 };
	const std::vector<uint32> confined = run( alone, inner, 4.0f, { { { 16, 16, 48, 48 }, 0.0f } } );
	int leaked = 0;
	for ( int y = inner.y; y < inner.y + inner.height && !confined.empty(); y++ ) {
		for ( int x = inner.x; x < inner.x + inner.width; x++ ) {
			leaked = Max( leaked, channel( confined, x, y, 0 ) );
		}
	}
	Check( !confined.empty() && leaked == 0, va( "the scene outside the viewport stays out of its bloom (%d)", leaked ) );

	postProcessSettings_t zero = base;
	zero.bloomIntensity = 0.0f;
	postProcessSettings_t noLevels = alone;
	noLevels.bloomQuality = 0;
	const std::vector<uint32> plain = run( none, whole, 0.0f, { { square, RADIANCE } } );
	Check( !plain.empty() && run( zero, whole, 0.0f, { { square, RADIANCE } } ) == plain && run( noLevels, whole, 0.0f, { { square, RADIANCE } } ) == plain,
		"intensity 0, and visualize 3 without levels, give the frame without bloom" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	The local exposure on a 64 x 64 scene (one tile), through the clamp curve at exposure 1:

	  step      a left half of 0.05 and a right half of 0.6, 7 bins apart, under the grid alone: each half keeps its
	            own base up to the edge, so shadows of contrast 1.5 and highlights of 0.5 give 0.18 ( L / 0.18 )^c
	  detail    2 x 2 squares of 0.1 and 0.4 under the blurred luminance alone: their log mean 0.2 is the base,
	            detail 0 makes the frame flat at it, detail 2 puts the squares at 0.05 and 0.8
	  viewport  a bright scene outside the viewport does not reach its grid or blurred luminance
	  off       all 1, or the local exposure off, give the bytes without it; visualize 4 draws only when it is on
*/
void LocalExposure( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource, "the compute root signature and the HDR scene" ) ) {
		return;
	}
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	struct fill_t {
		std::vector<D3D12_RECT> rects;
		float radiance;
	};
	const auto run = [&]( const postProcessSettings_t & settings, const renderRect_t & viewport, float background, const std::vector<fill_t> & fills ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float back[4] = { background, background, background, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), back, 0, nullptr );
		for ( const fill_t & fill : fills ) {
			const float rgba[4] = { fill.radiance, fill.radiance, fill.radiance, 1.0f };
			gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, static_cast<UINT>( fill.rects.size() ), fill.rects.data() );
		}
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
		hdr.Resolve( graph, fixture.scene, settings, viewport, 1.0f, hdrExposureStep_t(), nullptr, nullptr, nullptr );
		gpu.WaitIdle();
		idD3D12SceneTarget::surface_t & resolved = fixture.scene.Color();
		return fixture.Read( *resolved.resource.Get(), resolved.state );
	};
	// the largest channel difference from expected( x, y ) over rect; 255 for an empty read
	const auto worst = []( const std::vector<uint32> & texels, const renderRect_t & rect, const auto & expected ) {
		int most = texels.empty() ? 255 : 0;
		for ( int y = rect.y; y < rect.y + rect.height && !texels.empty(); y++ ) {
			for ( int x = rect.x; x < rect.x + rect.width; x++ ) {
				const int want = expected( x, y );
				for ( int c = 0; c < 3; c++ ) {
					most = Max( most, std::abs( static_cast<int>( ( texels[static_cast<size_t>( y ) * SIZE + x] >> ( c * 8 ) ) & 0xFF ) - want ) );
				}
			}
		}
		return most;
	};
	const auto encoded = []( double luminance ) { return ToByte( SrgbEncodeRef( luminance ) ); };
	const auto contrast = []( double luminance, double c ) { return 0.18 * std::pow( luminance / 0.18, c ); };

	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	postProcessSettings_t base;
	base.autoExposure = false;
	base.exposureCompensation = 0.0f;
	base.tonemapper = hdrTonemapper_t::CLAMP;
	base.dither = false;
	base.bloomQuality = 0;
	base.localHighlightContrast = 1.0f;
	base.localBlurredBlend = 0.0f;

	postProcessSettings_t step = base;
	step.localShadowContrast = 1.5f;
	step.localHighlightContrast = 0.5f;
	const std::vector<fill_t> halves = { { { { 0, 0, SIZE / 2, SIZE } }, 0.05f } };
	const std::vector<uint32> stepped = run( step, whole, 0.6f, halves );
	const int shadow = encoded( contrast( 0.05, 1.5 ) );
	const int highlight = encoded( contrast( 0.6, 0.5 ) );
	const int stepError = worst( stepped, whole, [&]( int x, int ) { return ( x < SIZE / 2 ) ? shadow : highlight; } );
	Check( stepError <= 1, va( "the grid keeps each half's base up to the edge (%d, %d), off by %d", shadow, highlight, stepError ) );

	postProcessSettings_t flat = base;
	flat.localBlurredBlend = 1.0f;
	flat.localDetailStrength = 0.0f;
	fill_t squares = { {}, 0.4f };
	for ( int y = 0; y < SIZE; y += 2 ) {
		for ( int x = ( y / 2 & 1 ) * 2; x < SIZE; x += 4 ) {
			squares.rects.push_back( { x, y, x + 2, y + 2 } );
		}
	}
	const std::vector<uint32> flattened = run( flat, whole, 0.1f, { squares } );
	const int flatError = worst( flattened, whole, [&]( int, int ) { return encoded( 0.2 ); } );
	Check( flatError <= 1, va( "detail 0 makes the squares the blurred base 0.2, off by %d", flatError ) );
	postProcessSettings_t sharp = flat;
	sharp.localDetailStrength = 2.0f;
	const std::vector<uint32> sharpened = run( sharp, whole, 0.1f, { squares } );
	const int sharpError = worst( sharpened, whole, [&]( int x, int y ) { return encoded( ( ( x / 2 + y / 2 ) & 1 ) ? 0.05 : 0.8 ); } );
	Check( sharpError <= 1, va( "detail 2 puts the squares at 0.05 and 0.8, off by %d", sharpError ) );

	postProcessSettings_t inside = base;
	inside.localBlurredBlend = 1.0f;
	inside.localShadowContrast = 0.5f;
	const renderRect_t inner = { 16, 16, 32, 32 };
	const std::vector<uint32> confined = run( inside, inner, 4.0f, { { { { 16, 16, 48, 48 } }, 0.05f } } );
	const int insideError = worst( confined, inner, [&]( int, int ) { return encoded( contrast( 0.05, 0.5 ) ); } );
	Check( insideError <= 1, va( "the scene outside the viewport stays out of its local exposure, off by %d", insideError ) );

	postProcessSettings_t neutral = base;
	neutral.localBlurredBlend = 0.6f;
	postProcessSettings_t none = step;
	none.localExposure = false;
	postProcessSettings_t shown = step;
	shown.visualize = 4;
	postProcessSettings_t hidden = none;
	hidden.visualize = 4;
	const std::vector<uint32> plain = run( none, whole, 0.6f, halves );
	Check( !plain.empty() && run( neutral, whole, 0.6f, halves ) == plain && run( hidden, whole, 0.6f, halves ) == plain,
		"all 1, and visualize 4 with the local exposure off, give the frame without it" );
	const std::vector<uint32> visualized = run( shown, whole, 0.6f, halves );
	Check( !visualized.empty() && visualized != plain && visualized != stepped, "visualize 4 draws the local exposure" );
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

// TAAU's thin strips against their native energy: WARP gives 0.93 and 0.85, the rows one drawn row apart differ by 0.16
// and 0.04 of it, the dimmest has 0.92; before the weight 0.009 and 0.013 (they vanished), 0.70 and 0.27. The bounds
// leave room for strips at other offsets (0.72 .. 1.05 of the energy) and the GPU's last bits.
constexpr float TAAU_STRIP_ENERGY = 0.6f;
constexpr float TAAU_STRIP_DOTS = 0.25f;
constexpr float TAAU_STRIP_WEAKEST_ROW = 0.75f;
// The native frames of the weight's block as taa.hlsl gave them before the weight, on WARP: a change of the native
// path that is meant renews it from the printed hash.
constexpr uint64 NATIVE_FRAMES_HASH = 0x6CCC3B6D7F304C25ull;

/*
	TAA (R13) on the 64 x 64 scene, read from the history its pass wrote; taaSamples 1 fixes the jitter, else
	Halton's cycle of 8. r_taaVisualize tells by the output where the history was rejected (red) or clipped (blue):

	  still        a flat colour holds to the bit every frame, an edge stays between its sides and moves little; at
	               a fixed jitter the whole frame holds to the bit
	  epoch        a new epoch reads nothing: a fresh history's frame to the bit; a continued one is not that
	  screenshot   store false leaves the history and shows the frame the next one gets
	  preExposure  twice the preExposure and twice the scene: twice the history, the same output
	  size         a smaller viewport resamples the history by its rectangle: a ramp is neither rejected nor clipped
	  encoded      the gamma composite decoded by the taps gives the bits of the decode pass
	  sky          depth 1 reprojects a turn and a move as a direction: the sky's ramp is kept, unturned it is clipped
	  motion       the G-buffer's 3 pixels right read the history 3 pixels left; none, or nothing drawn (GB3), clip
	  eyes         the second eye's frames leave the first's history
	  responsive   the stencil's mask bit: a column's step takes taaResponsive of the frame there, the current
	               weight elsewhere, to the bit as without the mask; ClearStencilBits keeps the other bits; with
	               taaResponsive 0 nothing changes; a scene before the marked draws that they made whole holds
	               the mask whole, one they left as it was holds none of it; r_taaVisualize 2 shows the mask green
	  weight       TAAU's strips of 1 and 1.5 output pixels, which most frames' samples miss, keep their native
	               energy as even lines; a flat region's weight holds the cap (1 - a) / a, a new epoch starts it at
	               the frame's coverage, a fresh history's frame and weight to the bit; natively with the weight a
	               converged history blends at a, the frames without it, to the bit; without it the native frames
	               are those of before the weight (a hash, on WARP)
*/
void Taa( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int HALF = SIZE / 2;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource && hdr.TaaReady(), "the compute root signature, the HDR scene and TAA" )
		|| !Check( fixture.scene.EnsureGBuffer(), "the G-buffer's surfaces" ) ) {
		return;
	}
	using color_t = std::function<idVec3( int column, int row )>;
	// blocks of blockWidth x blockHeight, each the colour of its first pixel, and the depth everywhere
	const auto fill = [&]( int blockWidth, int blockHeight, const color_t & color, float depth ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		idD3D12SceneTarget::surface_t & depthSurface = fixture.scene.Depth();
		gpu.barriers.Transition( *depthSurface.resource.Get(), depthSurface.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Flush();
		for ( int row = 0; row < SIZE; row += blockHeight ) {
			for ( int column = 0; column < SIZE; column += blockWidth ) {
				const D3D12_RECT rect = { column, row, column + blockWidth, row + blockHeight };
				const idVec3 c = color( column, row );
				const float rgba[4] = { c.x, c.y, c.z, 1.0f };
				gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, 1, &rect );
			}
		}
		gpu.List().ClearDepthStencilView( fixture.scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, depth, 0, 0, nullptr );
	};
	const auto columns = [&]( const color_t & color, float depth = 0.5f ) { fill( 1, SIZE, color, depth ); };
	// GB2's motion and GB3's alpha over the whole scene
	const auto gbuffer = [&]( float motionX, float drawn ) {
		const auto rtvs = fixture.scene.GBufferRtvs();
		for ( const size_t target : { size_t( 2 ), size_t( 3 ) } ) {
			idD3D12SceneTarget::surface_t & surface = fixture.scene.GBuffer( target );
			gpu.barriers.Transition( *surface.resource.Get(), surface.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		const float motion[4] = { motionX, 0.0f, 0.0f, 0.0f };
		const float albedo[4] = { 0.5f, 0.5f, 0.5f, drawn };
		gpu.List().ClearRenderTargetView( rtvs[2], motion, 0, nullptr );
		gpu.List().ClearRenderTargetView( rtvs[3], albedo, 0, nullptr );
	};
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	const auto resolve = [&]( idD3D12TaaHistory & history, const postProcessSettings_t & settings, const rtView_t & view,
							 const renderRect_t & viewport, float preExposure = 1.0f, std::optional<renderRect_t> encoded = std::nullopt, bool responsive = false,
							 bool responsiveBase = false, std::optional<renderRect_t> upscaled = std::nullopt, bool nativeWeight = false ) {
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
		const d3d12TaaInput_t input = { history, view, encoded, responsive, responsiveBase, upscaled, nativeWeight };
		hdr.Resolve( graph, fixture.scene, settings, viewport, preExposure, hdrExposureStep_t(), &input, nullptr, nullptr );
	};
	const auto read = [&]( idD3D12TaaHistory & history, int eye = 0 ) {
		const idD3D12TaaHistory::latest_t * latest = history.Latest( eye );
		std::vector<uint64> texels;
		if ( latest != nullptr ) {
			d3d12PooledResource_t & color = *latest->color.pooled;
			texels = ReadTexels<uint64>( gpu, *color.resource.Get(), color.states[0] );
		}
		fixture.Bind();
		return texels;
	};
	const auto shown = [&]() {
		std::vector<uint32> texels = fixture.Read( *output.resource.Get(), output.state );
		fixture.Bind();
		return texels;
	};
	// r_taaVisualize's tints inside rect: kept, rejected (red), clipped (blue)
	const auto tints = []( const std::vector<uint32> & texels, const renderRect_t & rect ) {
		std::array<int, 3> counts = {};
		for ( int row = rect.y; row < rect.y + rect.height && !texels.empty(); row++ ) {
			for ( int column = rect.x; column < rect.x + rect.width; column++ ) {
				const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column];
				const int r = static_cast<int>( texel & 0xFF );
				const int g = static_cast<int>( ( texel >> 8 ) & 0xFF );
				const int b = static_cast<int>( ( texel >> 16 ) & 0xFF );
				counts[( r > g + 8 ) ? 1 : ( ( b > r + 8 ) ? 2 : 0 )]++;
			}
		}
		return counts;
	};
	const auto identity = []( float rows[4][4] ) {
		for ( int row = 0; row < 4; row++ ) {
			for ( int column = 0; column < 4; column++ ) {
				rows[row][column] = ( row == column ) ? 1.0f : 0.0f;
			}
		}
	};
	const auto view = [&]( uint32 epoch, uint32 sequence, uint32 samples, int eye = 0 ) {
		rtView_t v;
		identity( v.worldToClip );
		identity( v.prevWorldToClip );
		v.taaEpoch = epoch;
		v.taaSequence = sequence;
		const std::array<float, 2> jitter = R_TaaJitter( sequence, samples );
		v.jitter[0] = jitter[0];
		v.jitter[1] = jitter[1];
		v.eye = eye;
		return v;
	};
	const auto newHistory = []() { return std::make_unique<idD3D12TaaHistory>(); };
	const auto at = []( const std::vector<uint64> & texels, int column, int row ) {
		return HalfTexel( texels[static_cast<size_t>( row ) * SIZE + column] );
	};

	postProcessSettings_t settings;
	settings.hdr = true;
	settings.antiAliasing = antiAliasing_t::TAA;
	settings.autoExposure = false;
	settings.tonemapper = hdrTonemapper_t::CLAMP;
	settings.dither = false;
	settings.bloomQuality = 0;
	settings.localExposure = false;
	postProcessSettings_t visualize = settings;
	visualize.taaVisualize = 1;
	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	const renderRect_t interior = { 5, 5, SIZE - 10, SIZE - 10 };
	const int interiorPixels = interior.width * interior.height;
	const idVec3 a( 0.25f, 0.5f, 1.0f );
	const idVec3 b( 2.0f, 1.0f, 0.125f );
	const color_t edge = [&]( int column, int ) { return ( column < HALF ) ? a : b; };
	// a grey ramp over width columns, shifted right by shift
	const auto ramp = []( int width, int shift = 0 ) {
		return color_t( [width, shift]( int column, int ) {
			const float v = 0.2f + 0.6f * ( static_cast<float>( column - shift ) + 0.5f ) / static_cast<float>( width );
			return idVec3( v, v, v );
		} );
	};

	// still, then epoch
	{
		const auto history = newHistory();
		int flatWrong = 0;
		int outside = 0;
		float moved = 0.0f;
		std::vector<uint64> before;
		for ( uint32 sequence = 0; sequence < 24; sequence++ ) {
			columns( edge );
			resolve( *history, settings, view( 1, sequence, 8 ), whole );
			const std::vector<uint64> texels = read( *history );
			if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "the history is read" ) ) {
				return;
			}
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const idVec4 c = at( texels, column, row );
					if ( column < HALF - 1 || column > HALF ) {
						flatWrong += ( c.ToVec3() != edge( column, row ) || c.w != 1.0f ) ? 1 : 0;
						continue;
					}
					for ( int i = 0; i < 3; i++ ) {
						outside += ( c[i] < Min( a[i], b[i] ) || c[i] > Max( a[i], b[i] ) ) ? 1 : 0;
						if ( sequence >= 16 ) {
							moved = Max( moved, idMath::Fabs( c[i] - at( before, column, row )[i] ) / idMath::Fabs( a[i] - b[i] ) );
						}
					}
				}
			}
			before = texels;
		}
		Check( flatWrong == 0, va( "still: %d texels of a flat colour are not it to the bit", flatWrong ) );
		Check( outside == 0, va( "still: %d channels of the edge lie outside its sides", outside ) );
		Check( moved < 0.05f, va( "still: the edge moves by %g of its step a frame after 16", moved ) );

		const auto fixed = newHistory();
		std::vector<uint64> first;
		int changed = 0;
		for ( uint32 sequence = 0; sequence < 6; sequence++ ) {
			columns( edge );
			resolve( *fixed, settings, view( 1, sequence, 1 ), whole );
			const std::vector<uint64> texels = read( *fixed );
			if ( sequence == 0 ) {
				first = texels;
			} else {
				changed += ( texels != first ) ? 1 : 0;
			}
		}
		Check( !first.empty() && changed == 0, va( "still: at a fixed jitter %d of 5 frames changed", changed ) );

		columns( edge );
		resolve( *history, settings, view( 1, 24, 8 ), whole );
		const std::vector<uint64> continued = read( *history );
		const auto alone = newHistory();
		columns( edge );
		resolve( *alone, settings, view( 1, 24, 8 ), whole );
		const std::vector<uint64> fresh = read( *alone );
		columns( edge );
		resolve( *history, settings, view( 2, 0, 8 ), whole );
		const std::vector<uint64> restarted = read( *history );
		const auto other = newHistory();
		columns( edge );
		resolve( *other, settings, view( 7, 0, 8 ), whole );
		const std::vector<uint64> first0 = read( *other );
		Check( !continued.empty() && continued != fresh, "epoch: a continued epoch blends the frames before" );
		Check( !restarted.empty() && restarted == first0, "epoch: a new epoch reads nothing, a fresh history's frame to the bit" );
	}

	// screenshot
	{
		const auto shot = newHistory();
		const auto plain = newHistory();
		for ( uint32 sequence = 0; sequence < 10; sequence++ ) {
			for ( idD3D12TaaHistory * history : { shot.get(), plain.get() } ) {
				columns( edge );
				resolve( *history, settings, view( 1, sequence, 8 ), whole );
			}
		}
		rtView_t screenshot = view( 1, 10, 8 );
		screenshot.store = false;
		columns( edge );
		resolve( *shot, settings, screenshot, whole );
		const std::vector<uint32> taken = shown();
		const idD3D12TaaHistory::latest_t * kept = shot->Latest( 0 );
		Check( kept != nullptr && kept->sequence == 9, "screenshot: store false writes nothing to the history" );
		columns( edge );
		resolve( *plain, settings, view( 1, 10, 8 ), whole );
		const std::vector<uint32> next = shown();
		columns( edge );
		resolve( *shot, settings, view( 1, 10, 8 ), whole );
		const std::vector<uint64> after = read( *shot );
		Check( !taken.empty() && taken == next, "screenshot: it shows the frame the next one gets" );
		Check( !after.empty() && after == read( *plain ), "screenshot: the frame after it is the one without it, to the bit" );
	}

	// preExposure
	{
		const auto one = newHistory();
		const auto two = newHistory();
		for ( uint32 sequence = 0; sequence < 8; sequence++ ) {
			for ( idD3D12TaaHistory * history : { one.get(), two.get() } ) {
				columns( edge );
				resolve( *history, settings, view( 1, sequence, 8 ), whole );
			}
		}
		columns( edge );
		resolve( *one, settings, view( 1, 8, 8 ), whole, 1.0f );
		const std::vector<uint64> once = read( *one );
		const std::vector<uint32> onceShown = shown();
		columns( [&]( int column, int row ) { return edge( column, row ) * 2.0f; } );
		resolve( *two, settings, view( 1, 8, 8 ), whole, 2.0f );
		const std::vector<uint64> twice = read( *two );
		const std::vector<uint32> twiceShown = shown();
		float worst = ( once.empty() || twice.size() != once.size() ) ? 1.0f : 0.0f;
		for ( size_t i = 0; i < once.size() && i < twice.size(); i++ ) {
			const idVec4 o = HalfTexel( once[i] );
			const idVec4 t = HalfTexel( twice[i] );
			for ( int c = 0; c < 3; c++ ) {
				worst = Max( worst, idMath::Fabs( t[c] - 2.0f * o[c] ) / Max( 2.0f * o[c], 1e-3f ) );
			}
		}
		int bytes = ( onceShown.empty() || onceShown.size() != twiceShown.size() ) ? 255 : 0;
		for ( size_t i = 0; i < onceShown.size() && i < twiceShown.size(); i++ ) {
			for ( int c = 0; c < 3; c++ ) {
				bytes = Max( bytes, std::abs( static_cast<int>( ( onceShown[i] >> ( c * 8 ) ) & 0xFF ) - static_cast<int>( ( twiceShown[i] >> ( c * 8 ) ) & 0xFF ) ) );
			}
		}
		Check( worst < 2e-3f, va( "preExposure: twice the preExposure gives twice the history, off by %g", worst ) );
		Check( bytes <= 1, va( "preExposure: the same output, off by %d", bytes ) );
	}

	// size
	{
		const auto history = newHistory();
		for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
			columns( ramp( SIZE ) );
			resolve( *history, settings, view( 1, sequence, 1 ), whole );
		}
		constexpr int SMALLER = 48;
		columns( ramp( SMALLER ) );
		resolve( *history, visualize, view( 1, 4, 1 ), { 0, 0, SMALLER, SMALLER } );
		const std::array<int, 3> counts = tints( shown(), { 3, 3, SMALLER - 6, SMALLER - 6 } );
		Check( counts[1] == 0 && counts[2] == 0, va( "size: a smaller viewport resamples the history, %d rejected and %d clipped", counts[1], counts[2] ) );
	}

	// TAAU: a view drawn at half the size in both axes, brought to the whole output
	{
		const renderRect_t input = { 0, 0, HALF, HALF };
		const uint32 samples = R_TaaUpscaleSamples( 8, HALF, HALF, SIZE, SIZE );
		// the input's edge on a pixel boundary: every jittered sample lies on its column's side, as a drawn edge's would
		const color_t halfEdge = [&]( int column, int ) { return ( column < HALF / 2 ) ? a : b; };
		const auto upscaled = newHistory();
		int flatWrong = 0;
		int outside = 0;
		float moved = 0.0f;
		float error = 0.0f; // of the edge's four columns from the step, in steps: the mean over the rows, summed
		std::vector<uint64> before;
		for ( uint32 sequence = 0; sequence < 3 * samples; sequence++ ) {
			columns( halfEdge );
			resolve( *upscaled, settings, view( 1, sequence, samples ), input, 1.0f, std::nullopt, false, false, whole );
			const std::vector<uint64> texels = read( *upscaled );
			if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "TAAU: the history is read" ) ) {
				return;
			}
			error = 0.0f;
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const idVec4 c = at( texels, column, row );
					const idVec3 step = ( column < HALF ) ? a : b;
					if ( column < HALF - 2 || column >= HALF + 2 ) {
						flatWrong += ( c.ToVec3() != step || c.w != 1.0f ) ? 1 : 0;
						continue;
					}
					for ( int i = 0; i < 3; i++ ) {
						outside += ( c[i] < Min( a[i], b[i] ) || c[i] > Max( a[i], b[i] ) ) ? 1 : 0;
						error += idMath::Fabs( c[i] - step[i] ) / idMath::Fabs( a[i] - b[i] ) / ( 3.0f * SIZE );
						if ( sequence >= 2 * samples ) {
							moved = Max( moved, idMath::Fabs( c[i] - at( before, column, row )[i] ) / idMath::Fabs( a[i] - b[i] ) );
						}
					}
				}
			}
			before = texels;
		}
		const idD3D12TaaHistory::latest_t * latest = upscaled->Latest( 0 );
		Check( samples == 32 && latest != nullptr && latest->rect == whole, "TAAU: a cycle of 32, the history holds the output's rectangle" );
		Check( flatWrong == 0, va( "TAAU: %d texels of a flat colour are not it to the bit", flatWrong ) );
		Check( outside == 0, va( "TAAU: %d channels of the edge lie outside its sides", outside ) );
		Check( moved < 0.05f, va( "TAAU: the edge moves by %g of its step a frame after two cycles", moved ) );
		// the same frames resolved at the half size and stretched as RB_PostProcess does, bilinear
		const auto halfSize = newHistory();
		for ( uint32 sequence = 0; sequence < 3 * samples; sequence++ ) {
			columns( halfEdge );
			resolve( *halfSize, settings, view( 1, sequence, 8 ), input );
		}
		const std::vector<uint64> smallTexels = read( *halfSize );
		float stretched = smallTexels.empty() ? 1.0f : 0.0f;
		for ( int row = 0; row < SIZE && !smallTexels.empty(); row++ ) {
			for ( int column = HALF - 2; column < HALF + 2; column++ ) {
				const float x = ( static_cast<float>( column ) + 0.5f ) * 0.5f - 0.5f;
				const int x0 = static_cast<int>( idMath::Floor( x ) );
				const float t = x - static_cast<float>( x0 );
				const idVec4 c = at( smallTexels, x0, row / 2 ) * ( 1.0f - t ) + at( smallTexels, Min( x0 + 1, HALF - 1 ), row / 2 ) * t;
				const idVec3 step = ( column < HALF ) ? a : b;
				for ( int i = 0; i < 3; i++ ) {
					stretched += idMath::Fabs( c[i] - step[i] ) / idMath::Fabs( a[i] - b[i] ) / ( 3.0f * SIZE );
				}
			}
		}
		Check( error < 0.5f * stretched, va( "TAAU: the edge is %g steps off, a stretch of the half size's TAA %g", error, stretched ) );
		printf( "  TAAU edge: %g steps off the step (a stretch %g), moves %g\n", error, stretched, moved );

		// the output's rectangle: the input in the scene's upper half, nothing of the rows below it shown
		const color_t green = []( int, int ) { return idVec3( 0.0f, 1.0f, 0.0f ); };
		const auto offset = newHistory();
		int grey = 0;
		int wrong = 0;
		for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
			fill( 1, HALF, [&]( int column, int row ) { return ( row < HALF ) ? green( column, row ) : halfEdge( column, row ); }, 0.5f );
			resolve( *offset, settings, view( 1, sequence, samples ), { 0, HALF, HALF, HALF }, 1.0f, std::nullopt, false, false, whole );
		}
		const std::vector<uint32> texels = shown();
		const uint32 left = texels.empty() ? 0 : texels[0];
		const uint32 right = texels.empty() ? 0 : texels[SIZE - 1];
		for ( int row = 0; row < SIZE && !texels.empty(); row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column] & 0xFFFFFFu;
				grey += ( texel == 0x808080u || texel == 0x7F7F7Fu ) ? 1 : 0;
				if ( column < HALF - 2 || column >= HALF + 2 ) {
					wrong += ( texel != ( ( ( column < HALF ) ? left : right ) & 0xFFFFFFu ) ) ? 1 : 0;
				}
			}
		}
		const idD3D12TaaHistory::latest_t * offsetLatest = offset->Latest( 0 );
		Check( !texels.empty() && grey == 0 && left != right, va( "TAAU: the tonemap fills the output, %d texels left grey", grey ) );
		Check( wrong == 0, va( "TAAU: %d texels of the flat sides are not theirs: the input's rectangle is read", wrong ) );
		Check( offsetLatest != nullptr && offsetLatest->rect == whole, "TAAU: an offset input, the output's rectangle in the history" );

		// at scale 1 the output is the viewport: the frames of before, to the bit
		const auto plain = newHistory();
		const auto same = newHistory();
		int differ = 0;
		for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
			columns( edge );
			resolve( *plain, settings, view( 1, sequence, 8 ), whole );
			const std::vector<uint32> plainShown = shown();
			columns( edge );
			resolve( *same, settings, view( 1, sequence, 8 ), whole, 1.0f, std::nullopt, false, false, whole );
			differ += ( read( *plain ) != read( *same ) || plainShown != shown() || plainShown.empty() ) ? 1 : 0;
		}
		Check( differ == 0, va( "TAAU: an output of the viewport's size changes %d of 4 frames", differ ) );

		// a scale that moves keeps the history: TAAU, then the whole size, then TAAU again
		const auto moving = newHistory();
		uint32 sequence = 0;
		for ( ; sequence < 8; sequence++ ) {
			columns( ramp( HALF ) );
			resolve( *moving, settings, view( 1, sequence, samples ), input, 1.0f, std::nullopt, false, false, whole );
		}
		columns( ramp( SIZE ) );
		resolve( *moving, visualize, view( 1, sequence++, 8 ), whole );
		const std::array<int, 3> toWhole = tints( shown(), { 3, 3, SIZE - 6, SIZE - 6 } );
		const idD3D12TaaHistory::latest_t * wholeLatest = moving->Latest( 0 );
		const bool wholeRect = wholeLatest != nullptr && wholeLatest->rect == whole;
		columns( ramp( HALF ) );
		resolve( *moving, visualize, view( 1, sequence++, samples ), input, 1.0f, std::nullopt, false, false, whole );
		const std::array<int, 3> toHalf = tints( shown(), { 3, 3, SIZE - 6, SIZE - 6 } );
		Check( wholeRect && toWhole[1] == 0 && toHalf[1] == 0, va( "TAAU: across a scale change the history is read, %d and %d rejected", toWhole[1], toHalf[1] ) );
		printf( "  TAAU scale change: %d and %d of %d clipped\n", toWhole[2], toHalf[2], ( SIZE - 6 ) * ( SIZE - 6 ) );
	}

	// TAAU's weight: thin strips this frame's samples miss, the weight's cap and reset; natively the weight is off
	{
		const renderRect_t input = { 0, 0, HALF, HALF };
		const uint32 samples = R_TaaUpscaleSamples( 8, HALF, HALF, SIZE, SIZE );
		constexpr float DARK = 0.01f;
		constexpr float BRIGHT = 4.0f;
		constexpr int FIRST_ROW = 4;
		constexpr int ROWS = SIZE - 2 * FIRST_ROW;
		struct strip_t {
			float left; // output pixels
			float width;
		};
		// a strip of 1 output pixel and one of 1.5, so far apart that no 3 x 3 sees both
		static constexpr std::array<strip_t, 2> STRIPS = { { { 16.25f, 1.0f }, { 40.5f, 1.5f } } };
		// a drawn column takes the scene at its sample, its centre less the jitter, as a rasterized strip would
		const auto strips = []( float outputPerInput, float jitterX ) {
			return color_t( [=]( int column, int ) {
				const float x = ( static_cast<float>( column ) + 0.5f - jitterX ) * outputPerInput;
				for ( const strip_t & s : STRIPS ) {
					if ( x >= s.left && x < s.left + s.width ) {
						return idVec3( BRIGHT, BRIGHT, BRIGHT );
					}
				}
				return idVec3( DARK, DARK, DARK );
			} );
		};
		// a strip's energy per row (above the dark, over its columns and 2 each side), appended for rows FIRST_ROW..
		const auto energy = [&]( const std::vector<uint64> & texels, const strip_t & s, std::vector<float> & rows ) {
			const int first = static_cast<int>( idMath::Floor( s.left ) ) - 2;
			const int last = static_cast<int>( idMath::Ceil( s.left + s.width ) ) + 2;
			for ( int row = FIRST_ROW; row < FIRST_ROW + ROWS; row++ ) {
				float e = 0.0f;
				for ( int column = first; column < last; column++ ) {
					e += at( texels, column, row ).x - DARK;
				}
				rows.push_back( e );
			}
		};
		struct stripStats_t {
			float energy = 0.0f;	 // per row and frame
			float dots = 0.0f;		 // the rows of one drawn row apart, against the energy
			float weakestRow = 0.0f; // the dimmest row over the frames, against the energy
		};
		const auto stats = []( const std::vector<float> & rows ) {
			stripStats_t s;
			const size_t frames = rows.size() / ROWS;
			if ( frames == 0 ) {
				return s;
			}
			double sum = 0.0;
			double dots = 0.0;
			std::array<double, ROWS> perRow = {};
			for ( size_t frame = 0; frame < frames; frame++ ) {
				const float * e = &rows[frame * ROWS];
				for ( int row = 0; row < ROWS; row++ ) {
					sum += e[row];
					perRow[row] += e[row];
				}
				for ( int row = 0; row < ROWS; row += 2 ) {
					dots += idMath::Fabs( e[row] - e[row + 1] );
				}
			}
			const double mean = sum / static_cast<double>( frames * ROWS );
			s.energy = static_cast<float>( mean );
			s.dots = static_cast<float>( dots / static_cast<double>( frames * ROWS / 2 ) / Max( mean, 1e-20 ) );
			s.weakestRow = static_cast<float>( *std::min_element( perRow.begin(), perRow.end() ) / static_cast<double>( frames ) / Max( mean, 1e-20 ) );
			return s;
		};
		const auto weights = [&]( idD3D12TaaHistory & history ) {
			std::vector<uint32> texels;
			const idD3D12TaaHistory::latest_t * latest = history.Latest( 0 );
			if ( latest != nullptr && latest->weightHeld && latest->weight.pooled != nullptr ) {
				d3d12PooledResource_t & weight = *latest->weight.pooled;
				texels = ReadTexels<uint32>( gpu, *weight.resource.Get(), weight.states[0] );
			}
			fixture.Bind();
			return texels;
		};
		const auto weightAt = []( const std::vector<uint32> & texels, int column, int row ) {
			return HalfToFloat( static_cast<uint16>( texels[static_cast<size_t>( row ) * SIZE + column] ) );
		};

		// the strips through TAAU, three cycles to converge and one measured, and natively
		const auto upscaled = newHistory();
		std::array<std::vector<float>, 2> taauRows;
		for ( uint32 sequence = 0; sequence < 4 * samples; sequence++ ) {
			columns( strips( 2.0f, R_TaaJitter( sequence, samples )[0] ) );
			resolve( *upscaled, settings, view( 1, sequence, samples ), input, 1.0f, std::nullopt, false, false, whole );
			if ( sequence >= 3 * samples ) {
				const std::vector<uint64> texels = read( *upscaled );
				if ( !Check( texels.size() == static_cast<size_t>( SIZE ) * SIZE, "TAAU weight: the history is read" ) ) {
					return;
				}
				for ( size_t i = 0; i < STRIPS.size(); i++ ) {
					energy( texels, STRIPS[i], taauRows[i] );
				}
			}
		}
		const auto native = newHistory();
		std::array<std::vector<float>, 2> nativeRows;
		for ( uint32 sequence = 0; sequence < 64; sequence++ ) {
			columns( strips( 1.0f, R_TaaJitter( sequence, 8 )[0] ) );
			resolve( *native, settings, view( 1, sequence, 8 ), whole );
			if ( sequence >= 32 ) {
				const std::vector<uint64> texels = read( *native );
				for ( size_t i = 0; i < STRIPS.size() && !texels.empty(); i++ ) {
					energy( texels, STRIPS[i], nativeRows[i] );
				}
			}
		}
		for ( size_t i = 0; i < STRIPS.size(); i++ ) {
			const stripStats_t t = stats( taauRows[i] );
			const stripStats_t n = stats( nativeRows[i] );
			const float brightness = t.energy / Max( n.energy, 1e-20f );
			Check( brightness > TAAU_STRIP_ENERGY && brightness < 1.0f / TAAU_STRIP_ENERGY, va( "TAAU weight: a %g pixel strip keeps %g of its native "
																								"energy",
																								STRIPS[i].width, brightness ) );
			Check( t.dots < TAAU_STRIP_DOTS && t.weakestRow > TAAU_STRIP_WEAKEST_ROW, va( "TAAU weight: a %g pixel strip is an even line: its rows "
																						  "one drawn row apart differ by %g of its energy, its dimmest row has %g",
																						  STRIPS[i].width, t.dots, t.weakestRow ) );
			printf( "  TAAU strip %g px: %g of the native energy, dots %g (native %g), dimmest row %g\n", STRIPS[i].width, brightness, t.dots, n.dots,
				t.weakestRow );
		}

		// the weight: a flat region's at its cap; a new epoch starts it at the frame's coverage, the fresh history's frame
		const std::vector<uint32> converged = weights( *upscaled );
		// (1 - a) / a in fp16
		const float limit = ( 1.0f - settings.taaCurrentFrameWeight ) / settings.taaCurrentFrameWeight;
		const auto capped = [&]( float w ) { return idMath::Fabs( w - limit ) <= limit / 2048.0f; };
		int belowCap = converged.empty() ? 1 : 0;
		for ( int row = FIRST_ROW; row < FIRST_ROW + ROWS && !converged.empty(); row++ ) {
			for ( int column = 2; column < 10; column++ ) {
				belowCap += capped( weightAt( converged, column, row ) ) ? 0 : 1;
			}
		}
		Check( belowCap == 0, va( "TAAU weight: %d texels of a flat region do not hold the cap %g", belowCap, limit ) );
		columns( strips( 2.0f, R_TaaJitter( 0, samples )[0] ) );
		resolve( *upscaled, settings, view( 2, 0, samples ), input, 1.0f, std::nullopt, false, false, whole );
		const std::vector<uint64> restarted = read( *upscaled );
		const std::vector<uint32> restartedWeights = weights( *upscaled );
		const auto fresh = newHistory();
		columns( strips( 2.0f, R_TaaJitter( 0, samples )[0] ) );
		resolve( *fresh, settings, view( 9, 0, samples ), input, 1.0f, std::nullopt, false, false, whole );
		Check( !restarted.empty() && restarted == read( *fresh ) && restartedWeights == weights( *fresh ), "TAAU weight: a new epoch reads "
																										   "nothing, the frame and the weight of a fresh history to the bit" );
		float most = 0.0f;
		float least = 65504.0f;
		for ( int row = 0; row < SIZE && !restartedWeights.empty(); row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				most = Max( most, weightAt( restartedWeights, column, row ) );
				least = Min( least, weightAt( restartedWeights, column, row ) );
			}
		}
		Check( !restartedWeights.empty() && least > 0.0f && most < 2.0f, va( "TAAU weight: a new epoch's weight is the frame's coverage, %g .. %g", least, most ) );

		// natively with the weight: once converged a still pixel blends at the current frame's weight, as without
		const auto plain = newHistory();
		const auto weighted = newHistory();
		int differ = 0;
		for ( uint32 sequence = 0; sequence < 40; sequence++ ) {
			for ( idD3D12TaaHistory * history : { plain.get(), weighted.get() } ) {
				columns( ramp( SIZE ) );
				resolve( *history, settings, view( 1, sequence, 8 ), whole, 1.0f, std::nullopt, false, false, std::nullopt,
					history == weighted.get() && sequence >= 24 );
			}
			if ( sequence >= 24 ) {
				const std::vector<uint64> texels = read( *weighted );
				differ += ( texels.empty() || texels != read( *plain ) ) ? 1 : 0;
			}
		}
		const std::vector<uint32> nativeWeights = weights( *weighted );
		int notCapped = nativeWeights.empty() ? 1 : 0;
		for ( int row = 0; row < SIZE && !nativeWeights.empty(); row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				notCapped += capped( weightAt( nativeWeights, column, row ) ) ? 0 : 1;
			}
		}
		Check( differ == 0 && notCapped == 0, va( "TAAU weight: native, a converged history blends at the frame's weight: %d of 16 frames differ, %d "
												  "texels below the cap",
												  differ, notCapped ) );

		// natively without it (d3d12Taa::NATIVE_WEIGHT off): the frames of before the weight, to the bit on WARP
		const auto before = newHistory();
		uint64 hash = 0xCBF29CE484222325ull;
		for ( uint32 sequence = 0; sequence < 24; sequence++ ) {
			rtView_t v = view( 1, sequence, 8 );
			if ( sequence >= 16 ) {
				v.prevWorldToClip[0][3] = 6.0f / SIZE; // the camera moved: the history 3 pixels right, Catmull-Rom
			}
			columns( ( sequence < 16 ) ? edge : ramp( SIZE ) );
			resolve( *before, settings, v, whole );
			for ( const uint64 texel : read( *before ) ) {
				for ( int i = 0; i < 8; i++ ) {
					hash = ( hash ^ ( ( texel >> ( i * 8 ) ) & 0xFF ) ) * 0x100000001B3ull;
				}
			}
		}
		if ( gpu.device.Features().warp ) {
			Check( hash == NATIVE_FRAMES_HASH, va( "TAAU weight: native frames hash to %016llx, before the weight %016llx", hash, NATIVE_FRAMES_HASH ) );
		}
		printf( "  native frames' hash %016llx\n", hash );
	}

	// encoded
	{
		const color_t blocks = []( int column, int row ) {
			const float bx = static_cast<float>( column / 8 );
			const float by = static_cast<float>( row / 8 );
			return idVec3( bx * 0.3f, by * 0.25f + 0.01f, 0.25f + bx * by * 0.1f );
		};
		const renderRect_t inner = { 16, 8, 32, 40 };
		const auto encode = [&]( bool toGamma ) {
			if ( Check( hdr.Encode( graph, fixture.scene, toGamma, inner, nullptr ), "encoded: Encode drew" ) ) {
				gpu.barriers.Flush();
				fixture.scene.SwapHdr();
			}
		};
		const auto taps = newHistory();
		const auto pass = newHistory();
		int same = 0;
		for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
			fill( 8, 8, blocks, 0.5f );
			encode( true );
			resolve( *taps, settings, view( 1, sequence, 8 ), whole, 1.0f, inner );
			const std::vector<uint64> byTaps = read( *taps );
			const std::vector<uint32> byTapsShown = shown();
			fill( 8, 8, blocks, 0.5f );
			encode( true );
			encode( false );
			resolve( *pass, settings, view( 1, sequence, 8 ), whole );
			const std::vector<uint64> byPass = read( *pass );
			same += ( !byTaps.empty() && byTaps == byPass && byTapsShown == shown() ) ? 1 : 0;
		}
		Check( same == 4, va( "encoded: %d of 4 frames decoded by the taps are the decode pass's to the bit", same ) );
	}

	// sky: GL's infinite projection of 90 degrees, a view turned by yaw about y and moved to origin
	{
		const auto camera = []( float yaw, const idVec3 & origin, float rows[4][4] ) {
			const float c = idMath::Cos( yaw );
			const float s = idMath::Sin( yaw );
			idRenderMatrix world( c, 0.0f, -s, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, s, 0.0f, c, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f );
			for ( int row = 0; row < 3; row++ ) {
				world[row][3] = -( world[row][0] * origin.x + world[row][1] * origin.y + world[row][2] * origin.z );
			}
			const idRenderMatrix projection( 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, -2.0f, 0.0f, 0.0f, -1.0f, 0.0f );
			idRenderMatrix product;
			idRenderMatrix::Multiply( projection, world, product );
			for ( int row = 0; row < 4; row++ ) {
				for ( int column = 0; column < 4; column++ ) {
					rows[row][column] = product[row][column];
				}
			}
		};
		// a column's grey by the world's angle of its centre: a turn moves it across the view
		const auto sky = []( float yaw ) {
			return color_t( [yaw]( int column, int ) {
				const float ndc = ( static_cast<float>( column ) + 0.5f ) / static_cast<float>( HALF ) - 1.0f;
				const float v = 0.5f + 0.3f * ( idMath::ATan( ndc ) - yaw ) / ( idMath::PI * 0.25f );
				return idVec3( v, v, v );
			} );
		};
		constexpr float TURN = 0.06f; // about 2 pixels at the centre
		const idVec3 moved( 50.0f, 0.0f, 30.0f );
		std::array<std::array<int, 3>, 2> counts = {};
		for ( int reproject = 0; reproject < 2; reproject++ ) {
			const auto history = newHistory();
			for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
				rtView_t v = view( 1, sequence, 1 );
				camera( 0.0f, vec3_origin, v.worldToClip );
				camera( 0.0f, vec3_origin, v.prevWorldToClip );
				columns( sky( 0.0f ), 1.0f );
				resolve( *history, settings, v, whole );
			}
			rtView_t v = view( 1, 4, 1 );
			camera( TURN, moved, v.worldToClip );
			camera( reproject ? 0.0f : TURN, reproject ? vec3_origin : moved, v.prevWorldToClip );
			columns( sky( TURN ), 1.0f );
			resolve( *history, visualize, v, whole );
			counts[reproject] = tints( shown(), interior );
		}
		Check( counts[1][1] == 0 && counts[1][2] == 0, va( "sky: the turned history is kept (%d rejected, %d clipped)", counts[1][1], counts[1][2] ) );
		Check( counts[0][2] > interiorPixels / 2, va( "sky: unturned it is clipped (%d of %d)", counts[0][2], interiorPixels ) );
	}

	// motion
	{
		struct motionCase_t {
			float motion;
			float drawn;
			bool kept;
			const char * what;
		};
		constexpr motionCase_t CASES[] = {
			{ 3.0f, 1.0f, true, "3 pixels right read the history 3 pixels left" },
			{ 0.0f, 1.0f, false, "no motion reads it where it was" },
			{ 3.0f, 0.0f, false, "where nothing was drawn the camera, which stood, reads it" },
		};
		for ( const motionCase_t & test : CASES ) {
			const auto history = newHistory();
			for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
				columns( ramp( SIZE ) );
				gbuffer( 0.0f, test.drawn );
				rtView_t v = view( 1, sequence, 1 );
				v.gbuffer = true;
				resolve( *history, settings, v, whole );
			}
			columns( ramp( SIZE, 3 ) );
			gbuffer( test.motion, test.drawn );
			rtView_t v = view( 1, 4, 1 );
			v.gbuffer = true;
			resolve( *history, visualize, v, whole );
			const std::array<int, 3> counts = tints( shown(), interior );
			Check( test.kept ? ( counts[1] == 0 && counts[2] == 0 ) : counts[2] > interiorPixels / 2, va( "motion: %s (%d rejected, %d clipped of %d)", test.what, counts[1], counts[2], interiorPixels ) );
		}
	}

	// eyes
	{
		const auto both = newHistory();
		const auto alone = newHistory();
		for ( uint32 sequence = 0; sequence < 6; sequence++ ) {
			for ( idD3D12TaaHistory * history : { both.get(), alone.get() } ) {
				columns( edge );
				resolve( *history, settings, view( 1, sequence, 8, 0 ), whole );
			}
		}
		for ( uint32 sequence = 0; sequence < 6; sequence++ ) {
			columns( [&]( int column, int row ) { return edge( SIZE - 1 - column, row ) * 3.0f; } );
			resolve( *both, settings, view( 1, sequence, 8, 1 ), whole );
		}
		for ( idD3D12TaaHistory * history : { both.get(), alone.get() } ) {
			columns( edge );
			resolve( *history, settings, view( 1, 6, 8, 0 ), whole );
		}
		const std::vector<uint64> first = read( *both, 0 );
		const std::vector<uint64> second = read( *both, 1 );
		Check( !first.empty() && first == read( *alone, 0 ), "eyes: the second eye's frames leave the first's history" );
		Check( !second.empty() && second != first, "eyes: the second eye has a history of its own" );
	}

	// responsive: columns of 0.1, 0.5 and 0.9 at a fixed jitter, then the middle ones 0.65; their histories stay
	// inside both boxes, so the step they take is the blend's weight
	{
		const auto cycle = []( float middle ) {
			return color_t( [middle]( int column, int ) {
				const float v = ( column % 3 == 0 ) ? 0.1f : ( ( column % 3 == 1 ) ? middle : 0.9f );
				return idVec3( v, v, v );
			} );
		};
		const color_t stripes = cycle( 0.5f );
		const color_t brighter = cycle( 0.65f );
		const renderRect_t left = { 0, 0, HALF, SIZE };
		const renderRect_t right = { HALF, 0, HALF, SIZE };
		const auto stencil = [&]( const renderRect_t & rect, uint8 value ) {
			const D3D12_RECT r = { rect.x, rect.y, rect.x + rect.width, rect.y + rect.height };
			gpu.List().ClearDepthStencilView( fixture.scene.Dsv(), D3D12_CLEAR_FLAG_STENCIL, 1.0f, value, 1, &r );
		};
		// mask 0: every bit but the mask's; 1: the left half has it too, by clears; 2: the same by ClearStencilBits.
		// base 1: the scene before the marked draws is black, they made all of it; 2: it is the scene, they changed nothing
		const auto frame = [&]( idD3D12TaaHistory & history, const postProcessSettings_t & s, const color_t & color, uint32 sequence, int mask,
							   int base = 0 ) {
			columns( color );
			idD3D12SceneTarget::surface_t * other = ( base != 0 ) ? fixture.scene.OtherHdr() : nullptr;
			if ( other != nullptr && base == 1 ) {
				gpu.barriers.Transition( *other->resource.Get(), other->state, D3D12_RESOURCE_STATE_RENDER_TARGET );
				gpu.barriers.Flush();
				const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
				gpu.List().ClearRenderTargetView( fixture.scene.OtherHdrRtv(), black, 0, nullptr );
			} else if ( other != nullptr ) {
				idD3D12SceneTarget::surface_t & sceneColor = fixture.scene.Color( true );
				gpu.barriers.Transition( *sceneColor.resource.Get(), sceneColor.state, D3D12_RESOURCE_STATE_COPY_SOURCE );
				gpu.barriers.Transition( *other->resource.Get(), other->state, D3D12_RESOURCE_STATE_COPY_DEST );
				gpu.barriers.Flush();
				gpu.List().CopyResource( other->resource.Get(), sceneColor.resource.Get() );
			}
			if ( mask == 2 ) {
				stencil( whole, 0xFF );
				fixture.passes.ClearStencilBits( fixture.scene.Dsv(), right, D3D12_TAA_RESPONSIVE_STENCIL );
				fixture.passes.ClearStencilBits( fixture.scene.Dsv(), left, 0x02 );
			} else {
				stencil( whole, 0xFE );
				if ( mask == 1 ) {
					stencil( left, 0xFF );
				}
			}
			resolve( history, s, view( 1, sequence, 1 ), whole, 1.0f, std::nullopt, mask != 0, other != nullptr );
		};
		postProcessSettings_t off = settings;
		off.taaResponsive = 0.0f;
		const auto plain = newHistory();
		const auto masked = newHistory();
		const auto cleared = newHistory();
		const auto zero = newHistory();
		const auto made = newHistory();
		const auto unchanged = newHistory();
		for ( uint32 sequence = 0; sequence < 4; sequence++ ) {
			frame( *plain, settings, stripes, sequence, 0 );
			frame( *masked, settings, stripes, sequence, 1 );
			frame( *cleared, settings, stripes, sequence, 2 );
			frame( *zero, off, stripes, sequence, 1 );
			frame( *made, settings, stripes, sequence, 1, 1 );
			frame( *unchanged, settings, stripes, sequence, 1, 2 );
		}
		const std::vector<uint64> before = read( *plain );
		const std::vector<uint64> maskedBefore = read( *masked );
		const auto fresh = newHistory();
		frame( *fresh, settings, brighter, 4, 0 );
		const std::vector<uint64> current = read( *fresh );
		frame( *plain, settings, brighter, 4, 0 );
		const std::vector<uint64> plainStep = read( *plain );
		frame( *masked, settings, brighter, 4, 1 );
		const std::vector<uint64> maskedStep = read( *masked );
		frame( *cleared, settings, brighter, 4, 2 );
		const std::vector<uint64> clearedStep = read( *cleared );
		frame( *zero, off, brighter, 4, 1 );
		const std::vector<uint64> zeroStep = read( *zero );
		frame( *made, settings, brighter, 4, 1, 1 );
		const std::vector<uint64> madeStep = read( *made );
		frame( *unchanged, settings, brighter, 4, 1, 2 );
		const std::vector<uint64> unchangedStep = read( *unchanged );
		if ( !Check( !before.empty() && !maskedBefore.empty() && !current.empty() && !plainStep.empty() && !maskedStep.empty(),
				 "responsive: the histories are read" ) ) {
			return;
		}
		int rightDiffers = 0;
		float plainMost = 0.0f;
		float maskedLeast = 1.0f;
		float maskedMost = 0.0f;
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t i = static_cast<size_t>( row ) * SIZE + column;
				if ( column >= HALF ) {
					rightDiffers += ( maskedStep[i] != plainStep[i] ) ? 1 : 0;
					continue;
				}
				if ( column % 3 != 1 || column < 2 || column > HALF - 3 || row < 2 || row > SIZE - 3 ) {
					continue;
				}
				const float from = at( before, column, row ).x;
				const float step = at( current, column, row ).x - from;
				if ( !Check( step > 0.05f, va( "responsive: the step at %d, %d is %g", column, row, step ) ) ) {
					return;
				}
				plainMost = Max( plainMost, ( at( plainStep, column, row ).x - from ) / step );
				const float maskedFrom = at( maskedBefore, column, row ).x;
				const float taken = ( at( maskedStep, column, row ).x - maskedFrom ) / ( at( current, column, row ).x - maskedFrom );
				maskedLeast = Min( maskedLeast, taken );
				maskedMost = Max( maskedMost, taken );
			}
		}
		Check( rightDiffers == 0, va( "responsive: %d texels without the mask bit are not those without a mask", rightDiffers ) );
		Check( plainMost < 0.1f, va( "responsive: without the mask a middle column takes %g of its step", plainMost ) );
		Check( maskedLeast > 0.2f && maskedMost < 0.6f, va( "responsive: with it %g to %g", maskedLeast, maskedMost ) );
		Check( clearedStep == maskedStep, "responsive: ClearStencilBits clears the mask bit alone, as the clears set it" );
		Check( zeroStep == plainStep, "responsive: taaResponsive 0 reads no mask" );
		Check( !madeStep.empty() && madeStep == maskedStep, "responsive: where the marked draws made the pixel the mask holds whole" );
		Check( !unchangedStep.empty() && unchangedStep == plainStep, "responsive: where they changed nothing it holds none" );

		// green where the mask is, with mask 2 of r_taaVisualize; nothing without the mask
		const auto greens = [&]( const std::vector<uint32> & texels, const renderRect_t & rect ) {
			int count = 0;
			for ( int row = rect.y; row < rect.y + rect.height && !texels.empty(); row++ ) {
				for ( int column = rect.x; column < rect.x + rect.width; column++ ) {
					const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column];
					const int r = static_cast<int>( texel & 0xFF );
					const int g = static_cast<int>( ( texel >> 8 ) & 0xFF );
					const int b = static_cast<int>( ( texel >> 16 ) & 0xFF );
					count += ( g > r + 8 && g > b + 8 ) ? 1 : 0;
				}
			}
			return count;
		};
		postProcessSettings_t shownMask = settings;
		shownMask.taaVisualize = 2;
		frame( *masked, shownMask, brighter, 5, 1 );
		const std::vector<uint32> maskShown = shown();
		frame( *plain, shownMask, brighter, 5, 0 );
		const int unmasked = greens( shown(), whole );
		const int halfPixels = HALF * SIZE;
		Check( greens( maskShown, left ) == halfPixels && greens( maskShown, right ) == 0 && unmasked == 0,
			va( "responsive: visualize 2 tints %d of %d masked pixels, %d unmasked, %d without the mask", greens( maskShown, left ), halfPixels,
				greens( maskShown, right ), unmasked ) );
	}
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

/*
	The sharpen after TAA (d3d12Sharpen): its pass alone on 64 x 64 RGBA32F textures, then in the resolve.

	  flat      a flat colour stays to the bit at any sharpness
	  edge      a soft edge between an HDR colour and a dark one gets steeper, more the higher the sharpness, each
	            texel inside the min and max of its cross; the flat sides and a hard step stay to the bit (no ring)
	  finite    NaN, infinities, 1e30 and HALF_MAX among small values: finite texels inside their cross's range
	  alpha     passes through
	  rect      only the rectangle is written, and its taps stay inside it
	  resolve   0 and r_taaVisualize add no pass, above 0 one pass and one transient; under TAAU it fills the
	            output's rectangle beyond the drawn one, and changes the frame only about the edge
*/
void TaaSharpen( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int HALF = SIZE / 2;
	constexpr float HALF_MAX = 65504.0f;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	const d3d12HlslStage_t & stage = fixture.passes.Stage( "internal_sharpen" );
	const d3d12ComputePipeline_t pipeline = D3D12_CreateComputePipeline( gpu.device, computeRoot, stage.code, stage.reflection, L"test sharpen" );
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = SIZE;
	desc.Height = SIZE;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	const idComPtr<ID3D12Resource> source = GraphTarget( gpu, desc );
	const idComPtr<ID3D12Resource> target = GraphTarget( gpu, desc );
	if ( !Check( computeRoot.Get() && pipeline && source && target, "the compute root signature, the sharpen and its textures" ) ) {
		return;
	}
	d3d12ResourceState_t sourceState;
	d3d12ResourceState_t targetState;
	const d3d12Descriptor_t srv = gpu.srvPool.Allocate();
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = desc.Format;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	gpu.srvPool.CreateSrv( srv, *source.Get(), srvDesc );
	const d3d12Descriptor_t uav = gpu.srvPool.Allocate();
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = desc.Format;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	gpu.srvPool.CreateUav( uav, *target.Get(), uavDesc );

	using texels_t = std::vector<idVec4>;
	const auto upload = [&]( ID3D12Resource & texture, d3d12ResourceState_t & state, const texels_t & texels ) {
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed = {};
		UINT rows = 0;
		UINT64 total = 0;
		gpu.device.Get().GetCopyableFootprints( &desc, 0, 1, 0, &placed, &rows, nullptr, &total );
		const std::optional<d3d12UploadSpan_t> span = gpu.uploader.Stage( total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT );
		if ( !Check( span.has_value(), "staging for the sharpen's texels" ) ) {
			return false;
		}
		for ( UINT row = 0; row < rows; row++ ) {
			memcpy( span->cpu + static_cast<size_t>( row ) * placed.Footprint.RowPitch, &texels[static_cast<size_t>( row ) * SIZE], SIZE * sizeof( idVec4 ) );
		}
		gpu.uploader.TextureRegion( texture, state, 0, *span, placed.Footprint, rows );
		return true;
	};
	const idVec4 untouched( -1.0f, -2.0f, -3.0f, -4.0f );
	// what the pass writes over rect at sharpness into a target that held untouched
	const auto run = [&]( const texels_t & input, const renderRect_t & rect, float sharpness ) {
		texels_t result;
		if ( !upload( *source.Get(), sourceState, input ) || !upload( *target.Get(), targetState, texels_t( SIZE * SIZE, untouched ) ) ) {
			return result;
		}
		fixture.Bind();
		const d3d12GraphResource_t in = graph.Import( "test sharpen input", { source.Get(), &sourceState, srv, {}, {}, SIZE, SIZE } );
		const d3d12GraphResource_t out = graph.Import( "test sharpen output", { target.Get(), &targetState, {}, uav, {}, SIZE, SIZE } );
		d3d12Sharpen::AddPass( graph, pipeline, in, out, rect, sharpness, "TAA sharpen" );
		graph.Execute();
		result = ReadTexels<idVec4>( gpu, *target.Get(), targetState );
		fixture.Bind();
		return result;
	};
	// colour's texels, rgb rounded to halves as TAA's output holds them (a huge or non-finite value as it is)
	const auto field = [&]( const std::function<idVec4( int column, int row )> & color ) {
		texels_t texels( static_cast<size_t>( SIZE ) * SIZE );
		for ( int row = 0; row < SIZE; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				idVec4 c = color( column, row );
				for ( int i = 0; i < 3; i++ ) {
					int exponent = 0;
					if ( std::isfinite( c[i] ) && c[i] != 0.0f && idMath::Fabs( c[i] ) <= HALF_MAX ) {
						std::frexp( c[i], &exponent );
						const float ulp = std::ldexp( 1.0f, exponent - 11 );
						c[i] = std::round( c[i] / ulp ) * ulp;
					}
				}
				texels[static_cast<size_t>( row ) * SIZE + column] = c;
			}
		}
		return texels;
	};
	const auto at = []( const texels_t & texels, int column, int row ) { return texels[static_cast<size_t>( row ) * SIZE + column]; };
	// channel's min and max over the cross about a texel, its taps clamped to rect; input made finite and 0 .. HALF_MAX
	const auto crossRange = [&]( const texels_t & input, const renderRect_t & rect, int column, int row, int channel ) {
		const auto value = [&]( int x, int y ) {
			const float v = at( input, idMath::ClampInt( rect.x, rect.x + rect.width - 1, x ), idMath::ClampInt( rect.y, rect.y + rect.height - 1, y ) )[channel];
			return std::isfinite( v ) ? idMath::ClampFloat( 0.0f, HALF_MAX, v ) : 0.0f;
		};
		const std::array<float, 5> taps = { value( column, row ), value( column + 1, row ), value( column - 1, row ), value( column, row + 1 ),
			value( column, row - 1 ) };
		return std::pair( *std::min_element( taps.begin(), taps.end() ), *std::max_element( taps.begin(), taps.end() ) );
	};
	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	const std::array<float, 3> sharpnesses = { 0.25f, 0.5f, 1.0f };

	// flat
	{
		int wrong = 0;
		for ( const idVec4 & color : { idVec4( 0.3f, 0.6f, 1.2f, 0.5f ), idVec4( 40000.0f, 0.0f, 2.5f, 1.0f ) } ) {
			const texels_t flat = field( [&]( int, int ) { return color; } );
			for ( const float sharpness : sharpnesses ) {
				wrong += ( run( flat, whole, sharpness ) != flat ) ? 1 : 0;
			}
		}
		Check( wrong == 0, va( "flat: %d of 6 flat fields changed", wrong ) );
	}

	// edge: a to b over four columns, an S as TAA leaves a step
	const idVec4 a( 0.0625f, 0.25f, 0.75f, 1.0f );
	const idVec4 b( 3.0f, 0.875f, 0.125f, 1.0f );
	const auto soft = [&]( int column, int ) {
		constexpr std::array<float, 4> S = { 0.1f, 0.35f, 0.65f, 0.9f };
		const float t = ( column < 30 ) ? 0.0f : ( ( column > 33 ) ? 1.0f : S[column - 30] );
		return a * ( 1.0f - t ) + b * t;
	};
	{
		// per row and channel, the sum over the columns of each texel's distance to the nearer side, in steps
		const auto softness = [&]( const texels_t & texels ) {
			float sum = 0.0f;
			for ( int row = 0; row < SIZE && texels.size() == static_cast<size_t>( SIZE ) * SIZE; row++ ) {
				for ( int column = 26; column < 38; column++ ) {
					for ( int i = 0; i < 3; i++ ) {
						const float v = at( texels, column, row )[i];
						sum += Min( idMath::Fabs( v - a[i] ), idMath::Fabs( v - b[i] ) ) / idMath::Fabs( b[i] - a[i] );
					}
				}
			}
			return sum / ( 3.0f * SIZE );
		};
		const texels_t input = field( soft );
		const float before = softness( input );
		std::array<float, 3> after = {};
		int outside = 0;
		int flatWrong = 0;
		for ( size_t s = 0; s < sharpnesses.size(); s++ ) {
			const texels_t result = run( input, whole, sharpnesses[s] );
			if ( !Check( result.size() == input.size(), "edge: the result is read" ) ) {
				return;
			}
			after[s] = softness( result );
			for ( int row = 0; row < SIZE; row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const idVec4 c = at( result, column, row );
					if ( column < 30 || column > 33 ) {
						flatWrong += ( c != at( input, column, row ) ) ? 1 : 0;
					}
					for ( int i = 0; i < 3; i++ ) {
						const auto [low, high] = crossRange( input, whole, column, row, i );
						outside += ( c[i] < low || c[i] > high ) ? 1 : 0;
					}
				}
			}
		}
		Check( after[0] < before && after[1] < after[0] && after[2] < after[1], va( "edge: steeper as the sharpness grows, %g of a step soft, then %g, %g and %g", before, after[0], after[1], after[2] ) );
		Check( outside == 0, va( "edge: %d channels outside their cross's min and max", outside ) );
		Check( flatWrong == 0, va( "edge: %d texels of the flat sides changed", flatWrong ) );
		printf( "  sharpen edge: %g of a step soft, %g at 0.25, %g at 0.5, %g at 1\n", before, after[0], after[1], after[2] );
		const texels_t step = field( [&]( int column, int ) { return ( column < HALF ) ? a : b; } );
		Check( run( step, whole, 1.0f ) == step, "edge: a hard step stays to the bit" );
	}

	// finite
	{
		const float nan = std::numeric_limits<float>::quiet_NaN();
		const float inf = std::numeric_limits<float>::infinity();
		const std::array<float, 8> special = { nan, inf, -inf, 1e30f, HALF_MAX, 60000.0f, -5.0f, 20000.0f };
		const texels_t input = field( [&]( int column, int row ) {
			idVec4 c( 0.01f + 0.003f * static_cast<float>( column ), 0.1f + 0.05f * static_cast<float>( row % 4 ), 0.2f, 1.0f );
			const int k = column * 7 + row * 3;
			if ( k % 3 == 0 ) {
				c[k % 4] = special[static_cast<size_t>( k / 3 ) % special.size()];
			}
			return c;
		} );
		int notFinite = 0;
		int outside = 0;
		for ( const float sharpness : { 0.5f, 1.0f } ) {
			const texels_t result = run( input, whole, sharpness );
			notFinite += ( result.size() != input.size() ) ? 1 : 0;
			for ( int row = 0; row < SIZE && result.size() == input.size(); row++ ) {
				for ( int column = 0; column < SIZE; column++ ) {
					const idVec4 c = at( result, column, row );
					for ( int i = 0; i < 4; i++ ) {
						notFinite += std::isfinite( c[i] ) ? 0 : 1;
					}
					for ( int i = 0; i < 3; i++ ) {
						const auto [low, high] = crossRange( input, whole, column, row, i );
						outside += ( c[i] < low || c[i] > high ) ? 1 : 0;
					}
				}
			}
		}
		Check( notFinite == 0 && outside == 0, va( "finite: %d values not finite, %d channels outside their cross's range", notFinite, outside ) );
	}

	// alpha
	{
		const texels_t input = field( [&]( int column, int row ) {
			idVec4 c = soft( column, row );
			c.w = static_cast<float>( ( column * 37 + row * 11 ) % 97 ) / 32.0f - 1.0f;
			return c;
		} );
		const texels_t result = run( input, whole, 1.0f );
		int wrong = ( result.size() != input.size() ) ? 1 : 0;
		for ( size_t i = 0; i < result.size() && i < input.size(); i++ ) {
			wrong += ( result[i].w != input[i].w ) ? 1 : 0;
		}
		Check( wrong == 0, va( "alpha: %d texels' alpha changed", wrong ) );
	}

	// rect: a grey bowl rising to a flat border, brighter outside; a tap past the border would darken the border
	{
		const renderRect_t rect = { 8, 4, 40, 50 };
		const float halfWidth = static_cast<float>( rect.width - 1 ) * 0.5f;
		const float halfHeight = static_cast<float>( rect.height - 1 ) * 0.5f;
		const auto inside = [&]( int column, int row ) {
			return column >= rect.x && row >= rect.y && column < rect.x + rect.width && row < rect.y + rect.height;
		};
		const texels_t input = field( [&]( int column, int row ) {
			if ( !inside( column, row ) ) {
				return idVec4( 5.0f, 5.0f, 5.0f, 1.0f );
			}
			const float d = Max( idMath::Fabs( static_cast<float>( column - rect.x ) - halfWidth ) / halfWidth,
				idMath::Fabs( static_cast<float>( row - rect.y ) - halfHeight ) / halfHeight );
			const float v = 0.2f + 0.6f * d;
			return idVec4( v, v, v, 1.0f );
		} );
		const texels_t result = run( input, rect, 1.0f );
		int written = 0;
		int border = 0;
		int ranged = 0;
		for ( int row = 0; row < SIZE && result.size() == input.size(); row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const idVec4 c = at( result, column, row );
				if ( !inside( column, row ) ) {
					written += ( c != untouched ) ? 1 : 0;
					continue;
				}
				const bool edge = column == rect.x || row == rect.y || column == rect.x + rect.width - 1 || row == rect.y + rect.height - 1;
				border += ( edge && c != at( input, column, row ) ) ? 1 : 0;
				for ( int i = 0; i < 3; i++ ) {
					const auto [low, high] = crossRange( input, rect, column, row, i );
					ranged += ( c[i] < low || c[i] > high || c.w != 1.0f ) ? 1 : 0;
				}
			}
		}
		Check( !result.empty() && written == 0 && border == 0 && ranged == 0, va( "rect: %d texels written outside it, %d of its border changed, %d "
																				  "channels inside it off their cross",
																				  written, border, ranged ) );
	}
	gpu.srvPool.Free( srv );
	gpu.srvPool.Free( uav );

	// resolve
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( fixture.scene.Color( true ).resource && hdr.TaaReady(), "the HDR scene and TAA" ) || !Check( fixture.scene.EnsureGBuffer(), "the G-buffer" ) ) {
		return;
	}
	// a's columns left of edgeColumn, b's from it, the depth 0.5
	const auto columns = [&]( int edgeColumn ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		idD3D12SceneTarget::surface_t & depthSurface = fixture.scene.Depth();
		gpu.barriers.Transition( *depthSurface.resource.Get(), depthSurface.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Flush();
		for ( const bool left : { true, false } ) {
			const D3D12_RECT rect = left ? D3D12_RECT{ 0, 0, edgeColumn, SIZE } : D3D12_RECT{ edgeColumn, 0, SIZE, SIZE };
			const idVec4 & c = left ? a : b;
			const float rgba[4] = { c.x, c.y, c.z, 1.0f };
			gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false, true ), rgba, 1, &rect );
		}
		gpu.List().ClearDepthStencilView( fixture.scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr );
	};
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	const auto resolve = [&]( idD3D12TaaHistory & history, const postProcessSettings_t & settings, uint32 sequence, uint32 samples,
							 const renderRect_t & viewport, std::optional<renderRect_t> upscaled = std::nullopt ) {
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
		rtView_t view;
		for ( int row = 0; row < 4; row++ ) {
			for ( int column = 0; column < 4; column++ ) {
				view.worldToClip[row][column] = view.prevWorldToClip[row][column] = ( row == column ) ? 1.0f : 0.0f;
			}
		}
		view.taaEpoch = 1;
		view.taaSequence = sequence;
		const std::array<float, 2> jitter = R_TaaJitter( sequence, samples );
		view.jitter[0] = jitter[0];
		view.jitter[1] = jitter[1];
		const d3d12TaaInput_t input = { history, view, std::nullopt, false, false, upscaled };
		hdr.Resolve( graph, fixture.scene, settings, viewport, 1.0f, hdrExposureStep_t(), &input, nullptr, nullptr );
		return graph.LastStats();
	};
	const auto shown = [&]() {
		std::vector<uint32> texels = fixture.Read( *output.resource.Get(), output.state );
		fixture.Bind();
		return texels;
	};
	const auto newHistory = []() { return std::make_unique<idD3D12TaaHistory>(); };
	postProcessSettings_t none;
	none.hdr = true;
	none.antiAliasing = antiAliasing_t::TAA;
	none.autoExposure = false;
	none.tonemapper = hdrTonemapper_t::CLAMP;
	none.dither = false;
	none.bloomQuality = 0;
	none.localExposure = false;
	none.taaSharpness = 0.0f;
	postProcessSettings_t half = none;
	half.taaSharpness = 0.5f;
	postProcessSettings_t full = none;
	full.taaSharpness = 1.0f;
	{
		const auto history = newHistory();
		columns( HALF );
		resolve( *history, none, 0, 8, whole ); // the first resolve builds the combine LUT
		std::array<idD3D12RenderGraph::stats_t, 4> stats;
		uint32 sequence = 1;
		for ( const postProcessSettings_t * settings : { &none, &half } ) {
			for ( const uint8 visualize : { uint8( 0 ), uint8( 1 ) } ) {
				postProcessSettings_t s = *settings;
				s.taaVisualize = visualize;
				columns( HALF );
				stats[( settings == &half ? 2 : 0 ) + visualize] = resolve( *history, s, sequence++, 8, whole );
			}
		}
		Check( stats[2].passes == stats[0].passes + 1 && stats[2].transients == stats[0].transients + 1, va( "resolve: 0.5 adds one pass and "
																											 "one transient (%d and %d passes, %d and %d transients)",
																											 stats[0].passes, stats[2].passes, stats[0].transients, stats[2].transients ) );
		Check( stats[3].passes == stats[1].passes && stats[3].transients == stats[1].transients, "resolve: under r_taaVisualize nothing is sharpened" );
		Check( !d3d12Sharpen::Active( none ) && d3d12Sharpen::Active( half ), "resolve: 0 is off" );
		postProcessSettings_t noTaa = half;
		noTaa.antiAliasing = antiAliasing_t::NONE;
		Check( !d3d12Sharpen::Active( noTaa ), "resolve: nothing without TAA" );
	}
	{
		const renderRect_t input = { 0, 0, HALF, HALF };
		const uint32 samples = R_TaaUpscaleSamples( 8, HALF, HALF, SIZE, SIZE );
		std::array<std::vector<uint32>, 2> frames;
		std::array<std::vector<uint64>, 2> histories;
		for ( size_t i = 0; i < frames.size(); i++ ) {
			const auto history = newHistory();
			for ( uint32 sequence = 0; sequence < 3 * samples; sequence++ ) {
				columns( HALF / 2 );
				resolve( *history, ( i == 0 ) ? none : full, sequence, samples, input, whole );
			}
			frames[i] = shown();
			if ( const idD3D12TaaHistory::latest_t * latest = history->Latest( 0 ) ) {
				d3d12PooledResource_t & color = *latest->color.pooled;
				histories[i] = ReadTexels<uint64>( gpu, *color.resource.Get(), color.states[0] );
				fixture.Bind();
			}
		}
		Check( !histories[0].empty() && histories[0] == histories[1], "resolve: TAA's history stays unsharpened" );
		int changed = 0;
		int wrong = ( frames[0].empty() || frames[0].size() != frames[1].size() ) ? 1 : 0;
		for ( int row = 0; row < SIZE && wrong == 0; row++ ) {
			for ( int column = 0; column < SIZE; column++ ) {
				const size_t i = static_cast<size_t>( row ) * SIZE + column;
				if ( column < HALF - 3 || column >= HALF + 3 ) {
					wrong += ( frames[0][i] != frames[1][i] ) ? 1 : 0;
				} else if ( row >= HALF && column >= HALF ) {
					changed += ( frames[0][i] != frames[1][i] ) ? 1 : 0;
				}
			}
		}
		Check( wrong == 0 && changed > 0, va( "resolve: under TAAU the sharpen fills the output's rectangle, %d texels off the edge differ, %d "
											  "about it beyond the drawn rectangle",
											  wrong, changed ) );
	}
	gpu.WaitIdle();
	CheckNoLayerErrors( gpu );
}

#if defined( USE_FSR )
/*
	FSR (R13) in the resolve on the 64 x 64 scene, read from the tonemapped output (CLAMP at exposure 1: the sRGB bytes
	of the radiance), with FSR 3 and with Auto where that is another version:

	  upscale    Performance: 32 x 32 drawn at the scene's top left, as CropRenderSize puts it, the rest green; no
	             green reaches the output
	  jitter     an edge through the middle of a drawn pixel, in x and in y, drawn at each frame's jitter: FSR puts
	             the samples on their sides, nearer the analytic step than when the scene is drawn at the jitter turned
	  alpha      the output's is the scene's at the nearest sample (the left half 0.25), not FFX's
	  reset      a new epoch gives the first epoch's frames to the bit; a continued one does not
	  motion     columns (rows) of random greys moved 3 pixels right (up) with GB2 saying so: nearer the moved
	             frame than with GB2 saying the other way
	  reactive   the responsive mask on the left half at fsrReactive 1: a change there takes more of the new frame
	             than on the right
	  quiet      FFX's checks and the debug layer say nothing
*/
void Fsr( idTestGpu & gpu ) {
	constexpr int SIZE = idTestCopies::SIZE;
	constexpr int HALF = SIZE / 2;
	constexpr float LO = 0.2f;
	constexpr float HI = 0.8f;
	idTestCopies fixture( gpu );
	if ( !fixture.Ready() ) {
		return;
	}
	const idD3D12ComputeRootSignature computeRoot( gpu.device, gpu.library );
	idD3D12ResourcePool pool( gpu.device, gpu.graveyard, gpu.srvPool, gpu.rtvPool );
	idD3D12RenderGraph graph( gpu.device, gpu, gpu.barriers, pool, gpu.srvPool, gpu.rtvPool, fixture.constants, computeRoot );
	// what the context's List() gives a list, after FFX's own heaps and root signature
	graph.SetListBindings( [&fixture]( ID3D12GraphicsCommandList4 & ) { fixture.Bind(); } );
	idD3D12HdrPipeline hdr( gpu.device, gpu, computeRoot, fixture.passes, gpu.samplers, gpu.srvPool );
	hdr.CreateDefaults();
	fixture.Bind();
	fixture.scene.EnsureHdr( gpu.barriers, gpu );
	if ( !Check( computeRoot.Get() && fixture.scene.Color( true ).resource && hdr.FsrReady(), "the compute root signature, the HDR scene and FSR's "
																							  "passes" )
		|| !Check( fixture.scene.EnsureGBuffer(), "the G-buffer's surfaces" ) ) {
		return;
	}
	idD3D12Fsr fsr( gpu.device );
	if ( !Check( fsr.Available(), fsr.Status().c_str() ) ) {
		return;
	}
	const uint32 messagesBefore = idD3D12Fsr::Messages();

	using grey_t = std::function<float( int column, int row )>;
	// a grey (and alpha, else 1) per pixel of rect, of the pixel's place in it, green elsewhere: a clear per rectangle of one value
	const auto fill = [&]( const renderRect_t & rect, const grey_t & grey, const grey_t & alpha = {} ) {
		fixture.Bind();
		idD3D12SceneTarget::surface_t & scene = fixture.scene.Color( true );
		gpu.barriers.Transition( *scene.resource.Get(), scene.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		idD3D12SceneTarget::surface_t & depthSurface = fixture.scene.Depth();
		gpu.barriers.Transition( *depthSurface.resource.Get(), depthSurface.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
		gpu.barriers.Flush();
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv = fixture.scene.Rtv( false, true );
		const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
		gpu.List().ClearRenderTargetView( rtv, green, 0, nullptr );
		std::vector<std::array<float, 2>> values( static_cast<size_t>( rect.width ) * rect.height );
		for ( int row = 0; row < rect.height; row++ ) {
			for ( int column = 0; column < rect.width; column++ ) {
				values[static_cast<size_t>( row ) * rect.width + column] = { grey( column, row ), alpha ? alpha( column, row ) : 1.0f };
			}
		}
		std::vector<bool> done( values.size() );
		const auto at = [&]( int column, int row ) { return static_cast<size_t>( row ) * rect.width + column; };
		for ( int row = 0; row < rect.height; row++ ) {
			for ( int column = 0; column < rect.width; column++ ) {
				if ( done[at( column, row )] ) {
					continue;
				}
				const std::array<float, 2> v = values[at( column, row )];
				int right = column + 1;
				while ( right < rect.width && !done[at( right, row )] && values[at( right, row )] == v ) {
					right++;
				}
				int top = row + 1;
				for ( bool same = true; same && top < rect.height; ) {
					for ( int c = column; c < right && same; c++ ) {
						same = !done[at( c, top )] && values[at( c, top )] == v;
					}
					top += same ? 1 : 0;
				}
				for ( int r = row; r < top; r++ ) {
					for ( int c = column; c < right; c++ ) {
						done[at( c, r )] = true;
					}
				}
				const D3D12_RECT box = { rect.x + column, rect.y + row, rect.x + right, rect.y + top };
				const float rgba[4] = { v[0], v[0], v[0], v[1] };
				gpu.List().ClearRenderTargetView( rtv, rgba, 1, &box );
			}
		}
		gpu.List().ClearDepthStencilView( fixture.scene.Dsv(), D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr );
	};
	// GB2's motion and GB3's alpha (drawn) over the whole scene
	const auto gbuffer = [&]( float motionX, float motionY ) {
		const auto rtvs = fixture.scene.GBufferRtvs();
		for ( const size_t target : { size_t( 2 ), size_t( 3 ) } ) {
			idD3D12SceneTarget::surface_t & surface = fixture.scene.GBuffer( target );
			gpu.barriers.Transition( *surface.resource.Get(), surface.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		gpu.barriers.Flush();
		const float motion[4] = { motionX, motionY, 0.0f, 0.0f };
		const float albedo[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( rtvs[2], motion, 0, nullptr );
		gpu.List().ClearRenderTargetView( rtvs[3], albedo, 0, nullptr );
	};
	const renderRect_t whole = { 0, 0, SIZE, SIZE };
	idD3D12SceneTarget::surface_t & output = fixture.scene.Color();
	const idD3D12Fsr::version_t * version = nullptr;
	const auto resolve = [&]( const postProcessSettings_t & settings, const rtView_t & view, const renderRect_t & viewport, bool responsive = false ) {
		gpu.barriers.Transition( *output.resource.Get(), output.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		gpu.barriers.Flush();
		const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
		gpu.List().ClearRenderTargetView( fixture.scene.Rtv( false ), grey, 0, nullptr );
		const d3d12FsrInput_t input = { fsr, view, std::nullopt, responsive, false, whole };
		return fsr.Prepare( view.eye, SIZE, SIZE, version, true, gpu.PendingFence() )
			&& hdr.Resolve( graph, fixture.scene, settings, viewport, 1.0f, hdrExposureStep_t(), nullptr, &input, nullptr );
	};
	// the output's linear greys (red), GL's rows
	const auto shown = [&]() {
		const std::vector<uint32> texels = fixture.Read( *output.resource.Get(), output.state );
		fixture.Bind();
		std::vector<float> greys;
		for ( const uint32 texel : texels ) {
			greys.push_back( static_cast<float>( SrgbDecodeRef( static_cast<double>( texel & 0xFF ) / 255.0 ) ) );
		}
		return std::make_pair( texels, greys );
	};
	const auto view = []( uint32 epoch, uint32 sequence, uint32 phases ) {
		rtView_t v;
		for ( int i = 0; i < 4; i++ ) {
			v.worldToClip[i][i] = 1.0f;
			v.prevWorldToClip[i][i] = 1.0f;
		}
		// GL's infinite projection of 90 degrees, near 3
		v.viewToClip[0] = 1.0f;
		v.viewToClip[5] = 1.0f;
		v.viewToClip[10] = -0.999f;
		v.viewToClip[11] = -1.0f;
		v.viewToClip[14] = -6.0f;
		v.frameMs = 1000.0f / 60.0f;
		v.taaEpoch = epoch;
		v.taaSequence = sequence;
		const std::array<float, 2> jitter = R_FsrJitter( sequence, phases );
		v.jitter[0] = jitter[0];
		v.jitter[1] = jitter[1];
		return v;
	};
	// a grey per column (row) from a hash, 0.1 to 0.8
	const auto random = []( int i ) { return 0.1f + 0.7f * static_cast<float>( ( static_cast<uint32>( i + 64 ) * 2654435761u ) >> 24 ) / 255.0f; };

	postProcessSettings_t settings;
	settings.hdr = true;
	settings.antiAliasing = antiAliasing_t::FSR;
	settings.autoExposure = false;
	settings.exposureCompensation = 0.0f;
	settings.tonemapper = hdrTonemapper_t::CLAMP;
	settings.dither = false;
	settings.bloomQuality = 0;
	settings.localExposure = false;
	settings.fsrSharpness = 0.0f;
	settings.fsrReactive = 1.0f;
	std::vector<const idD3D12Fsr::version_t *> versions = { fsr.Pick( fsrVersion_t::FSR3 ) };
	if ( fsr.Newest() != fsr.Pick( fsrVersion_t::FSR3 ) ) {
		versions.push_back( nullptr );
	}
	uint32 epoch = 1;
	for ( const idD3D12Fsr::version_t * pick : versions ) {
		version = pick;
		if ( !fsr.Prepare( 0, SIZE, SIZE, version, true, gpu.PendingFence() ) ) {
			Check( gpu.device.Features().warp, va( "%s: a context", ( version != nullptr ) ? version->name.c_str() : "Auto" ) );
			printf( "  FFX makes this device no context: nothing run\n" );
			break;
		}
		const idStr running = fsr.Running( 0 );
		Check( version == nullptr || running.Icmpn( va( "FSR %d.", version->number[0] ), 6 ) == 0, va( "%s runs %s", ( version != nullptr ) ? version->name.c_str() : "Auto", running.c_str() ) );

		// upscale and jitter: Performance, the edges at 16.5 drawn pixels, 33 output pixels
		{
			const renderRect_t input = { 0, HALF, HALF, HALF };
			const uint32 phases = R_FsrJitterPhases( HALF, SIZE );
			const auto checker = []( float x, float y ) { return ( ( x < 16.5f ) == ( y < 16.5f ) ) ? LO : HI; };
			std::array<float, 2> errors = {};
			int greens = 0;
			for ( int turned = 0; turned < 2; turned++ ) {
				const float sign = turned ? -1.0f : 1.0f;
				float error = 0.0f;
				int measured = 0;
				epoch++;
				for ( uint32 sequence = 0; sequence < 3 * phases + 4; sequence++ ) {
					const rtView_t v = view( epoch, sequence, phases );
					fill( input, [&]( int column, int row ) {
						return checker( static_cast<float>( column ) + 0.5f - sign * v.jitter[0], static_cast<float>( row ) + 0.5f - sign * v.jitter[1] );
					} );
					if ( !Check( resolve( settings, v, input ), "upscale: the resolve ran" ) ) {
						break;
					}
					if ( sequence < 3 * phases ) {
						continue;
					}
					const auto [texels, greys] = shown();
					for ( int row = 4; row < SIZE - 4 && !greys.empty(); row++ ) {
						for ( int column = 4; column < SIZE - 4; column++ ) {
							const uint32 texel = texels[static_cast<size_t>( row ) * SIZE + column];
							const int r = static_cast<int>( texel & 0xFF );
							const int g = static_cast<int>( ( texel >> 8 ) & 0xFF );
							greens += ( g > r + 8 ) ? 1 : 0;
							const bool nearX = column >= HALF - 5 && column < HALF + 5;
							const bool nearY = row >= HALF - 5 && row < HALF + 5;
							if ( nearX != nearY ) {
								const float expected = checker( ( static_cast<float>( column ) + 0.5f ) * 0.5f, ( static_cast<float>( row ) + 0.5f ) * 0.5f );
								error += idMath::Fabs( greys[static_cast<size_t>( row ) * SIZE + column] - expected );
								measured++;
							}
						}
					}
				}
				errors[turned] = error / static_cast<float>( Max( measured, 1 ) );
			}
			Check( greens == 0, va( "upscale: %d green texels: the drawn rectangle alone is read", greens ) );
			Check( errors[0] < 0.5f * errors[1], va( "jitter: the edges are %g off, drawn at the jitter turned %g", errors[0], errors[1] ) );
			printf( "  %s jitter: the edges %g off, at the jitter turned %g\n", running.c_str(), errors[0], errors[1] );
		}

		// alpha: the scene's at the nearest sample, the drawn left half 0.25 (64 in the output's byte)
		{
			const renderRect_t input = { 0, HALF, HALF, HALF };
			const uint32 phases = R_FsrJitterPhases( HALF, SIZE );
			epoch++;
			bool ran = true;
			for ( uint32 sequence = 0; sequence < 4 && ran; sequence++ ) {
				fill( input, []( int, int ) { return 0.5f; }, []( int column, int ) { return ( column < HALF / 2 ) ? 0.25f : 1.0f; } );
				ran = Check( resolve( settings, view( epoch, sequence, phases ), input ), "alpha: the resolve ran" );
			}
			int wrong = 0;
			const std::vector<uint32> texels = ran ? shown().first : std::vector<uint32>();
			for ( size_t i = 0; i < texels.size(); i++ ) {
				const int expected = ( static_cast<int>( i % SIZE ) < HALF ) ? 64 : 255;
				wrong += ( std::abs( static_cast<int>( texels[i] >> 24 ) - expected ) > 1 ) ? 1 : 0;
			}
			Check( ran && wrong == 0, va( "alpha: %d texels of the output not the scene's", wrong ) );
		}

		// reset: two epochs of a still checker at Native AA
		{
			const uint32 phases = R_FsrJitterPhases( SIZE, SIZE );
			const auto run = [&]( uint32 runEpoch, uint32 first, uint32 count ) {
				std::vector<std::vector<uint32>> frames;
				for ( uint32 sequence = first; sequence < first + count; sequence++ ) {
					const rtView_t v = view( runEpoch, sequence, phases );
					fill( whole, [&]( int column, int row ) {
						const float x = static_cast<float>( column ) + 0.5f - v.jitter[0];
						const float y = static_cast<float>( row ) + 0.5f - v.jitter[1];
						return ( ( x < 30.3f ) == ( y < 40.6f ) ) ? LO : HI;
					} );
					frames.push_back( resolve( settings, v, whole ) ? shown().first : std::vector<uint32>() );
				}
				return frames;
			};
			const std::vector<std::vector<uint32>> once = run( ++epoch, 0, 16 );
			const std::vector<std::vector<uint32>> twice = run( ++epoch, 0, 16 );
			const std::vector<std::vector<uint32>> continued = run( epoch, 16, 1 );
			int differ = 0;
			for ( size_t i = 0; i < once.size(); i++ ) {
				differ += ( once[i].empty() || once[i] != twice[i] ) ? 1 : 0;
			}
			Check( differ == 0, va( "reset: %d of 16 frames of a new epoch are not the first epoch's to the bit", differ ) );
			Check( !continued[0].empty() && continued[0] != once[0], "reset: a continued epoch is not a fresh one" );
			// frames FSR did not see (TAA ran, or nothing): the epoch is the same, the sequence skips
			const std::vector<std::vector<uint32>> skipped = run( epoch, 40, 1 );
			Check( !skipped[0].empty() && skipped[0] == run( ++epoch, 40, 1 )[0], "reset: a sequence that skips starts the history again" );
		}

		// motion: bands of 4 random greys moved 3 pixels a frame for 4 frames, GB2 saying so or the other way
		{
			const uint32 phases = R_FsrJitterPhases( SIZE, SIZE );
			constexpr int MOVES = 4;
			std::array<std::array<float, 2>, 2> errors = {}; // [axis][wrong]
			std::array<float, 2> still = {};
			for ( int axis = 0; axis < 2; axis++ ) {
				for ( int wrong = 0; wrong < 2; wrong++ ) {
					epoch++;
					const auto pattern = [&]( int shift ) {
						return grey_t( [=]( int column, int row ) {
							const int at = ( axis == 0 ? column : row ) - shift + 64;
							return random( at / 4 );
						} );
					};
					// the output's mean distance from pattern( shift ) inside a margin
					const auto error = [&]( const std::vector<float> & greys, int shift ) {
						float sum = greys.empty() ? 1.0f : 0.0f;
						for ( int row = 6; row < SIZE - 6 && !greys.empty(); row++ ) {
							for ( int column = 6; column < SIZE - 6; column++ ) {
								sum += idMath::Fabs( greys[static_cast<size_t>( row ) * SIZE + column] - pattern( shift )( column, row ) )
									/ static_cast<float>( ( SIZE - 12 ) * ( SIZE - 12 ) );
							}
						}
						return sum;
					};
					for ( uint32 sequence = 0; sequence < 2 * phases; sequence++ ) {
						rtView_t v = view( epoch, sequence, phases );
						v.gbuffer = true;
						fill( whole, pattern( 0 ) );
						gbuffer( 0.0f, 0.0f );
						resolve( settings, v, whole );
					}
					still[axis] = wrong ? still[axis] : error( shown().second, 0 );
					const float motion = wrong ? -3.0f : 3.0f;
					std::vector<float> greys;
					for ( int move = 1; move <= MOVES; move++ ) {
						rtView_t v = view( epoch, 2 * phases + move - 1, phases );
						v.gbuffer = true;
						fill( whole, pattern( 3 * move ) );
						gbuffer( axis == 0 ? motion : 0.0f, axis == 1 ? motion : 0.0f );
						const bool ran = resolve( settings, v, whole );
						greys = ( ran && move == MOVES ) ? shown().second : std::vector<float>();
					}
					errors[axis][wrong] = error( greys, 3 * MOVES );
				}
				Check( errors[axis][0] < 0.5f * errors[axis][1], va( "motion: moved %s, %g off; GB2 the other way %g", axis ? "up" : "right", errors[axis][0], errors[axis][1] ) );
			}
			printf( "  %s motion: right %g off (GB2 the other way %g, still %g), up %g (%g, %g)\n", running.c_str(), errors[0][0], errors[0][1],
				still[0], errors[1][0], errors[1][1], still[1] );
		}

		// reactive: columns of 0.1, 0.5 and 0.9, then the middle ones 0.65, the mask on the left half
		{
			const uint32 phases = R_FsrJitterPhases( SIZE, SIZE );
			const auto cycle = []( float middle ) {
				return grey_t( [middle]( int column, int ) { return ( column % 3 == 0 ) ? 0.1f : ( ( column % 3 == 1 ) ? middle : 0.9f ); } );
			};
			const auto frame = [&]( float middle, uint32 sequence ) {
				fill( whole, cycle( middle ) );
				const D3D12_RECT all = { 0, 0, SIZE, SIZE };
				const D3D12_RECT left = { 0, 0, HALF, SIZE };
				gpu.List().ClearDepthStencilView( fixture.scene.Dsv(), D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 1, &all );
				gpu.List().ClearDepthStencilView( fixture.scene.Dsv(), D3D12_CLEAR_FLAG_STENCIL, 1.0f, D3D12_TAA_RESPONSIVE_STENCIL, 1, &left );
				return resolve( settings, view( epoch, sequence, phases ), whole, true );
			};
			epoch++;
			for ( uint32 sequence = 0; sequence < 2 * phases; sequence++ ) {
				frame( 0.5f, sequence );
			}
			const std::vector<float> before = shown().second;
			frame( 0.65f, 2 * phases );
			const std::vector<float> after = shown().second;
			std::array<float, 2> taken = {}; // left, right: the mean of the step the middle columns took
			std::array<int, 2> counts = {};
			for ( int row = 4; row < SIZE - 4 && !before.empty() && !after.empty(); row++ ) {
				for ( int column = 4; column < SIZE - 4; column++ ) {
					if ( column % 3 != 1 || ( column >= HALF - 3 && column < HALF + 3 ) ) {
						continue;
					}
					const size_t i = static_cast<size_t>( row ) * SIZE + column;
					const int side = ( column < HALF ) ? 0 : 1;
					taken[side] += ( after[i] - before[i] ) / Max( 0.65f - before[i], 0.01f );
					counts[side]++;
				}
			}
			for ( int side = 0; side < 2; side++ ) {
				taken[side] /= static_cast<float>( Max( counts[side], 1 ) );
			}
			// FSR 4 needs no reactive mask (AMD): 4.1.2 takes the same step with it
			Check( counts[0] > 0 && ( running.Icmpn( "FSR 4", 5 ) == 0 || taken[0] > taken[1] + 0.1f ), va( "reactive: the masked middle columns "
																											"take %g of their step, the others %g",
																											taken[0], taken[1] ) );
			printf( "  %s reactive: masked %g of the step, unmasked %g\n", running.c_str(), taken[0], taken[1] );
		}
		gpu.WaitIdle();
		fixture.Bind();
	}
	gpu.WaitIdle();
	fsr.Retire( gpu.WaitedFence() );
	Check( idD3D12Fsr::Messages() == messagesBefore, va( "FFX's checks said %u things", idD3D12Fsr::Messages() - messagesBefore ) );
	CheckNoLayerErrors( gpu );
}
#endif

/*
	TAA's jitter on the CPU: Halton(2,3) from index 1, its cycle, the shift of a projected point by the jittered
	matrix, the sample a pixel's centre shows, and NRD's cameraJitter of it (its uv counts down; a grid's texels).
*/
void Test_TaaJitter() {
	Check( R_Halton( 1, 2 ) == 0.5f && R_Halton( 2, 2 ) == 0.25f && R_Halton( 3, 2 ) == 0.75f && idMath::Fabs( R_Halton( 1, 3 ) - 1.0f / 3.0f ) < 1e-7f
			&& idMath::Fabs( R_Halton( 5, 3 ) - 7.0f / 9.0f ) < 1e-6f,
		"Halton(2,3)" );
	const std::array<float, 2> first = R_TaaJitter( 0, 8 );
	Check( first[0] == 0.0f && idMath::Fabs( first[1] + 1.0f / 6.0f ) < 1e-6f, "the first sample is Halton's index 1" );
	Check( R_TaaJitter( 8, 8 ) == first && R_TaaJitter( 5, 1 ) == first, "8 samples repeat, 1 is fixed" );
	float mean[2] = {};
	bool inside = true;
	for ( uint32 i = 0; i < 8; i++ ) {
		const std::array<float, 2> jitter = R_TaaJitter( i, 8 );
		for ( int axis = 0; axis < 2; axis++ ) {
			mean[axis] += jitter[axis] / 8.0f;
			inside = inside && jitter[axis] >= -0.5f && jitter[axis] < 0.5f;
		}
	}
	Check( inside && idMath::Fabs( mean[0] ) < 0.1f && idMath::Fabs( mean[1] ) < 0.1f, va( "a cycle lies in the pixel about its centre (mean %g %g)", mean[0], mean[1] ) );

	constexpr int WIDTH = 1280;
	constexpr int HEIGHT = 720;
	const idRenderMatrix projection( 0.75f, 0.0f, 0.1f, 0.0f, 0.0f, 1.3f, -0.05f, 0.0f, 0.0f, 0.0f, -1.0f, -6.0f, 0.0f, 0.0f, -1.0f, 0.0f );
	const std::array<float, 2> jitter = R_TaaJitter( 3, 8 );
	const std::array<float, 2> clip = R_TaaJitterClip( jitter, WIDTH, HEIGHT );
	idRenderMatrix jittered;
	idRenderMatrix::Jitter( projection, clip[0], clip[1], jittered );
	const idVec4 point( 12.0f, -7.0f, -40.0f, 1.0f );
	idVec4 plain;
	idVec4 moved;
	projection.TransformPoint( point, plain );
	jittered.TransformPoint( point, moved );
	// window pixels, GL's: +y up
	const idVec2 at( ( plain.x / plain.w * 0.5f + 0.5f ) * WIDTH, ( plain.y / plain.w * 0.5f + 0.5f ) * HEIGHT );
	const idVec2 jitteredAt( ( moved.x / moved.w * 0.5f + 0.5f ) * WIDTH, ( moved.y / moved.w * 0.5f + 0.5f ) * HEIGHT );
	const idVec2 shift = jitteredAt - at;
	Check( idMath::Fabs( shift.x - jitter[0] ) < 2e-3f && idMath::Fabs( shift.y - jitter[1] ) < 2e-3f && moved.w == plain.w,
		va( "the jittered matrix moves a point by the jitter in pixels (%s, not %g %g)", shift.ToString( 4 ), jitter[0], jitter[1] ) );
	// a pixel's centre shows the point that lies there less the jitter; NRD's uv counts down
	const idVec2 seen = at - jitteredAt;
	for ( const uint32 stride : { 1u, 2u } ) {
		const std::array<float, 2> nrd = D3D12_NrdCameraJitter( jitter.data(), stride );
		Check( idMath::Fabs( nrd[0] - seen.x / stride ) < 2e-3f && idMath::Fabs( nrd[1] + seen.y / stride ) < 2e-3f,
			va( "NRD's cameraJitter of stride %u (%g %g) is the sample's offset in its uv (%g %g)", stride, nrd[0], nrd[1], seen.x / stride,
				-seen.y / stride ) );
	}
	Check( R_TaaUpscaleSamples( 8, 1280, 720, 1280, 720 ) == 8 && R_TaaUpscaleSamples( 8, 640, 360, 1280, 720 ) == 32
			&& R_TaaUpscaleSamples( 8, 960, 720, 1280, 720 ) == 11 && R_TaaUpscaleSamples( 32, 320, 180, 1280, 720 ) == 64,
		"TAAU's cycle: the samples times the areas' ratio, rounded up, at most 64" );
	Check( R_TaaLodBias( 1280, 720, 1280, 720 ) == 0.0f && R_TaaLodBias( 640, 360, 1280, 720 ) == -1.0f && R_TaaLodBias( 960, 720, 1280, 720 ) == -0.25f
			&& R_TaaLodBias( 320, 180, 1280, 720 ) == -2.0f && R_TaaLodBias( 160, 90, 1280, 720 ) == -2.0f,
		"TAAU's LOD bias: log2 of the scale in quarter mips, 0 to -2" );
	constexpr float NONE[2] = { 0.0f, 0.0f };
	const std::array<float, 2> none = D3D12_NrdCameraJitter( NONE, 2 );
	Check( none[0] == 0.0f && !std::signbit( none[0] ) && none[1] == 0.0f && !std::signbit( none[1] ), "no jitter is +0 for NRD, as before TAA" );
}

// FSR's presets on the CPU (FsrQueries holds them to FFX's own answers): the render sizes at 720p and 4K, the jitter's
// phases, 8 times the ratio squared, its cycle about the pixel's centre with y up, and the LOD bias.
void Test_FsrPresets() {
	struct preset_t {
		fsrQuality_t quality;
		float ratio;
		std::array<int, 2> at720;
		std::array<int, 2> at2160;
		uint32 phases; // at 720p
		float lodBias; // at 720p
	};
	constexpr preset_t PRESETS[] = {
		{ fsrQuality_t::NATIVE_AA, 1.0f, { 1280, 720 }, { 3840, 2160 }, 8, -1.0f },
		{ fsrQuality_t::QUALITY, 1.5f, { 853, 480 }, { 2560, 1440 }, 18, -1.5f },
		{ fsrQuality_t::BALANCED, 1.7f, { 752, 423 }, { 2258, 1270 }, 23, -1.75f },
		{ fsrQuality_t::PERFORMANCE, 2.0f, { 640, 360 }, { 1920, 1080 }, 32, -2.0f },
		{ fsrQuality_t::ULTRA_PERFORMANCE, 3.0f, { 426, 240 }, { 1280, 720 }, 72, -2.5f },
	};
	for ( const preset_t & preset : PRESETS ) {
		const std::array<int, 2> at720 = R_FsrRenderSize( preset.quality, 1280, 720 );
		const std::array<int, 2> at2160 = R_FsrRenderSize( preset.quality, 3840, 2160 );
		const uint32 phases = R_FsrJitterPhases( at720[0], 1280 );
		const float lodBias = R_FsrLodBias( at720[0], 1280 );
		Check( R_FsrRatio( preset.quality ) == preset.ratio && at720 == preset.at720 && at2160 == preset.at2160 && phases == preset.phases
				&& lodBias == preset.lodBias,
			va( "preset %d: ratio %g, %d x %d and %d x %d, %u phases, LOD bias %g", static_cast<int>( preset.quality ),
				R_FsrRatio( preset.quality ), at720[0], at720[1], at2160[0], at2160[1], phases, lodBias ) );
	}
	Check( R_FsrLodBias( 100, 3840 ) == -3.0f, "the LOD bias stops at -3" );
	const std::array<float, 2> first = R_FsrJitter( 0, 8 );
	Check( first[0] == 0.0f && idMath::Fabs( first[1] - ( 0.5f - 1.0f / 3.0f ) ) < 1e-6f, "the first sample is Halton's index 1, its y turned up" );
	Check( R_FsrJitter( 18, 18 ) == R_FsrJitter( 0, 18 ) && R_FsrJitter( 5, 1 ) == first, "the phases repeat, 1 is fixed" );
	for ( const uint32 phases : { 8u, 18u, 23u, 32u, 72u } ) {
		float mean[2] = {};
		bool inside = true;
		for ( uint32 i = 0; i < phases; i++ ) {
			const std::array<float, 2> jitter = R_FsrJitter( i, phases );
			for ( int axis = 0; axis < 2; axis++ ) {
				mean[axis] += jitter[axis] / static_cast<float>( phases );
				inside = inside && jitter[axis] > -0.5f && jitter[axis] < 0.5f;
			}
		}
		Check( inside && idMath::Fabs( mean[0] ) < 0.1f && idMath::Fabs( mean[1] ) < 0.1f, va( "a cycle of %u lies in the pixel about its centre "
																							   "(mean %g %g)",
																							   phases, mean[0], mean[1] ) );
	}
}

// White balance and grading are skipped at their neutral values; a warm white is made neutral by cooling.
void Test_HdrSettings() {
	const d3d12LutParms_t neutral = D3D12_LutParms( postProcessSettings_t() );
	Check( neutral.encoding[2] == 0.0f && neutral.encoding[3] == 0.0f, "the default settings skip white balance and grading" );
	Check( neutral.options[2] == static_cast<float>( hdrTonemapper_t::AGX ), "AgX by default" );
	const std::array<std::array<float, 3>, 3> same = D3D12_WhiteBalance( 6500.0f, 0.0f );
	float off = 0.0f;
	for ( int i = 0; i < 3; i++ ) {
		for ( int j = 0; j < 3; j++ ) {
			off = Max( off, idMath::Fabs( same[i][j] - ( ( i == j ) ? 1.0f : 0.0f ) ) );
		}
	}
	Check( off < 1e-5f, va( "6500 K, tint 0 is the identity (%g)", off ) );
	const auto applied = []( const std::array<std::array<float, 3>, 3> & m ) {
		return idVec3( m[0][0] + m[0][1] + m[0][2], m[1][0] + m[1][1] + m[1][2], m[2][0] + m[2][1] + m[2][2] );
	};
	const idVec3 warm = applied( D3D12_WhiteBalance( 3000.0f, 0.0f ) );
	const idVec3 cool = applied( D3D12_WhiteBalance( 10000.0f, 0.0f ) );
	Check( warm.z > warm.x && cool.x > cool.z, va( "3000 K cools white (%s), 10000 K warms it (%s)", warm.ToString( 3 ), cool.ToString( 3 ) ) );
	postProcessSettings_t graded;
	graded.global.saturation.w = 0.5f;
	graded.shadows.gain.x = 2.0f;
	const d3d12LutParms_t parms = D3D12_LutParms( graded );
	Check( parms.encoding[3] == 1.0f && parms.grade[0][3] == 0.5f && parms.grade[3][0] == 2.0f && parms.grade[8][0] == 1.0f,
		"the global saturation multiplies each range's, a range's gain stays its own" );
	Check( d3d12Lut::Value( 17.0f / 31.0f ) > 0.9999f && d3d12Lut::Value( 17.0f / 31.0f ) < 1.0001f, "1.0 lies on texel 17" );
	Check( idMath::Fabs( d3d12Lut::Coordinate( d3d12Lut::Value( 0.3f ) ) - 0.3f ) < 1e-5f, "Coordinate inverts Value" );
}

#if defined( USE_NRD )
// The library the build made: its version, the encodings our guides pack, the register layout of its DXIL and the
// DXIL itself, signed by dxil.dll, for the three denoisers the ray traced passes use.
void Test_NrdLibrary() {
	const nrd::LibraryDesc * library = nrd::GetLibraryDesc();
	if ( !Check( library != nullptr, "NRD's library desc" ) ) {
		return;
	}
	Check( library->versionMajor == 4 && library->versionMinor == 18 && library->versionBuild == 0,
		va( "NRD 4.18.0 (%u.%u.%u)", library->versionMajor, library->versionMinor, library->versionBuild ) );
	Check( library->normalEncoding == nrd::NormalEncoding::R10_G10_B10_A2_UNORM, "normals in R10G10B10A2, with a material ID" );
	Check( library->roughnessEncoding == nrd::RoughnessEncoding::LINEAR, "linear roughness" );

	const nrd::DenoiserDesc denoisers[] = {
		{ 0, nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY },
		{ 1, nrd::Denoiser::REBLUR_SPECULAR },
		{ 2, nrd::Denoiser::REBLUR_DIFFUSE_SH },
	};
	nrd::InstanceCreationDesc creation = {};
	creation.denoisers = denoisers;
	creation.denoisersNum = static_cast<uint32_t>( std::size( denoisers ) );
	nrd::Instance * instance = nullptr;
	if ( !Check( nrd::CreateInstance( creation, instance ) == nrd::Result::SUCCESS && instance != nullptr, "an instance of SIGMA and REBLUR" ) ) {
		return;
	}
	const nrd::InstanceDesc & desc = *nrd::GetInstanceDesc( *instance );
	Check( desc.resourcesSpaceIndex == 0 && desc.constantBufferAndSamplersSpaceIndex == 1 && desc.constantBufferRegisterIndex == 0 && desc.samplersBaseRegisterIndex == 0 && desc.resourcesBaseRegisterIndex == 0, "the register layout of NRD.hlsli" );
	Check( desc.samplersNum == 2, va( "two samplers (%u)", desc.samplersNum ) );
	Check( desc.pipelinesNum > 0 && desc.permanentPoolSize > 0 && desc.transientPoolSize > 0,
		va( "pipelines %u, permanent %u, transient %u", desc.pipelinesNum, desc.permanentPoolSize, desc.transientPoolSize ) );
	int unsigned_ = 0;
	for ( uint32_t i = 0; i < desc.pipelinesNum; i++ ) {
		const nrd::PipelineDesc & pipeline = desc.pipelines[i];
		const nrd::ComputeShaderDesc & dxil = pipeline.computeShaderDXIL;
		if ( dxil.bytecode == nullptr || dxil.size == 0 || !D3D12_DxilSigned( std::span<const byte>( static_cast<const byte *>( dxil.bytecode ), static_cast<size_t>( dxil.size ) ) ) ) {
			unsigned_++;
		}
		Check( pipeline.resourceRangesNum <= 2, va( "%s: at most an SRV and a UAV range", pipeline.shaderIdentifier ) );
	}
	Check( unsigned_ == 0, va( "every pipeline has signed DXIL (%d without)", unsigned_ ) );
	nrd::DestroyInstance( *instance );
}
#endif

template<void ( *RULE )( idTestGpu & )>
void OnWarp() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateWarp( 16 << 20 ) ) {
		RULE( *gpu );
	}
}

template<void ( *RULE )( idTestGpu & )>
void OnGpu() {
	if ( const std::unique_ptr<idTestGpu> gpu = CreateHardware( 16 << 20 ) ) {
		RULE( *gpu );
	}
}

// The rule with enhanced barriers (r_d3d12EnhancedBarriers) where the device has them: the same results.
template<void ( *RULE )( idTestGpu & )>
void Enhanced( idTestGpu & gpu ) {
	gpu.device.SetEnhancedBarriers( true );
	gpu.barriers.SetEnhanced( gpu.device.EnhancedBarriers() );
	printf( "  %s barriers\n", gpu.barriers.Enhanced() ? "enhanced" : "legacy (no enhanced ones)" );
	RULE( gpu );
}

// The rule with the graph's transients placed in heaps (r_d3d12GraphAliasing) where the device can: the same results.
template<void ( *RULE )( idTestGpu & )>
void Aliased( idTestGpu & gpu ) {
	gpu.device.SetGraphAliasing( 1 );
	printf( "  %s\n", gpu.device.HeapsByKind() ? "placed transients, heaps by kind" : "placed transients" );
	RULE( gpu );
}

// The rule with the transients in heaps by kind (r_d3d12GraphAliasing 2, as resource heap tier 1 has them).
template<void ( *RULE )( idTestGpu & )>
void ByKind( idTestGpu & gpu ) {
	gpu.device.SetGraphAliasing( 2 );
	RULE( gpu );
}

// The rule with the ray scenes' ASYNC_COMPUTE passes on the compute queue (r_d3d12AsyncCompute): the same results.
template<void ( *RULE )( idTestGpu & )>
void Async( idTestGpu & gpu ) {
	gpu.asyncCompute = true;
	RULE( gpu );
}

// The rule with every texture the GPU writes uncompressed (r_d3d12UncompressedTargets): decaying states, same results.
template<void ( *RULE )( idTestGpu & )>
void Uncompressed( idTestGpu & gpu ) {
	gpu.device.SetUncompressedTargets( true );
	RULE( gpu );
}

struct testCase_t {
	const char * name;
	void ( *run )();
};

constexpr testCase_t TESTS[] = {
	{ "VertexCache_HandleOfFrame", Test_VertexCacheHandleOfFrame },
	{ "Ring_Wrap", Test_RingWrap },
	{ "Ring_Release", Test_RingRelease },
	{ "Ring_Full", Test_RingFull },
	{ "Handle_Generations", Test_HandleGenerations },
	{ "Handle_FindDead", Test_HandleFindDead },
	{ "Handle_LowestFree", Test_HandleLowestFree },
	{ "Handle_Clear", Test_HandleClear },
	{ "Handle_Full", Test_HandleFull },
	{ "Handle_FindDuringAdd", Test_HandleFindDuringAdd },
	{ "Warp_StaticBuffer", Test_WarpStaticBuffer },
	{ "Warp_FrameBuffers", Test_WarpFrameBuffers },
	{ "Warp_StaticBufferGrows", Test_WarpStaticBufferGrows },
	{ "Warp_FrameBuffersStaged", Test_WarpFrameBuffersStaged },
	{ "Gpu_FrameBuffersGpuUpload", Test_GpuFrameBuffersGpuUpload },
	{ "Warp_LargeStage", Test_WarpLargeStage },
	{ "Warp_GravesWaitForWaited", Test_WarpGravesWaitForWaited },
	{ "Warp_PagesRetireByWaited", Test_WarpPagesRetireByWaited },
	{ "Format_Table", Test_FormatTable },
	{ "Sampler_Packing", Test_SamplerPacking },
	{ "Sampler_Map", Test_SamplerMap },
	{ "Warp_DescriptorSlots", Test_WarpDescriptorSlots },
	{ "Warp_SamplerSlots", Test_WarpSamplerSlots },
	{ "Warp_TextureFormats", Test_WarpTextureFormats },
	{ "Gpu_TextureFormats", Test_GpuTextureFormats },
	{ "Warp_Borders", Test_WarpBorders },
	{ "Gpu_Borders", Test_GpuBorders },
	{ "Warp_UnalignedBlocks", Test_WarpUnalignedBlocks },
	{ "Gpu_UnalignedBlocks", Test_GpuUnalignedBlocks },
	{ "Warp_CubeFaces", Test_WarpCubeFaces },
	{ "Warp_TextureLevels", Test_WarpTextureLevels },
	{ "Warp_TextureGraves", Test_WarpTextureGraves },
	{ "Dxc_Compile", Test_DxcCompile },
	{ "Hlsl_Bindless", Test_HlslBindless },
	{ "Noise_Table", Test_NoiseTable },
	{ "Hlsl_Entries", Test_HlslEntries },
	{ "Hlsl_SourcesCompile", Test_HlslSourcesCompile },
	{ "Hlsl_ProgramInterfaces", Test_HlslProgramInterfaces },
	{ "Hlsl_ProgramTable", Test_HlslProgramTable },
	{ "Hlsl_SceneDraw", Test_HlslSceneDraw },
	{ "Hlsl_BuildAll", Test_HlslBuildAll },
	{ "Hlsl_TargetMacros", Test_HlslTargetMacros },
	{ "Hlsl_InternalStages", Test_HlslInternalStages },
	{ "Hlsl_Compute", Test_HlslCompute },
	{ "Hlsl_ColorSpace", OnWarp<ColorSpace> },
	{ "Warp_DxcBindless", OnWarp<DxcBindless> },
	{ "Warp_PrebuiltStages", OnWarp<PrebuiltStages> },
	{ "Gpu_DxcBindless", OnGpu<DxcBindless> },
	{ "Pipeline_Blend", Test_PipelineBlend },
	{ "Pipeline_Depth", Test_PipelineDepth },
	{ "Pipeline_Stencil", Test_PipelineStencil },
	{ "Pipeline_Raster", Test_PipelineRaster },
	{ "Pipeline_Inputs", Test_PipelineInputs },
	{ "Pipeline_Normalize", Test_PipelineNormalize },
	{ "Pipeline_DepthBiasTable", Test_DepthBiasTable },
	{ "Pipeline_Journal", Test_PipelineJournal },
	{ "Pipeline_TargetIds", Test_PipelineTargetIds },
	{ "Pipeline_GBufferTargets", Test_PipelineGBufferTargets },
	{ "Warp_Pipelines", Test_WarpPipelines },
	{ "Warp_PipelineWarm", OnWarp<PipelineWarm> },
	{ "Gpu_PipelineWarm", OnGpu<PipelineWarm> },
	{ "Warp_DebugGroups", Test_WarpDebugGroups },
	{ "Warp_Timestamps", OnWarp<Timestamps> },
	{ "Gpu_Timestamps", OnGpu<Timestamps> },
	{ "Warp_PassTimes", OnWarp<PassTimes> },
	{ "Gpu_PassTimes", OnGpu<PassTimes> },
	{ "Warp_RasterGlRows", OnWarp<RasterGlRows> },
	{ "Gpu_RasterGlRows", OnGpu<RasterGlRows> },
	{ "Warp_RasterCull", OnWarp<RasterCull> },
	{ "Gpu_RasterCull", OnGpu<RasterCull> },
	{ "Warp_RasterDepthEqual", OnWarp<RasterDepthEqual> },
	{ "Gpu_RasterDepthEqual", OnGpu<RasterDepthEqual> },
	{ "Warp_RasterDepthOrder", OnWarp<RasterDepthOrder> },
	{ "Gpu_RasterDepthOrder", OnGpu<RasterDepthOrder> },
	{ "Warp_RasterStencilOps", OnWarp<RasterStencilOps> },
	{ "Gpu_RasterStencilOps", OnGpu<RasterStencilOps> },
	{ "Warp_RasterTaaResponsive", OnWarp<RasterTaaResponsive> },
	{ "Gpu_RasterTaaResponsive", OnGpu<RasterTaaResponsive> },
	{ "Warp_RasterDepthBounds", OnWarp<RasterDepthBounds> },
	{ "Gpu_RasterDepthBounds", OnGpu<RasterDepthBounds> },
	{ "Warp_RasterDepthBias", OnWarp<RasterDepthBias> },
	{ "Gpu_RasterDepthBias", OnGpu<RasterDepthBias> },
	{ "Warp_CopyTargets", Test_WarpCopyTargets },
	{ "Warp_CopyColor", OnWarp<CopyColorBoxes> },
	{ "Gpu_CopyColor", OnGpu<CopyColorBoxes> },
	{ "Warp_OutputFloatTarget", OnWarp<OutputFloatTarget> },
	{ "Gpu_OutputFloatTarget", OnGpu<OutputFloatTarget> },
	{ "Warp_UncompressedTargets", OnWarp<UncompressedTargets> },
	{ "Gpu_UncompressedTargets", OnGpu<UncompressedTargets> },
	{ "Warp_CopyDepth", OnWarp<CopyDepthBoxes> },
	{ "Gpu_CopyDepth", OnGpu<CopyDepthBoxes> },
	{ "Warp_DeviceLoss", Test_DeviceLoss },
	{ "Output_BreadcrumbText", Test_BreadcrumbText },
	{ "Output_GammaIdentity", Test_GammaIdentity },
	{ "Warp_PresentBlit", OnWarp<PresentBlitRamps> },
	{ "Gpu_PresentBlit", OnGpu<PresentBlitRamps> },
	{ "Warp_PresentBlitHdr10", OnWarp<PresentBlitHdr10> },
	{ "Gpu_PresentBlitHdr10", OnGpu<PresentBlitHdr10> },
	{ "Warp_DrawFrameBuffers", OnWarp<DrawFrameBufferPlacements> },
	{ "Warp_DrawBindless", OnWarp<DrawBindless> },
	{ "Gpu_DrawBindless", OnGpu<DrawBindless> },
	{ "Warp_HeatHazeViewports", OnWarp<HeatHazeViewports> },
	{ "Gpu_HeatHazeViewports", OnGpu<HeatHazeViewports> },
	{ "Warp_SoftParticle", OnWarp<SoftParticle> },
	{ "Gpu_SoftParticle", OnGpu<SoftParticle> },
	{ "Gpu_DrawFrameBuffers", OnGpu<DrawFrameBufferPlacements> },
	{ "Warp_RenderGraph", OnWarp<RenderGraph> },
	{ "Warp_GraphExternal", OnWarp<RenderGraphExternal> },
	{ "Gpu_GraphExternal", OnGpu<RenderGraphExternal> },
	{ "Warp_GraphExternalUncompressed", OnWarp<Uncompressed<RenderGraphExternal>> },
	{ "Gpu_GraphExternalUncompressed", OnGpu<Uncompressed<RenderGraphExternal>> },
#if defined( USE_FSR )
	{ "Warp_FsrVersions", OnWarp<FsrVersions> },
	{ "Gpu_FsrVersions", OnGpu<FsrVersions> },
	{ "Warp_FsrQueries", OnWarp<FsrQueries> },
	{ "Gpu_FsrQueries", OnGpu<FsrQueries> },
#endif
	{ "Warp_RayQuery", OnWarp<RayQuery> },
	{ "Gpu_RayQuery", OnGpu<RayQuery> },
	{ "Warp_RenderGraphAs", OnWarp<RenderGraphAs> },
	{ "Gpu_RenderGraphAs", OnGpu<RenderGraphAs> },
	{ "Warp_RenderGraphDepth", OnWarp<RenderGraphDepth> },
	{ "Warp_GraphTargets", OnWarp<RenderGraphTargets> },
	{ "Gpu_GraphTargets", OnGpu<RenderGraphTargets> },
	{ "Warp_GraphFrame", OnWarp<RenderGraphFrame> },
	{ "Warp_GraphAsync", OnWarp<RenderGraphAsync> },
	{ "Warp_GraphAsyncEnhanced", OnWarp<Enhanced<RenderGraphAsync>> },
	{ "Warp_GraphAsyncAliased", OnWarp<Aliased<RenderGraphAsync>> },
	{ "Warp_GraphAsyncUncompressed", OnWarp<Uncompressed<RenderGraphAsync>> },
	{ "Gpu_GraphAsync", OnGpu<RenderGraphAsync> },
	{ "Gpu_GraphAsyncEnhanced", OnGpu<Enhanced<RenderGraphAsync>> },
	{ "Gpu_GraphFrame", OnGpu<RenderGraphFrame> },
	{ "Warp_DrawCommands", OnWarp<DrawCommands> },
	{ "Gpu_DrawCommands", OnGpu<DrawCommands> },
	{ "Warp_DrawParallel", OnWarp<DrawParallel> },
	{ "Gpu_DrawParallel", OnGpu<DrawParallel> },
	{ "Warp_FrameMemory", OnWarp<FrameMemory> },
	{ "Warp_GraphUploads", OnWarp<GraphUploads> },
	{ "Warp_GraphMarkers", OnWarp<GraphMarkers> },
	{ "Warp_GraphSyncPoints", OnWarp<GraphSyncPoints> },
	{ "Warp_GraphRetire", OnWarp<GraphRetire> },
	{ "Warp_BarrierSplits", OnWarp<BarrierSplits> },
	{ "Warp_BarrierSources", OnWarp<BarrierSources> },
	{ "Warp_GraphAliasing", OnWarp<GraphAliasing> },
	{ "Gpu_GraphAliasing", OnGpu<GraphAliasing> },
	{ "Warp_GraphAliasingEnhanced", OnWarp<Enhanced<GraphAliasing>> },
	{ "Gpu_GraphAliasingEnhanced", OnGpu<Enhanced<GraphAliasing>> },
	{ "Warp_GraphAliasingUncompressed", OnWarp<Uncompressed<GraphAliasing>> },
	{ "Warp_GraphAliasingEnhancedUncompressed", OnWarp<Enhanced<Uncompressed<GraphAliasing>>> },
	{ "Warp_RenderGraphAliased", OnWarp<Aliased<RenderGraph>> },
	{ "Warp_GraphTargetsAliased", OnWarp<Aliased<RenderGraphTargets>> },
	{ "Warp_GraphTargetsAliasedEnhanced", OnWarp<Enhanced<Aliased<RenderGraphTargets>>> },
	{ "Gpu_GraphTargetsAliasedEnhanced", OnGpu<Enhanced<Aliased<RenderGraphTargets>>> },
	{ "Warp_GraphFrameAliased", OnWarp<Aliased<RenderGraphFrame>> },
	{ "Warp_GraphFrameAliasedEnhanced", OnWarp<Enhanced<Aliased<RenderGraphFrame>>> },
	{ "Gpu_GraphFrameAliasedEnhanced", OnGpu<Enhanced<Aliased<RenderGraphFrame>>> },
	{ "Warp_GraphHeapsByKind", OnWarp<GraphHeapsByKind> },
	{ "Warp_GraphKeep", OnWarp<GraphKeep> },
	{ "Warp_GraphKeepAliased", OnWarp<Aliased<GraphKeep>> },
	{ "Warp_GraphKeepByKindEnhanced", OnWarp<Enhanced<ByKind<GraphKeep>>> },
	{ "Gpu_GraphKeepAliased", OnGpu<Aliased<GraphKeep>> },
	{ "Warp_GraphRuns", OnWarp<GraphRuns> },
	{ "Warp_GraphRunsEnhanced", OnWarp<Enhanced<GraphRuns>> },
	{ "Warp_GraphRunsAliased", OnWarp<Aliased<GraphRuns>> },
	{ "Warp_GraphRunsAliasedEnhanced", OnWarp<Enhanced<Aliased<GraphRuns>>> },
	{ "Gpu_GraphRunsAliasedEnhanced", OnGpu<Enhanced<Aliased<GraphRuns>>> },
	{ "Gpu_GraphHeapsByKind", OnGpu<GraphHeapsByKind> },
	{ "Warp_GraphTargetsByKind", OnWarp<ByKind<RenderGraphTargets>> },
	{ "Warp_GraphFrameByKindEnhanced", OnWarp<Enhanced<ByKind<RenderGraphFrame>>> },
	{ "Warp_GraphAsyncByKind", OnWarp<ByKind<RenderGraphAsync>> },
	{ "Gpu_GraphFrameByKindEnhanced", OnGpu<Enhanced<ByKind<RenderGraphFrame>>> },
	{ "Warp_BarrierSplitsEnhanced", OnWarp<Enhanced<BarrierSplits>> },
	{ "Warp_BarrierSourcesEnhanced", OnWarp<Enhanced<BarrierSources>> },
	{ "Gpu_BarrierSplitsEnhanced", OnGpu<Enhanced<BarrierSplits>> },
	{ "Warp_GraphTargetsEnhanced", OnWarp<Enhanced<RenderGraphTargets>> },
	{ "Gpu_GraphTargetsEnhanced", OnGpu<Enhanced<RenderGraphTargets>> },
	{ "Warp_GraphTargetsUncompressed", OnWarp<Uncompressed<RenderGraphTargets>> },
	{ "Warp_GraphTargetsEnhancedUncompressed", OnWarp<Enhanced<Uncompressed<RenderGraphTargets>>> },
	{ "Gpu_GraphTargetsEnhancedUncompressed", OnGpu<Enhanced<Uncompressed<RenderGraphTargets>>> },
	{ "Warp_GraphExternalEnhanced", OnWarp<Enhanced<RenderGraphExternal>> },
	{ "Warp_GraphExternalEnhancedUncompressed", OnWarp<Enhanced<Uncompressed<RenderGraphExternal>>> },
	{ "Warp_TaaEnhanced", OnWarp<Enhanced<Taa>> },
	{ "Warp_TaaEnhancedUncompressed", OnWarp<Enhanced<Uncompressed<Taa>>> },
	{ "Gpu_HdrSceneEnhanced", OnGpu<Enhanced<HdrScene>> },
	{ "Gpu_HdrSceneEnhancedUncompressed", OnGpu<Enhanced<Uncompressed<HdrScene>>> },
	{ "Warp_GraphFrameEnhanced", OnWarp<Enhanced<RenderGraphFrame>> },
	{ "Warp_DrawCommandsEnhanced", OnWarp<Enhanced<DrawCommands>> },
	{ "Warp_DrawParallelEnhanced", OnWarp<Enhanced<DrawParallel>> },
	{ "Gpu_DrawCommandsEnhanced", OnGpu<Enhanced<DrawCommands>> },
	{ "Warp_GraphUploadsEnhanced", OnWarp<Enhanced<GraphUploads>> },
	{ "Gpu_RenderGraph", OnGpu<RenderGraph> },
	{ "Hdr_Settings", Test_HdrSettings },
	{ "Taa_Jitter", Test_TaaJitter },
	{ "Fsr_Presets", Test_FsrPresets },
#if defined( USE_NRD )
	{ "Nrd_Library", Test_NrdLibrary },
#endif
	{ "Warp_HdrScene", OnWarp<HdrScene> },
	{ "Warp_GBuffer", OnWarp<GBuffer> },
	{ "Warp_GBufferPbr", OnWarp<GBufferPbr> },
	{ "Warp_LightTarget", OnWarp<LightTarget> },
	{ "Gpu_LightTarget", OnGpu<LightTarget> },
	{ "Warp_MotionVectors", OnWarp<MotionVectors> },
	{ "GBuffer_JointLayout", Test_JointMotionLayout },
	{ "GpuScene_Ranges", Test_GpuSceneRanges },
	{ "GpuScene_Sides", Test_GpuSceneSides },
	{ "GpuScene_AuxMerge", Test_GpuSceneAuxMerge },
	{ "GpuScene_Lights", Test_GpuSceneLights },
	{ "GpuScene_Recovery", Test_GpuSceneRecovery },
	{ "GpuScene_Settle", Test_GpuSceneSettle },
	{ "GpuScene_ShadowSettings", Test_GpuSceneShadowSettings },
	{ "Warp_GpuScene", OnWarp<GpuScene> },
	{ "Warp_GpuSceneSpaces", OnWarp<GpuSceneSpaces> },
	{ "Warp_GBufferScene", OnWarp<GBufferScene> },
	{ "Warp_SceneIndirect", OnWarp<SceneIndirect> },
	{ "LightClusters_Grid", Test_LightClustersGrid },
	{ "Warp_LightClusters", OnWarp<LightClusters> },
	{ "Warp_LightClusterDebug", OnWarp<LightClusterDebug> },
	{ "Warp_RtTlas", OnWarp<RtTlas> },
	{ "Gpu_RtTlas", OnGpu<RtTlas> },
	{ "Warp_RtBlasArena", OnWarp<RtBlasArena> },
	{ "Warp_RtBlasCache", OnWarp<RtBlasCache> },
	{ "Gpu_RtBlasCache", OnGpu<RtBlasCache> },
	{ "Warp_Skinning", OnWarp<Skinning> },
	{ "Gpu_Skinning", OnGpu<Skinning> },
	{ "Warp_RtHit", OnWarp<RtHit> },
	{ "Gpu_RtHit", OnGpu<RtHit> },
	{ "Warp_RtReflection", OnWarp<RtReflection> },
	{ "Gpu_RtReflection", OnGpu<RtReflection> },
	{ "Warp_RtReflectionAsync", OnWarp<Async<RtReflection>> },
	{ "Gpu_RtReflectionAsync", OnGpu<Async<RtReflection>> },
	{ "Warp_RtIndirect", OnWarp<RtIndirect> },
	{ "Gpu_RtIndirect", OnGpu<RtIndirect> },
	{ "Warp_RtIndirectAsync", OnWarp<Async<RtIndirect>> },
	{ "Gpu_RtIndirectAsync", OnGpu<Async<RtIndirect>> },
	{ "Gpu_RtIndirectAsyncEnhanced", OnGpu<Enhanced<Async<RtIndirect>>> },
	{ "Warp_RtGlossy", OnWarp<RtGlossy> },
	{ "Gpu_RtGlossy", OnGpu<RtGlossy> },
	{ "Warp_RtGlossyAsync", OnWarp<Async<RtGlossy>> },
	{ "Gpu_RtGlossyAsync", OnGpu<Async<RtGlossy>> },
	{ "Warp_RtDraw", OnWarp<RtDraw> },
	{ "Gpu_RtDraw", OnGpu<RtDraw> },
	{ "Warp_ScreenLights", OnWarp<ScreenLights> },
	{ "Warp_ScreenFog", OnWarp<ScreenFog> },
	{ "Warp_RtShadows", OnWarp<RtShadows> },
	{ "Gpu_RtShadows", OnGpu<RtShadows> },
	{ "Warp_RtHistory", OnWarp<RtHistory> },
	{ "Gpu_RtHistory", OnGpu<RtHistory> },
	{ "Gpu_RtHistoryUncompressed", OnGpu<Uncompressed<RtHistory>> },
	{ "Gpu_HdrScene", OnGpu<HdrScene> },
	{ "Gpu_HdrSceneUncompressed", OnGpu<Uncompressed<HdrScene>> },
	{ "Warp_HdrCopies", OnWarp<HdrCopies> },
	{ "Warp_CombineLut", OnWarp<CombineLut> },
	{ "Warp_CombineLutUncompressed", OnWarp<Uncompressed<CombineLut>> },
	{ "Warp_CombineLutHdr", OnWarp<CombineLutHdr> },
	{ "Warp_HdrEncode", OnWarp<HdrEncode> },
	{ "Gpu_HdrEncode", OnGpu<HdrEncode> },
	{ "Warp_Exposure", OnWarp<Exposure> },
	{ "Gpu_Exposure", OnGpu<Exposure> },
	{ "Warp_Bloom", OnWarp<Bloom> },
	{ "Gpu_Bloom", OnGpu<Bloom> },
	{ "Warp_LocalExposure", OnWarp<LocalExposure> },
	{ "Gpu_LocalExposure", OnGpu<LocalExposure> },
	{ "Warp_Taa", OnWarp<Taa> },
	{ "Gpu_Taa", OnGpu<Taa> },
	{ "Warp_TaaAliased", OnWarp<Aliased<Taa>> },
	{ "Gpu_TaaAliased", OnGpu<Aliased<Taa>> },
	{ "Warp_TaaUncompressed", OnWarp<Uncompressed<Taa>> },
	{ "Gpu_TaaUncompressed", OnGpu<Uncompressed<Taa>> },
	{ "Warp_TaaSharpen", OnWarp<TaaSharpen> },
	{ "Gpu_TaaSharpen", OnGpu<TaaSharpen> },
#if defined( USE_FSR )
	{ "Warp_Fsr", OnWarp<Fsr> },
	{ "Gpu_Fsr", OnGpu<Fsr> },
#endif
	{ "Gpu_CombineLut", OnGpu<CombineLut> },
	{ "Gpu_CombineLutHdr", OnGpu<CombineLutHdr> },
};

} // namespace

// d3d12Tests [filter...]: the tests whose names contain any filter, in table order; none or "all" runs every test.
int main( int argc, char ** argv ) {
	setvbuf( stdout, nullptr, _IONBF, 0 ); // a test that crashes keeps what it printed
	std::vector<std::string_view> filters;
	for ( int a = 1; a < argc; a++ ) {
		if ( idStr::Icmp( argv[a], "all" ) != 0 ) {
			filters.emplace_back( argv[a] );
		}
	}
	const auto selected = [&]( std::string_view name ) {
		return filters.empty() || std::ranges::any_of( filters, [&]( std::string_view filter ) { return name.find( filter ) != std::string_view::npos; } );
	};
	if ( getenv( "D3D12_TESTS_VERBOSE" ) != nullptr ) {
		maxFailuresPerTest = 1 << 30;
	}
	idLib::common = common; // idLib's warnings and errors go through it
	idLib::Init();
	printf( "d3d12 tests\n" );

	int numRun = 0;
	int numFailedTests = 0;
	for ( const testCase_t & test : TESTS ) {
		if ( !selected( test.name ) ) {
			continue;
		}
		numFailuresInTest = 0;
		printf( "[ RUN  ] %s\n", test.name );
		fflush( stdout );
		test.run();
		if ( numFailuresInTest > maxFailuresPerTest ) {
			printf( "  ... %d more failures\n", numFailuresInTest - maxFailuresPerTest );
		}
		printf( "[ %s ] %s\n", ( numFailuresInTest == 0 ) ? " OK " : "FAIL", test.name );
		numRun++;
		numFailedTests += ( numFailuresInTest != 0 ) ? 1 : 0;
	}

	printf( "\n%d tests, %d checks, %d failed checks, %d failed tests\n", numRun, numChecks, numFailures, numFailedTests );
	return ( numFailedTests == 0 ) ? 0 : 1;
}
