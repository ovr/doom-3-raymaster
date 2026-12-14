// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Context.h"

idCVar r_d3d12Adapter( "r_d3d12Adapter", "", CVAR_RENDERER | CVAR_INIT,
	"Direct3D 12 adapter: empty = the high-performance GPU, warp = the software reference, N = adapter N by GPU preference" );
idCVar r_d3d12CaptureBackBuffer( "r_d3d12CaptureBackBuffer", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = ReadOutputPixels reads the back buffer after the present blit instead of the scene target (checks the blit)" );
idCVar r_d3d12ShaderCache( "r_d3d12ShaderCache", "1", CVAR_RENDERER | CVAR_BOOL | CVAR_INIT,
	"1 = Direct3D 12 keeps the DXIL of every shader in fs_savepath/shaders/cache and compiles only a text it has not seen" );
idCVar r_d3d12ShaderThreads( "r_d3d12ShaderThreads", "0", CVAR_RENDERER | CVAR_INTEGER | CVAR_INIT,
	"the most DXC runs at once when Direct3D 12 compiles its shaders: 0 = one per hardware thread, 1 = one after another", 0, 64 );
idCVar r_d3d12PipelineLibrary( "r_d3d12PipelineLibrary", "1", CVAR_RENDERER | CVAR_BOOL | CVAR_INIT,
	"1 = Direct3D 12 keeps its PSOs in fs_savepath/renderprogs/dxbc/pipelines.bin, so the next run loads them instead of compiling" );
idCVar r_d3d12FrameBuffers( "r_d3d12FrameBuffers", "0", CVAR_RENDERER | CVAR_INTEGER | CVAR_INIT,
	"where Direct3D 12 keeps the vertex cache's per-frame buffers: 0 = UPLOAD heaps the GPU reads in place, 1 = DEFAULT heaps "
	"with a copy per frame, 2 = GPU_UPLOAD heaps (video memory the CPU writes; needs Resizable BAR)",
	0, 2 );
idCVar r_d3d12UncompressedTargets( "r_d3d12UncompressedTargets", "0", CVAR_RENDERER | CVAR_BOOL | CVAR_INIT,
	"1 = the textures the GPU writes (the scene's targets, the histories, the graph's) allow simultaneous access, which keeps "
	"them uncompressed: the same frames to the bit, and two runs repeat on AMD (the visual gate), for some 10 % more GPU time at "
	"3840x2160" );
idCVar r_d3d12EnhancedBarriers( "r_d3d12EnhancedBarriers", "1", CVAR_RENDERER | CVAR_BOOL | CVAR_INIT,
	"1 = enhanced barriers (sync, access, texture layouts) where the device has them; 0 = legacy resource states; the same "
	"frames" );
idCVar r_d3d12GraphAliasing( "r_d3d12GraphAliasing", "1", CVAR_RENDERER | CVAR_INTEGER | CVAR_INIT,
	"1 = the render graph's transients are placed resources in heaps, and those whose lifetimes do not overlap share memory "
	"(render targets, other textures and buffers in heaps of their own with resource heap tier 1); 2 = heaps by kind with "
	"tier 2 too; 0 = committed resources, reused by description; the same frames",
	0, 2 );
idCVar r_d3d12GraphPoison( "r_d3d12GraphPoison", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = a render target or depth the render graph takes from its pool is filled with garbage first: a pass that reads what "
	"no pass wrote shows it" );
idCVar r_d3d12AsyncCompute( "r_d3d12AsyncCompute", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = the ray traced reflections and indirect light, with their denoisers, run on a compute queue beside the "
	"direct one (not with r_pix 4 or r_d3d12GraphImmediate 1; the r_pix 1 blocks and r_pix 2 groups around the passes "
	"between the fork and the join hold none of them); 0 = on the direct queue; the same frames" );
idCVar r_d3d12GraphParallel( "r_d3d12GraphParallel", "0", CVAR_RENDERER | CVAR_INTEGER,
	"1 = a render graph pass of many draws records them in chunks at once, on the job threads (jobs_numThreads) and its own, "
	"into lists executed in order in one call; 2 = also runs of whole passes (the ray traced, denoiser and HDR ones); "
	"0 = into one list; the same frames",
	0, 2 );
// at most VERTCACHE_NUM_FRAMES - 1: the vertex cache maps the set the frame before the one in flight read
idCVar r_d3d12FramesInFlight( "r_d3d12FramesInFlight", "2", CVAR_RENDERER | CVAR_INTEGER,
	"frames the GPU may draw while the CPU records the next one: 1 = Present waits for the frame it shows, 2 = for the "
	"frame before it, so the GPU never waits for the CPU between frames (a frame more between input and screen)",
	1, 2 );
idCVar r_d3d12GraphImmediate( "r_d3d12GraphImmediate", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = every render graph pass is recorded as it is added and none is culled: a debug layer error or a GPU fault "
	"comes with its pass; the same frames" );
idCVar r_d3d12SubmitDraws( "r_d3d12SubmitDraws", "256", CVAR_RENDERER | CVAR_INTEGER,
	"Direct3D 12 submits the open list after the first 64 draws of a frame, then after every N more; 0 = only at the end of a frame",
	0, 65536 );
idCVar r_d3d12GraphFlushPoints( "r_d3d12GraphFlushPoints", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = each entry point's render graph passes are recorded at its end, as before the frame graph; 0 = at the "
	"frame's sync points (a submit, a readback, the frame's end); the same frames" );
idCVar r_d3d12GraphDump( "r_d3d12GraphDump", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = the next frame's render graph (batches, passes, uses, lifetimes, resources) into graph.json under fs_savepath, "
	"then back to 0" );

namespace {

[[nodiscard]] UINT FramesInFlight() {
	return static_cast<UINT>( idMath::ClampInt( 1, VERTCACHE_NUM_FRAMES - 1, r_d3d12FramesInFlight.GetInteger() ) );
}

constexpr uint64 CONSTANTS_PAGE_SIZE = 16 << 20;
constexpr uint32 SHADER_VISIBLE_SRVS = 1 << 17; // every texture view and scene surface at once; ~4 MB of descriptors
constexpr uint64 STAGING_PAGE_SIZE = 64 << 20;	// four uploader pieces: the GPU copies one while the CPU fills the next
constexpr const char * JOURNAL_FILE = "renderprogs/dxbc/pipelines.journal";
constexpr const char * LIBRARY_FILE = "renderprogs/dxbc/pipelines.bin";

[[nodiscard]] constexpr double Megabytes( uint64 bytes ) {
	return static_cast<double>( bytes ) / ( 1024.0 * 1024.0 );
}

// A file under fs_savepath, empty when there is none.
[[nodiscard]] std::vector<byte> ReadSaved( const char * path ) {
	void * buffer = nullptr;
	const int length = fileSystem->ReadFile( path, &buffer );
	if ( length <= 0 || buffer == nullptr ) {
		return {};
	}
	const byte * bytes = static_cast<const byte *>( buffer );
	std::vector<byte> data( bytes, bytes + length );
	fileSystem->FreeFile( buffer );
	return data;
}

[[nodiscard]] bool WriteSaved( const char * path, std::span<const byte> data ) {
	return !data.empty() && fileSystem->WriteFile( path, data.data(), static_cast<int>( data.size() ) ) == static_cast<int>( data.size() );
}

[[nodiscard]] idD3D12PipelineJournal LoadJournal() {
	idD3D12PipelineJournal journal;
	if ( const std::vector<byte> file = ReadSaved( JOURNAL_FILE ); !file.empty() && !journal.Read( file ) ) {
		common->Printf( "d3d12: %s is of another version or cut short; it is begun again\n", JOURNAL_FILE );
	}
	return journal;
}

[[nodiscard]] std::optional<idD3D12PipelineLibrary> OpenPipelineLibrary( const idD3D12Device & device ) {
	if ( !r_d3d12PipelineLibrary.GetBool() ) {
		return std::nullopt;
	}
	return idD3D12PipelineLibrary::Open( device, ReadSaved( LIBRARY_FILE ) );
}

[[nodiscard]] d3d12BufferPlacement_t FramePlacement( const idD3D12Device & device ) {
	switch ( r_d3d12FrameBuffers.GetInteger() ) {
		case 1:
			return d3d12BufferPlacement_t::STAGED;
		case 2:
			if ( device.Features().gpuUploadHeap ) {
				return d3d12BufferPlacement_t::GPU_UPLOAD;
			}
			common->Printf( "d3d12: r_d3d12FrameBuffers 2: the adapter has no GPU upload heap (OPTIONS16, Resizable BAR); UPLOAD heaps instead\n" );
			return d3d12BufferPlacement_t::UPLOAD;
		default:
			return d3d12BufferPlacement_t::UPLOAD;
	}
}

} // namespace

std::expected<std::unique_ptr<idD3D12Context>, idStr> idD3D12Context::Create( const renderBackendInit_t & init ) {
	auto loaded = idD3D12Library::Load();
	if ( !loaded ) {
		return std::unexpected( loaded.error() );
	}
	auto created = idD3D12Device::Create( *loaded, r_d3d12Adapter.GetString(), r_debugContext.GetInteger() );
	if ( !created ) {
		return std::unexpected( created.error() );
	}
	created->SetUncompressedTargets( r_d3d12UncompressedTargets.GetBool() );
	created->SetEnhancedBarriers( r_d3d12EnhancedBarriers.GetBool() );
	created->SetGraphAliasing( r_d3d12GraphAliasing.GetInteger() );
	std::unique_ptr<idD3D12Context> context( new idD3D12Context( std::move( *loaded ), std::move( *created ) ) );
	if ( auto output = context->CreateOutput( static_cast<HWND>( init.nativeWindow ), init.width, init.height ); !output ) {
		return std::unexpected( output.error() );
	}
	context->CreateDefaults();
	context->device.DrainMessages();
	return context;
}

idD3D12Context::idD3D12Context( idD3D12Library && loadedLibrary, idD3D12Device && createdDevice ) : library( std::move( loadedLibrary ) ),
																									device( std::move( createdDevice ) ),
																									liveObjects( device ),
																									queue( device ),
																									graveyard( queue ),
																									commands( device, queue ),
																									parallel( device, queue ),
																									computeQueue( device, queue ),
																									timers( device, queue ),
																									passTimer( device, queue ),
																									barriers( *this ),
																									srvPool( device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SHADER_VISIBLE_SRVS ),
																									rtvPool( device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV ),
																									dsvPool( device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV ),
																									samplers( device, graveyard ),
																									constants( device, CONSTANTS_PAGE_SIZE, L"doom3 constants page" ),
																									staging( device, STAGING_PAGE_SIZE, L"doom3 staging page" ),
																									uploader( device, *this, staging, barriers, graveyard ),
																									buffers( device, graveyard, uploader, barriers, FramePlacement( device ) ),
																									textures( device, graveyard, srvPool, rtvPool, samplers, uploader, barriers, device.Features().unalignedBlocks ),
																									hlslCompiler( library, D3D12_GameDataReader(), r_d3d12ShaderCache.GetBool(), r_d3d12ShaderThreads.GetInteger() ),
																									shaders( hlslCompiler, graveyard ),
																									rootSignature( device, library ),
																									computeRootSignature( device, library ),
																									journal( LoadJournal() ),
																									pipelineLibrary( OpenPipelineLibrary( device ) ),
																									pipelines( device, rootSignature, &journal, pipelineLibrary ? &*pipelineLibrary : nullptr ),
																									scene( device, graveyard, srvPool, rtvPool, dsvPool ),
																									passes( device, rootSignature, hlslCompiler, *this, barriers, uploader, constants, samplers, srvPool ),
																									readback( device, *this, barriers, graveyard ),
																									copies( *this, barriers, scene, textures, passes, rtvPool ),
																									recorder( device, *this, barriers, scene, passes, pipelines, shaders, buffers, textures, constants, samplers ),
																									resourcePool( device, graveyard, srvPool, rtvPool, &dsvPool ),
																									graph( device, *this, barriers, resourcePool, srvPool, rtvPool, constants, computeRootSignature ),
																									hdr( device, *this, computeRootSignature, passes, samplers, srvPool ),
																									skinning( device, computeRootSignature, passes, graveyard, barriers, srvPool, buffers ),
																									gpuScene( device, *this, graveyard, srvPool, barriers, uploader, textures, samplers ),
																									lightClusters( device, computeRootSignature, passes, graveyard, srvPool ),
																									sceneDraws( device, rootSignature, computeRootSignature, passes, graveyard, barriers, srvPool, buffers, uploader ),
																									screenFog( device, passes, textures ),
																									rayTracing( device, *this, graveyard, srvPool, barriers, uploader, buffers ),
																									lightGrid( device, computeRootSignature, passes, graveyard, srvPool ),
																									irradianceCache( device, computeRootSignature, passes, graveyard, srvPool ),
																									irradianceVolume( device, computeRootSignature, passes, graveyard, srvPool ),
																									rtPasses( device, computeRootSignature, passes, samplers, buffers, textures, barriers ),
																									rtHistory( device, graveyard, srvPool ),
																									nrd( device, library, graveyard, srvPool, passes, computeRootSignature ),
																									fsr( device ) {
	// the recorder is older than what it asks
	recorder.SetTraceSource( [this]( std::vector<d3d12GraphRead_t> & reads ) { return rtPasses.DrawResources( graph, rayTracing, gpuScene, reads ); } );
	recorder.SetVolumeSource( [this]( float scale, std::vector<d3d12GraphRead_t> & reads ) { return irradianceVolume.Resources( scale, reads ); } );
	recorder.SetSceneUse( [this]( uint32 material, std::vector<d3d12GraphRead_t> & reads ) { gpuScene.DrawReads( material, reads ); } );
	recorder.SetSkinning( &skinning );
	recorder.SetGraph( &graph, &groups );
	gpuScene.SetGraph( &graph, &groups );
	copies.SetGraph( &graph, &groups );
	textures.SetGraph( &graph );
	buffers.SetGraph( &graph );
	graveyard.SetBuried( [this]( const ID3D12Pageable & object ) { graph.Retire( object ); } );
	rayTracing.SetSkinning( &skinning );
	graph.SetPassTimer( &passTimer );
	barriers.SetEnhanced( device.EnhancedBarriers() );
	graph.SetListBindings( [this]( ID3D12GraphicsCommandList4 & list ) { BindList( list ); } );
	computeQueue.Barriers().SetEnhanced( device.EnhancedBarriers() );
	computeQueue.SetBindings( [this]( ID3D12GraphicsCommandList4 & list ) {
		ID3D12DescriptorHeap * heaps[] = { srvPool.ShaderVisibleHeap(), samplers.Heap() };
		list.SetDescriptorHeaps( 2, heaps );
	} );
	graph.SetComputeQueue( &computeQueue );
	rtPasses.SetNrd( &nrd );
	rtPasses.SetWorld( &lightGrid, &irradianceCache, &irradianceVolume );
	groups.SetLog( device.EventLog() );
	recordJobs = parallelJobManager->AllocJobList( JOBLIST_RENDERER_BACKEND, JOBLIST_PRIORITY_HIGH, idD3D12ParallelLists::MAX_LISTS + 1, 0, nullptr );
	const d3d12RunJobs_t runJobs = [this]( std::span<const d3d12Job_t> jobs ) {
		for ( size_t i = 1; i < jobs.size(); i++ ) {
			recordJobs->AddJob( jobs[i].run, jobs[i].data );
		}
		recordJobs->Submit();
		jobs[0].run( jobs[0].data );
		recordJobs->Wait();
	};
	recorder.SetJobs( runJobs );
	graph.SetJobs( runJobs );
}

// Safe after a mid-frame error: the open list is closed without running, and the passes that wait are dropped before
// WaitIdle, a sync point, would record them. The library is written while its PSOs live. The members then die in
// reverse order, the DLLs last.
idD3D12Context::~idD3D12Context() {
	graveyard.SetBuried( nullptr ); // the graph dies before the members that bury
	recorder.Abandon();
	graph.Abandon();
	computeQueue.Abandon();
	parallel.Abandon();
	commands.Abandon();
	barriers.Discard();
	if ( !device.IsLost() ) {
		WaitIdle();
	}
	parallelJobManager->FreeJobList( recordJobs );
	SavePipelines( !device.IsLost() );
	rtHistory.Drop();
	nrd.Drop();
	taaHistory.Drop();
	fsr.Drop( 0 );
	fsr.Retire( UINT64_MAX );
	rtPasses.DestroyDefaults();
	buffers.DestroyAll();
	textures.DestroyAll();
	shaders.DestroyAll();
	resourcePool.FreeAll();
	graveyard.CollectAll();
	textures.DestroyHeaps();
	device.DrainMessages();
}

std::expected<void, idStr> idD3D12Context::CreateOutput( HWND window, int width, int height ) {
	auto created = idD3D12SwapChain::Create( device, queue, rtvPool, window, width, height, FramesInFlight() );
	if ( !created ) {
		return std::unexpected( created.error() );
	}
	swapChain.emplace( std::move( *created ) );
	outputWindow = window;
	scene.Create( swapChain->Width(), swapChain->Height() );
	return {};
}

void idD3D12Context::RecreateScene( bool floatOutput ) {
	scene.Create( swapChain->Width(), swapChain->Height(), floatOutput );
	recorder.Invalidate();
	hdr.ResetExposure();
	rtHistory.Drop();
	nrd.Drop();
	taaHistory.Drop();
	fsr.Drop( PendingFence() );
}

// The swap chain and the device stay (R9): only the buffers and the scene target change their formats.
outputMode_t idD3D12Context::SetOutputMode( const outputSettings_t & settings ) {
	if ( !swapChain || device.IsLost() ) {
		return outputMode_t::SDR;
	}
	shown = settings;
	const bool hdr10 = ( settings.mode == outputMode_t::HDR10 );
	if ( hdr10 != swapChain->Hdr10() || ( settings.mode != outputMode_t::SDR ) != scene.OutputFloat() ) {
		WaitIdle();
		if ( !swapChain->SetHdr10( hdr10 ) ) {
			shown.mode = outputMode_t::SDR;
		}
		RecreateScene( shown.mode != outputMode_t::SDR );
		common->Printf( "d3d12: the output is %s\n", swapChain->Hdr10() ? va( "HDR10, UI white %.0f nits, peak %.0f nits", shown.uiWhiteNits, shown.peakNits ) : ( scene.OutputFloat() ? "the HDR frame cut at UI white" : "SDR" ) );
	}
	return shown.mode;
}

// A factory of its own: the device's keeps the displays it saw when it was made.
outputDisplay_t idD3D12Context::OutputDisplay() const {
	outputDisplay_t display;
	RECT window;
	idComPtr<IDXGIFactory6> factory;
	if ( outputWindow == nullptr || !GetWindowRect( outputWindow, &window ) || FAILED( library.createFactory2( 0, IID_PPV_ARGS( &factory ) ) ) ) {
		return display;
	}
	int64 bestArea = 0;
	idComPtr<IDXGIAdapter1> adapter;
	for ( UINT adapterIndex = 0; SUCCEEDED( factory->EnumAdapters1( adapterIndex, &adapter ) ); adapterIndex++ ) {
		idComPtr<IDXGIOutput> found;
		for ( UINT outputIndex = 0; SUCCEEDED( adapter->EnumOutputs( outputIndex, &found ) ); outputIndex++ ) {
			idComPtr<IDXGIOutput6> output6;
			DXGI_OUTPUT_DESC1 desc;
			RECT shared;
			if ( FAILED( found.As( &output6 ) ) || FAILED( output6->GetDesc1( &desc ) ) || !IntersectRect( &shared, &window, &desc.DesktopCoordinates ) ) {
				continue;
			}
			const int64 area = static_cast<int64>( shared.right - shared.left ) * ( shared.bottom - shared.top );
			if ( area > bestArea ) {
				bestArea = area;
				display.valid = true;
				display.hdr = ( desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 );
				display.minNits = desc.MinLuminance;
				display.maxNits = desc.MaxLuminance;
				display.maxFullFrameNits = desc.MaxFullFrameLuminance;
			}
		}
	}
	return display;
}

void idD3D12Context::CreateDefaults() {
	textures.CreateDefaults();
	passes.CreateDefaults();
	hdr.CreateDefaults();
	rayTracing.CreateDefaults();
	rtPasses.CreateDefaults();
	buffers.CreateDefaults();
	shaders.Prebuild();
}

ID3D12GraphicsCommandList4 & idD3D12Context::List() {
	if ( commands.IsOpen() ) {
		return commands.List();
	}
	ID3D12GraphicsCommandList4 & list = commands.Open();
	BindList( list );
	recorder.NewList();
	groups.Reopen( list );
	return list;
}

void idD3D12Context::BindList( ID3D12GraphicsCommandList4 & list ) {
	// the directly indexed heaps come before the root signature
	ID3D12DescriptorHeap * heaps[] = { srvPool.ShaderVisibleHeap(), samplers.Heap() };
	list.SetDescriptorHeaps( 2, heaps );
	list.SetGraphicsRootSignature( rootSignature.Get() );
}

std::span<ID3D12GraphicsCommandList4 * const> idD3D12Context::OpenParallel( int count, const char * pass ) {
	static_cast<void>( List() ); // the open one goes first
	return parallel.Open( count, pass, [this]( ID3D12GraphicsCommandList4 & list ) {
		BindList( list );
		groups.Reopen( list );
	} );
}

// A sync point: the graph's passes go into the list it submits.
uint64 idD3D12Context::SubmitChunk() {
	FlushGraph();
	if ( !commands.IsOpen() ) {
		return queue.LastSignaled();
	}
	barriers.EndSplits();
	barriers.Flush();
	groups.CloseAll( commands.List() );
	for ( ID3D12GraphicsCommandList4 * beside : parallel.Lists() ) {
		groups.CloseAll( *beside );
	}
	const uint64 fence = commands.CloseAndExecute( !unsignaled, parallel.Close() );
	parallel.Retire( fence );
	if ( graph.Recording() ) {
		// inside Execute: passes after it record what was staged before it into a later list
		graveyard.Defer( fence );
	} else {
		constants.CloseChunk( fence );
		staging.CloseChunk( fence );
	}
	frame.submits++;
	return fence;
}

void idD3D12Context::WaitFor( uint64 fence ) {
	if ( fence > queue.Waited() ) {
		frame.waits++;
	}
	queue.Wait( fence );
	Retire( queue.Waited() );
}

// The fence of the last list comes before the Present that still reads the back buffer.
void idD3D12Context::WaitIdle() {
	SubmitChunk();
	WaitFor( queue.Signal() );
}

void idD3D12Context::Retire( uint64 waitedFence ) {
	constants.Retire( waitedFence );
	staging.Retire( waitedFence );
	graveyard.Collect();
	fsr.Retire( waitedFence );
}

// Dragging the border resizes the window without ResizeOutput; nothing of the frame is recorded yet,
// so the output can follow here. The frame timer's first stamp then opens the frame's list.
void idD3D12Context::BeginFrame( int width, int height ) {
	if ( swapChain && ( width != swapChain->Width() || height != swapChain->Height() ) ) {
		Resize( width, height );
	}
	recorder.BeginFrame( r_d3d12SubmitDraws.GetInteger() );
	const int lists = 1 + cvarSystem->GetCVarInteger( "jobs_numThreads" );
	recorder.SetParallelLists( r_d3d12GraphParallel.GetBool() ? lists : 1 );
	uploader.SetInFrame( true, &graph, &groups );
	skinning.End();
	graphDumping = r_d3d12GraphDump.GetBool();
	graph.BeginFrame( { r_d3d12GraphImmediate.GetBool(), graphDumping, &groups, r_d3d12GraphFlushPoints.GetBool(), r_d3d12GraphPoison.GetBool(),
		r_d3d12AsyncCompute.GetBool(), ( r_d3d12GraphParallel.GetInteger() >= 2 ) ? lists : 1 } );
	if ( !device.IsLost() ) {
		timers.BeginFrame( List() );
		passTimer.BeginFrame( Sys_Milliseconds() );
	}
}

// The frame's graph and the resolves go into the list submitted here, so the Present that follows waits for them too.
void idD3D12Context::EndFrame() {
	FlushGraph( true );
	uploader.SetInFrame( false );
	if ( !device.IsLost() ) {
		timers.EndFrame( List() );
		passTimer.EndFrame( List() );
	}
	SubmitChunk();
}

void idD3D12Context::BlitToBackBuffer( idD3D12SwapChain::backBuffer_t & back ) {
	FlushGraph();
	idD3D12SceneTarget::surface_t & source = scene.Color();
	barriers.Transition( *source.resource.Get(), source.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
	barriers.Transition( *back.resource.Get(), back.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
	const d3d12Hdr10_t hdr10 = { shown.uiWhiteNits, shown.unclamped ? R_PQ_MAX_NITS : shown.peakNits };
	passes.PresentBlit( source.srv, rtvPool.Cpu( back.rtv ), scene.Width(), scene.Height(), swapChain->Hdr10() ? &hdr10 : nullptr );
	recorder.Invalidate();
}

// Blocks until the GPU has finished the frame before this one (r_d3d12FramesInFlight 2) or this one (1): the next
// frame maps the vertex cache set that one read.
presentResult_t idD3D12Context::Present( presentMode_t mode ) {
	if ( device.IsLost() || !swapChain ) {
		return presentResult_t::DEVICE_LOST;
	}
	// a frame nobody sees stays in the scene target: no blit, and the swap chain keeps its buffer
	if ( mode == presentMode_t::NONE ) {
		shownFence = SubmitChunk();
		WaitFor( shownFence );
		EndFrameStats();
		return device.IsLost() ? presentResult_t::DEVICE_LOST : presentResult_t::OK;
	}
	idD3D12SwapChain::backBuffer_t & back = swapChain->Current();
	BlitToBackBuffer( back );
	barriers.Transition( *back.resource.Get(), back.state, D3D12_RESOURCE_STATE_PRESENT );
	const uint64 fence = SubmitChunk();

	const UINT inFlight = FramesInFlight();
	swapChain->SetLatency( inFlight );
	const presentResult_t result = swapChain->Present( mode );
	WaitFor( ( inFlight > 1 ) ? shownFence : fence );
	shownFence = fence;
	swapChain->WaitForLatency();
	EndFrameStats();
	return device.IsLost() ? presentResult_t::DEVICE_LOST : result;
}

void idD3D12Context::EndFrameStats() {
	frame.draw = recorder.TakeStats();
	frame.psoCreated = pipelines.CreatedThisFrame();
	frame.nearestBiases = pipelines.Bias().NearestThisFrame();
	frame.barriers = barriers.IssuedThisFrame();
	frame.transitions = barriers.QueuedThisFrame();
	frame.uploadBytes = uploader.BytesThisFrame();
	frame.constantsPeak = constants.PeakThisFrame();
	frame.stagingPeak = staging.PeakThisFrame();
	frame.pagesAdded = constants.AddedThisFrame() + staging.AddedThisFrame();
	frame.inPlaceBytes = buffers.InPlaceBytesThisFrame();
	frame.samplersMade = samplers.BuiltThisFrame();
	frame.debugGroups = groups.PushedThisFrame();
	frame.timestamps = timers.WrittenThisFrame();
	frame.gpuMicroseconds = timers.FrameMicroseconds();
	const idD3D12ScreenCopies::stats_t copied = copies.TakeStats();
	frame.colorCopies = copied.color;
	frame.depthCopies = copied.depth;
	frame.copySurfaces = textures.CopySurfacesThisFrame();
	const idD3D12RenderGraph::stats_t graphed = graph.TakeFrameStats();
	frame.graphExecutes = graphed.executes;
	frame.graphPasses = graphed.passes;
	frame.graphCulled = graphed.culled;
	frame.graphTransients = graphed.transients;
	frame.graphMerged = graphed.merged;
	frame.graphSplits = graphed.splits;
	frame.graphActivations = graphed.activations;
	frame.graphForks = graphed.forks;
	frame.graphAsyncPasses = graphed.asyncPasses;
	frame.graphRuns = graphed.runs;
	frame.graphRunPasses = graphed.runPasses;
	frame.graphRecordMicroseconds = graphed.recordMicroseconds;
	lastFrame = frame;
	frame = {};
	textures.ResetFrameCounters();
	pipelines.ResetFrameCounters();
	barriers.ResetFrameCounters();
	uploader.ResetFrameCounters();
	constants.EndFrame();
	staging.EndFrame();
	buffers.ResetFrameCounters();
	samplers.ResetFrameCounters();
	groups.ResetFrameCounters();
	timers.ResetFrameCounters();
	graph.EndFrame(); // what a trace held for a composite that never came
	resourcePool.EndFrame();
	if ( graphDumping ) {
		const idStr & dump = graph.FrameDump();
		if ( fileSystem->WriteFile( "graph.json", dump.c_str(), dump.Length() ) == dump.Length() ) {
			common->Printf( "d3d12: the frame's render graph in %s\n", fileSystem->RelativePathToOSPath( "graph.json", "fs_savepath" ) );
		}
		graphDumping = false;
		r_d3d12GraphDump.SetBool( false );
	}
}

// Inside a pass that records, its own commands come next: nothing to flush, and the recorder's open pass stays open.
void idD3D12Context::FlushGraph( bool frameEnd ) {
	if ( graph.Recording() ) {
		return;
	}
	recorder.EndPass();
	if ( graph.Pending() ) {
		graph.Execute( nullptr, !frameEnd );
	}
}

// A group holds the passes added inside it: its begin and end are markers of the graph (RG2c).
void idD3D12Context::PushGroup( const char * name ) {
	recorder.EndPass();
	graph.AddMarker( [this, scope = std::string( name )] { groups.Push( List(), scope.c_str() ); } );
}

void idD3D12Context::PopGroup() {
	recorder.EndPass();
	graph.AddMarker( [this] { groups.Pop( commands.IsOpen() ? &commands.List() : nullptr ); } );
}

void idD3D12Context::WriteTimestamp( int set, int index ) {
	recorder.EndPass(); // after the draws before it
	graph.AddMarker( [this, set, index] {
		if ( !device.IsLost() ) {
			timers.Write( List(), set, index );
		}
	} );
}

// Over everything the frame drew, in the scene target, so ReadOutputPixels captures it.
void idD3D12Context::ShowImage( textureHandle_t handle ) {
	d3d12Texture_t * texture = textures.Find( handle );
	if ( texture == nullptr || !swapChain ) {
		return;
	}
	recorder.EndPass();
	d3d12TextureSurface_t & surface = texture->surface;
	const d3d12GraphResource_t image = graph.Import( "show image", { surface.resource.Get(), &surface.state } );
	RecordPass( "show image", d3d12GraphPass_t::RASTER, { { image, d3d12GraphAccess_t::SRV }, { SceneImport( "Output", scene.Color() ), d3d12GraphAccess_t::RTV, 0, true } },
		[this, view = textures.SampledView( handle, texture->kind ), kind = texture->kind, width = surface.width, height = surface.height] {
			passes.ShowImage( view, kind, width, height, scene.Rtv( false ), scene.OutputId( false ), scene.Width(), scene.Height() );
		} );
	recorder.Invalidate();
}

void idD3D12Context::CopyOutputToTexture( textureHandle_t texture, int x, int y, int width, int height ) {
	if ( device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	const bool gamma = hdrScene && recorder.HdrGamma();
	copies.Color( texture, x, y, width, height, hdrScene, gamma ? SceneRect( gammaViewport ) : std::nullopt );
	if ( gamma ) {
		recorder.Invalidate();
	}
}

// preExposure: the manual exposure, or the auto exposure of the last resolve read back (Present waits for the
// frame before the last one, or the last one with one frame in flight); a finite one, else the manual exposure.
void idD3D12Context::BeginHdrScene( const postProcessSettings_t & settings ) {
	if ( device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	if ( scene.CreateHdr() ) { // r_clear 0 never clears it: it starts black
		RecordPass( "hdr scene clear", d3d12GraphPass_t::RASTER, { { SceneImport( "SceneColor", scene.Color( true ) ), d3d12GraphAccess_t::RTV, 0 } },
			[this, rtv = scene.Rtv( false, true )] { idD3D12SceneTarget::ClearHdr( List(), rtv ); } );
	}
	if ( !scene.Color( true ).resource ) {
		return;
	}
	hdr.Poll();
	preExposure = R_ManualExposure( settings );
	if ( settings.autoExposure && hdr.LastExposure() ) {
		const float last = hdr.LastExposure()->exposure.exposure;
		preExposure = ( last > 1e-6f && last < 1e6f ) ? last : preExposure;
	}
	recorder.SetHdr( true, preExposure );
	hdrScene = true;
	taaBase = false;
}

void idD3D12Context::SetHdrSceneGamma( bool gamma, const renderRect_t & viewport ) {
	if ( !hdrScene || recorder.HdrGamma() == gamma || device.IsLost() ) {
		return;
	}
	recorder.SetHdrGamma( gamma );
	gammaViewport = viewport;
	taaBase = false;
	if ( hdr.Encode( graph, scene, gamma, viewport, ( groups.Depth() > 0 ) ? &groups : nullptr ) ) {
		scene.SwapHdr();
	}
	recorder.Invalidate();
}

// The stencil is free after the lights: the shadows' counts are spent and nothing in the scene tests it again. The
// other HDR surface is free once the gamma encode read it: it keeps the scene as it is, before the marked draws.
void idD3D12Context::BeginTaaResponsive( const renderRect_t & viewport ) {
	const std::optional<D3D12_RECT> rect = SceneRect( viewport );
	if ( !hdrScene || recorder.GBuffer() || recorder.Lights() || device.IsLost() || !rect || !scene.Depth().resource ) {
		return;
	}
	recorder.EndPass();
	RecordPass( "taa responsive clear", d3d12GraphPass_t::RASTER,
		{ { SceneImport( "Depth", scene.Depth() ), d3d12GraphAccess_t::DEPTH_WRITE, d3d12GraphUse_t::ALL_MIPS, true } },
		[this, bits = renderRect_t{ rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top }] {
			passes.ClearStencilBits( scene.Dsv(), bits, D3D12_TAA_RESPONSIVE_STENCIL );
		} );
	idD3D12SceneTarget::surface_t & color = scene.Color( true );
	idD3D12SceneTarget::surface_t * other = scene.OtherHdr();
	if ( other != nullptr ) {
		const D3D12_BOX box = { static_cast<UINT>( rect->left ), static_cast<UINT>( rect->top ), 0, static_cast<UINT>( rect->right ),
			static_cast<UINT>( rect->bottom ), 1 };
		RecordPass( "taa responsive base", d3d12GraphPass_t::COPY,
			{ { SceneImport( "SceneColor", color ), d3d12GraphAccess_t::COPY_SOURCE }, { SceneImport( "SceneColor 2", *other ), d3d12GraphAccess_t::COPY_DEST } },
			[this, source = color.resource.Get(), target = other->resource.Get(), box] {
				D3D12_TEXTURE_COPY_LOCATION to = {};
				to.pResource = target;
				to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				D3D12_TEXTURE_COPY_LOCATION from = to;
				from.pResource = source;
				List().CopyTextureRegion( &to, box.left, box.top, 0, &from, &box );
			} );
		taaBase = true;
	}
	recorder.SetTaaResponsive( true );
	recorder.Invalidate();
}

bool idD3D12Context::ResolveHdrScene( const postProcessSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
	const renderRect_t & output, const hdrExposureStep_t & step ) {
	if ( !hdrScene ) {
		return false;
	}
	const bool taa = settings.Taa() && hdr.TaaReady();
	// FSR's context for the scene's size, before anything of the resolve is recorded: without one the view stays as drawn
	const bool fsrRuns = settings.Fsr() && hdr.FsrReady() && !device.IsLost()
		&& fsr.Prepare( view.eye, static_cast<uint32>( scene.Width() ), static_cast<uint32>( scene.Height() ), fsr.Pick( settings.fsrVersion ),
			device.DebugLevel() > 0, PendingFence() );
	const bool responsive = recorder.TaaResponsive();
	const bool responsiveBase = responsive && taaBase;
	std::optional<renderRect_t> encoded;
	if ( ( taa || fsrRuns ) && recorder.HdrGamma() ) {
		encoded = gammaViewport;
	} else {
		SetHdrSceneGamma( false, viewport );
	}
	EndHdrScene();
	if ( device.IsLost() ) {
		return false;
	}
	const bool upscale = ( taa || fsrRuns ) && ( output.width != viewport.width || output.height != viewport.height );
	const d3d12TaaInput_t taaInput = { taaHistory, view, encoded, responsive, responsiveBase, upscale ? std::optional( output ) : std::nullopt };
	const d3d12FsrInput_t fsrInput = { fsr, view, encoded, responsive, responsiveBase, output };
	const bool resolved = hdr.Resolve( graph, scene, settings, viewport, preExposure, step, taa ? &taaInput : nullptr, fsrRuns ? &fsrInput : nullptr,
		( groups.Depth() > 0 ) ? &groups : nullptr );
	nrd.DrawValidation( graph, scene, viewport, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
	return resolved && upscale;
}

std::optional<hdrExposure_t> idD3D12Context::LastHdrExposure() const {
	return hdr.LastExposure() ? std::optional( hdr.LastExposure()->exposure ) : std::nullopt;
}

void idD3D12Context::EndHdrScene() {
	if ( hdrScene ) {
		recorder.SetHdr( false, preExposure );
		hdrScene = false;
	}
}

bool idD3D12Context::BeginGBuffer( const renderRect_t & viewport ) {
	const std::optional<D3D12_RECT> rect = SceneRect( viewport );
	if ( !hdrScene || recorder.HdrGamma() || recorder.Lights() || device.IsLost() || !rect ) {
		return false;
	}
	recorder.EndPass();
	if ( !scene.EnsureGBuffer() ) {
		return false;
	}
	std::vector<d3d12GraphUse_t> uses;
	for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
		uses.push_back( { SceneImport( "GBuffer", scene.GBuffer( i ) ), d3d12GraphAccess_t::RTV, 0, true } );
	}
	RecordPass( "gbuffer clear", d3d12GraphPass_t::RASTER, uses, [this, clear = *rect] { scene.ClearGBuffer( barriers, List(), clear ); } );
	recorder.BeginScenePass( "gbuffer", d3d12PassTarget_t::GBUFFER );
	return true;
}

void idD3D12Context::EndGBuffer() {
	sceneDraws.End();
	if ( recorder.GBuffer() ) {
		recorder.EndScenePass();
	}
}

// R29: the G-buffer and the light target have their own; one of them open, the draws stay there.
void idD3D12Context::BeginScenePass( const char * name ) {
	if ( recorder.Target() == d3d12PassTarget_t::COLOR ) {
		recorder.EndScenePass();
		recorder.BeginScenePass( name, d3d12PassTarget_t::COLOR );
	}
}

void idD3D12Context::EndScenePass() {
	if ( recorder.Target() == d3d12PassTarget_t::COLOR ) {
		recorder.EndScenePass();
	}
}

bool idD3D12Context::SkinVertices( std::span<const skinJob_t> jobs ) {
	skinning.End();
	if ( device.IsLost() ) {
		return false;
	}
	recorder.EndPass();
	const bool begun = skinning.Begin( graph, jobs, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
	return begun;
}

bool idD3D12Context::BeginSceneDraws( std::span<const sceneDraw_t> draws, bufferHandle_t vertexBuffer, bufferHandle_t indexBuffer ) {
	sceneDraws.End();
	if ( !recorder.GBuffer() || !recorder.SceneTables() || device.IsLost() ) {
		return false;
	}
	recorder.EndPass();
	const bool begun = sceneDraws.Begin( graph, gpuScene, draws, vertexBuffer, indexBuffer, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
	return begun;
}

bool idD3D12Context::DrawSceneDraws( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & dc, int first, int count ) {
	const std::optional<d3d12SceneRun_t> run = sceneDraws.Run( first, count, dc.vertexBuffer, dc.indexBuffer );
	return run && recorder.GBuffer() && recorder.DrawScene( latch, key, dc, *run );
}

bool idD3D12Context::BeginTracedLights( const renderRect_t & rect ) {
	const std::optional<D3D12_RECT> clear = SceneRect( rect );
	if ( !hdrScene || recorder.HdrGamma() || recorder.GBuffer() || device.IsLost() || !clear ) {
		return false;
	}
	recorder.EndPass();
	// RG5: a transient, cleared where the lights draw, which is all its readers read
	d3d12PoolDesc_t desc;
	desc.format = d3d12TargetId_t::HDR_FORMAT;
	desc.width = static_cast<uint32>( scene.Width() );
	desc.height = static_cast<uint32>( scene.Height() );
	desc.renderTarget = true;
	const d3d12GraphResource_t lights = graph.Create( "Light target", desc );
	scene.SetLightsNode( lights, graph.Generation() );
	const d3d12GraphUse_t uses[] = { { lights, d3d12GraphAccess_t::RTV, 0 } };
	graph.AddPass( "light target clear", d3d12GraphPass_t::RASTER, uses, [lights, rect = *clear]( idD3D12GraphContext & pass ) {
		constexpr float BLACK[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		pass.List().ClearRenderTargetView( pass.Rtv( lights ), BLACK, 1, &rect );
	} );
	graph.FlushPoint( ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.BeginScenePass( "traced lights", d3d12PassTarget_t::LIGHTS );
	return true;
}

void idD3D12Context::EndTracedLights() {
	if ( recorder.Lights() ) {
		recorder.EndScenePass();
	}
}

void idD3D12Context::ResolveTracedShadows( const rtShadowSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !hdrScene || recorder.HdrGamma() || recorder.Lights() || device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	rtPasses.Shadows( graph, scene, rtHistory, settings, view, viewport, preExposure, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

std::optional<D3D12_RECT> idD3D12Context::SceneRect( const renderRect_t & rect ) const {
	const D3D12_RECT inside = { Max( rect.x, 0 ), Max( rect.y, 0 ), Min( rect.x + rect.width, scene.Width() ), Min( rect.y + rect.height, scene.Height() ) };
	return ( inside.right > inside.left && inside.bottom > inside.top ) ? std::optional( inside ) : std::nullopt;
}

// A failed build leaves nothing to trace this frame; a full update would not help it, so the update stands.
// An update that does not trace builds nothing; the BLAS cache stays for the frame that traces again.
bool idD3D12Context::UpdateGpuScene( const gpuSceneUpdate_t & update, gpuSceneStats_t & stats ) {
	recorder.EndPass();
	recorder.SetSceneTables( std::nullopt );
	lightClusters.Drop();
	lightGrid.Drop();
	const uint32 sceneBefore = gpuScene.SceneId();
	const bool applied = gpuScene.Update( update );
	// another world: what the cache holds lies in its place
	if ( gpuScene.SceneId() != sceneBefore ) {
		irradianceCache.Reset();
		irradianceVolume.Reset();
	}
	if ( applied && gpuScene.Traces() ) {
		static_cast<void>( rayTracing.Build( graph, gpuScene, ( groups.Depth() > 0 ) ? &groups : nullptr, stats ) );
	} else {
		rayTracing.Invalidate();
		stats = {};
		stats.refusal = applied ? gpuSceneRefusal_t::NONE : gpuScene.Refusal();
	}
	recorder.Invalidate();
	return applied;
}

// R21. The tables stand until the next update of the scene.
bool idD3D12Context::SetGpuSceneSpaces( std::span<const gpuSceneSpace_t> spaces ) {
	recorder.SetSceneTables( std::nullopt );
	if ( device.IsLost() || !gpuScene.Valid() || gpuScene.MaterialTable().buffer == nullptr ) {
		return false;
	}
	recorder.EndPass();
	const bool written = gpuScene.WriteSpaces( spaces );
	recorder.Invalidate();
	if ( written ) {
		recorder.SetSceneTables( idD3D12DrawRecorder::sceneTables_t{ gpuScene.SpaceTable().srv.index, gpuScene.MaterialTable().srv.index, gpuScene.TableReads() } );
	}
	return written;
}

// The gamma phase only: the pass writes radiance encoded as the composite leaves the scene.
bool idD3D12Context::DrawScreenFog( const screenFog_t & fog, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !hdrScene || !recorder.HdrGamma() || recorder.GBuffer() || device.IsLost() ) {
		return false;
	}
	recorder.EndPass();
	const float exposure = ( fog.blend == screenFog_t::blend_t::MULTIPLY ) ? 1.0f : preExposure;
	const bool drawn = screenFog.Draw( graph, scene, fog, view, viewport, exposure, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
	return drawn;
}

bool idD3D12Context::DrawScreenLights( const screenLightSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !recorder.Lights() || device.IsLost() ) {
		return false;
	}
	recorder.EndPass();
	const bool drawn = rtPasses.ScreenLights( graph, scene, rayTracing, gpuScene, lightClusters, settings, view, viewport, preExposure,
		( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
	return drawn;
}

bool idD3D12Context::BuildLightClusters( const rtView_t & view, const renderRect_t & viewport ) {
	recorder.EndPass();
	const bool built = lightClusters.Build( graph, gpuScene, view, viewport, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
	return built;
}

void idD3D12Context::DrawLightClusterDebug( const rtView_t & view, const renderRect_t & viewport ) {
	recorder.EndPass();
	lightClusters.Debug( graph, scene, view, viewport, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

void idD3D12Context::DrawRayTracingDebug( rtDebug_t mode, const rtView_t & view, const renderRect_t & viewport ) {
	if ( mode == rtDebug_t::NONE || device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	rtPasses.Debug( graph, scene, rayTracing, gpuScene, mode, view, viewport, preExposure, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

void idD3D12Context::TraceRayTracedReflections( const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !settings.enabled || !hdrScene || recorder.HdrGamma() || device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	rtPasses.TraceReflections( graph, scene, rtHistory, rayTracing, gpuScene, settings, view, viewport, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

void idD3D12Context::TraceRayTracedIndirect( const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !settings.enabled || !hdrScene || recorder.HdrGamma() || device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	if ( !settings.cache && irradianceCache.Held() ) {
		irradianceCache.Release();
	}
	if ( !settings.volume && irradianceVolume.Held() ) {
		irradianceVolume.Release();
	}
	rtPasses.TraceIndirect( graph, scene, rtHistory, rayTracing, gpuScene, settings, view, viewport, preExposure, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

void idD3D12Context::DrawRayTracedReflections( const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !settings.enabled || !hdrScene || recorder.HdrGamma() || device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	rtPasses.CompositeReflections( graph, scene, settings, view, viewport, preExposure, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

void idD3D12Context::DrawRayTracedIndirect( const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {
	if ( !settings.enabled || !hdrScene || recorder.HdrGamma() || device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	rtPasses.CompositeIndirect( graph, scene, settings, view, viewport, preExposure, ( groups.Depth() > 0 ) ? &groups : nullptr );
	recorder.Invalidate();
}

void idD3D12Context::DrawGBufferDebug( gbufferDebug_t mode, const renderRect_t & viewport ) {
	if ( mode == gbufferDebug_t::NONE || device.IsLost() || !scene.GBuffer( 0 ).resource ) {
		return;
	}
	recorder.EndPass();
	std::array<d3d12Descriptor_t, idD3D12SceneTarget::GBUFFER_TARGETS> views;
	std::vector<d3d12GraphUse_t> uses;
	for ( size_t i = 0; i < views.size(); i++ ) {
		uses.push_back( { SceneImport( "GBuffer", scene.GBuffer( i ) ), d3d12GraphAccess_t::SRV } );
		views[i] = scene.GBuffer( i ).srv;
	}
	uses.push_back( { SceneImport( "Output", scene.Color() ), d3d12GraphAccess_t::RTV, 0, true } );
	RecordPass( "gbuffer debug", d3d12GraphPass_t::RASTER, uses,
		[this, views, mode, viewport] { passes.GBufferDebug( views, mode, scene.Rtv( false ), scene.OutputId( false ), viewport ); } );
	recorder.Invalidate();
}

void idD3D12Context::CopyDepthToTexture( textureHandle_t texture, int x, int y, int width, int height ) {
	if ( device.IsLost() ) {
		return;
	}
	recorder.EndPass();
	copies.Depth( texture, x, y, width, height );
	recorder.Invalidate();
}

d3d12TextureCheckResult_t idD3D12Context::CheckTextures() {
	FlushGraph();
	idD3D12TextureCheck check( device, *this, barriers, graveyard );
	return check.Run( textures );
}

// r_d3d12CaptureBackBuffer reads what Present would show, so a wrong row flip in the blit makes the
// capture differ from the scene's; Present then blits into the same back buffer again.
void idD3D12Context::ReadOutputPixels( int x, int y, int width, int height, byte * rgb ) {
	FlushGraph();
	if ( r_d3d12CaptureBackBuffer.GetBool() && swapChain ) {
		idD3D12SwapChain::backBuffer_t & back = swapChain->Current();
		BlitToBackBuffer( back );
		readback.Read( *back.resource.Get(), back.state, x, y, width, height, rgb, true );
		return;
	}
	idD3D12SceneTarget::surface_t & source = scene.Color();
	readback.Read( *source.resource.Get(), source.state, x, y, width, height, rgb, false );
}

void idD3D12Context::Resize( int width, int height ) {
	if ( width <= 0 || height <= 0 || !swapChain ) {
		return;
	}
	if ( width == swapChain->Width() && height == swapChain->Height() ) {
		return;
	}
	WaitIdle();
	swapChain->Resize( width, height );
	RecreateScene( scene.OutputFloat() );
	// the old scene target dies after the next wait: a leak shows as memory that grows from resize to resize
	const d3d12VideoMemory_t memory = device.VideoMemory();
	common->DPrintf( "d3d12: output resized to %d x %d; %d graves, %.1f MB of video memory in use\n", width, height, graveyard.Pending(),
		static_cast<double>( memory.used ) / ( 1024.0 * 1024.0 ) );
}

void idD3D12Context::SetSrgb( bool enable ) {
	recorder.SetSrgb( enable );
}

// The ramp's upload is a pass of the frame's graph, after the passes that read the old one.
void idD3D12Context::SetGamma( const d3d12GammaRamp_t & ramp ) {
	recorder.EndPass();
	if ( !device.IsLost() ) {
		passes.SetGamma( ramp );
	}
}

// Built-in programs at Init, material programs at a level load: both before a frame draws with them.
programHandle_t idD3D12Context::CreateProgram( shaderHandle_t vertex, shaderHandle_t fragment, const char * name, programInfo_t & info ) {
	const programHandle_t handle = shaders.CreateProgram( vertex, fragment, name, info );
	if ( handle != programHandle_t::NONE && !device.IsLost() ) {
		pipelines.Warm( shaders.Program( handle ) );
	}
	return handle;
}

// The journal is written here too, so a run that crashes later still warms the next one.
void idD3D12Context::EndLevelLoad() {
	const idD3D12PipelineFactory::stats_t level = pipelines.TakeLevelStats();
	common->Printf( "d3d12 pipelines: %d warmed for the level in %.1f ms; %d made by draws since the last load in %.1f ms; %d of both from the library\n",
		level.warmed, static_cast<double>( level.warmMicroseconds ) / 1000.0, level.drawn, static_cast<double>( level.drawnMicroseconds ) / 1000.0,
		level.loaded );
	SavePipelines( false );
	hdr.ResetExposure();
	rtHistory.Drop();
	nrd.Restart();
	taaHistory.Drop();
	fsr.Drop( PendingFence() );
}

// The file system outlives the renderer (common's Shutdown), but not a failed Init.
void idD3D12Context::SavePipelines( bool withLibrary ) {
	if ( fileSystem == nullptr || !fileSystem->IsInitialized() ) {
		return;
	}
	if ( journal.Dirty() && WriteSaved( JOURNAL_FILE, journal.Write() ) ) {
		journal.MarkSaved();
	}
	if ( withLibrary && pipelineLibrary && pipelineLibrary->Dirty() && WriteSaved( LIBRARY_FILE, pipelineLibrary->Write() ) ) {
		pipelineLibrary->MarkSaved();
	}
}

void idD3D12Context::PrintInfo() const {
	device.PrintInfo();
	const auto Version = []( uint64 version ) {
		return idStr( va( "%u.%u.%u.%u", static_cast<unsigned>( version >> 48 ), static_cast<unsigned>( ( version >> 32 ) & 0xFFFF ),
			static_cast<unsigned>( ( version >> 16 ) & 0xFFFF ), static_cast<unsigned>( version & 0xFFFF ) ) );
	};
	common->Printf( "D3D12 shader compiler: dxcompiler.dll %s compiled %d, %d from the cache in %.1f ms; %d stages, %d programs\n",
		Version( library.dxcVersion ).c_str(), hlslCompiler.Compiled(), hlslCompiler.CacheHits(), hlslCompiler.Milliseconds(), shaders.NumStages(),
		shaders.NumPrograms() );
	const idD3D12PipelineFactory::stats_t & made = pipelines.TotalStats();
	common->Printf( "D3D12 pipelines: %d PSOs, %d warmed from the journal and %d made by draws, %d from the library; %d depth biases; depth bounds %s\n",
		pipelines.Num(), made.warmed, made.drawn, made.loaded, pipelines.Bias().Num(), device.Features().depthBounds ? "in every PSO" : "unsupported" );
	common->Printf( "D3D12 pipeline journal: %d keys of %d programs; library %s\n", journal.NumEntries(), journal.NumPrograms(),
		!pipelineLibrary ? "off" : pipelineLibrary->FromFile() ? va( "opened over %.1f MB", Megabytes( pipelineLibrary->FileBytes() ) )
															   : "new" );
	common->Printf( "D3D12 GPU timers: %s, %.3f MHz; the frame timer and %d x %d r_pix slots\n", timers.Available() ? "on" : "off",
		static_cast<double>( timers.Frequency() ) / 1.0e6, TIMESTAMP_SETS, idD3D12GpuTimers::SLOTS_PER_SET );
	if ( swapChain ) {
		common->Printf( "D3D12 swap chain: %d x %d, %u flip-discard buffers, %s\n", swapChain->Width(), swapChain->Height(), idD3D12SwapChain::BUFFERS,
			swapChain->Hdr10() ? "10-bit ST 2084 over Rec.2020" : "8-bit sRGB" );
	}
	common->Printf( "D3D12 scene target: %d x %d, %s + D24S8, %s writes, gamma %s; constants %llu MB in %d pages, staging %llu MB in %d pages\n",
		scene.Width(), scene.Height(), scene.OutputFloat() ? "RGBA16F" : "RGBA8",
		scene.OutputFloat() ? "float" : recorder.Srgb() ? "sRGB"
														: "UNORM",
		passes.GammaIsIdentity() ? "identity" : "through the LUT",
		static_cast<unsigned long long>( constants.Size() >> 20 ), constants.Pages(), static_cast<unsigned long long>( staging.Size() >> 20 ), staging.Pages() );
	common->Printf( "D3D12 buffers: %d, FRAME %.1f MB in %s, STATIC %.1f MB in DEFAULT heaps; %.1f MB CPU mirrors\n", buffers.Num(),
		Megabytes( buffers.Bytes( bufferUsage_t::FRAME ) ), D3D12_PlacementName( buffers.FramePlacement() ), Megabytes( buffers.Bytes( bufferUsage_t::STATIC ) ),
		Megabytes( buffers.MirrorBytes() ) );
	common->Printf( "D3D12 render graph: %d pooled resources, %.1f MB%s\n", resourcePool.Num(), Megabytes( resourcePool.Bytes() ),
		resourcePool.Placed() ? va( " (%d heaps%s, %.1f MB; at most %.1f MB placed at once in the last frame; given up for one %d times)",
									resourcePool.Heaps(), resourcePool.ByKind() ? " by kind" : "", Megabytes( resourcePool.HeapBytes() ),
									Megabytes( resourcePool.PeakPlacedBytes() ), resourcePool.Consolidations() )
							  : " (committed)" );
	common->Printf( "D3D12 ray tracing filters: NRD %.1f MB, r_rtReference means %.1f MB; TAA history %.1f MB of the graph's\n", Megabytes( nrd.Bytes() ),
		Megabytes( rtHistory.Bytes() ), Megabytes( taaHistory.Bytes() ) );
	common->Printf( "D3D12 textures: %d, %.1f MB; shader-visible SRVs %d of %u, samplers %d of %u; unaligned BC %s, anisotropic point mips %s\n",
		textures.Num(), textures.Bytes() / ( 1024.0 * 1024.0 ), srvPool.Used(), SHADER_VISIBLE_SRVS, samplers.Used(), idD3D12SamplerHeap::SIZE,
		device.Features().unalignedBlocks ? "yes" : "decoded",
		device.Features().anisoPointMip ? "yes" : "no" );
}
