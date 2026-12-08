// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Device.h"
#include "d3d12_Fsr.h"

#if defined( USE_FSR )
#include <api/include/dx12/ffx_api_dx12.h>
#include <upscalers/include/ffx_upscale.h>

#include <atomic>
#include <limits>
#include <string>
#endif

#if !defined( USE_FSR )

struct idD3D12Fsr::library_t {};
struct idD3D12Fsr::context_t {};

idD3D12Fsr::idD3D12Fsr( const idD3D12Device & owner ) : device( owner ) {
	status = "not in this build (D3BFG_FSR: third_party/FidelityFX-SDK)";
}

bool idD3D12Fsr::Prepare( int, uint32, uint32, const version_t *, bool, uint64 ) {
	return false;
}

bool idD3D12Fsr::Dispatch( ID3D12GraphicsCommandList4 &, int, const dispatch_t & ) {
	return false;
}

const idStr & idD3D12Fsr::Running( int ) const {
	static const idStr none;
	return none;
}

std::optional<std::array<uint32, 2>> idD3D12Fsr::QueryRenderSize( int, uint32, uint32, fsrQuality_t ) const {
	return std::nullopt;
}

std::optional<uint32> idD3D12Fsr::QueryJitterPhases( int, uint32, uint32 ) const {
	return std::nullopt;
}

std::optional<std::array<float, 2>> idD3D12Fsr::QueryJitter( int, uint32, uint32 ) const {
	return std::nullopt;
}

void idD3D12Fsr::Drop( uint64 ) {
}

void idD3D12Fsr::Retire( uint64 ) {
}

uint32 idD3D12Fsr::Messages() {
	return 0;
}

#else

namespace {

constexpr const char * LOADER_DLL = "amd_fidelityfx_loader_dx12.dll";
constexpr const char * UPSCALER_DLL = "amd_fidelityfx_upscaler_dx12.dll";
// the first frame of a history has no time since the one before
constexpr float FIRST_FRAME_MS = 1000.0f / 60.0f;
std::atomic<uint32> messages = 0;

template<typename F>
bool Resolve( HMODULE module, const char * name, F & function ) {
	function = reinterpret_cast<F>( reinterpret_cast<void *>( GetProcAddress( module, name ) ) );
	return function != nullptr;
}

// The DLL itself only from the exe's folder; its imports (the VC++ runtime, dxgi) from there or System32.
// nullptr with why in reason.
HMODULE LoadNextToExe( const char * name, idStr & reason ) {
	std::array<wchar_t, 4096> exe = {};
	const DWORD length = GetModuleFileNameW( nullptr, exe.data(), static_cast<DWORD>( exe.size() ) );
	std::wstring path( exe.data(), ( length < exe.size() ) ? length : 0 );
	path.resize( path.find_last_of( L'\\' ) + 1 );
	for ( const char * c = name; *c != '\0'; c++ ) {
		path += static_cast<wchar_t>( *c );
	}
	HMODULE module = LoadLibraryExW( path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 );
	if ( module == nullptr ) {
		const DWORD error = GetLastError();
		if ( GetFileAttributesW( path.c_str() ) == INVALID_FILE_ATTRIBUTES ) {
			reason = va( "%s is not next to the exe", name );
		} else if ( error == ERROR_MOD_NOT_FOUND ) {
			reason = va( "%s needs the Visual C++ 2015-2022 runtime (MSVCP140.dll), which is not installed", name );
		} else {
			reason = va( "%s does not load (error %lu)", name, error );
		}
	}
	return module;
}

// "FSR 4.1.2 *" -> 4, 1, 2: the first three numbers of the name
std::array<int, 3> VersionNumber( const char * name ) {
	std::array<int, 3> number = {};
	size_t part = 0;
	for ( const char * c = name; *c != '\0' && part < number.size(); ) {
		if ( *c >= '0' && *c <= '9' ) {
			int value = 0;
			for ( ; *c >= '0' && *c <= '9'; c++ ) {
				value = value * 10 + ( *c - '0' );
			}
			number[part++] = value;
		} else {
			c++;
		}
	}
	return number;
}

// FFX's checks (FFX_UPSCALE_ENABLE_DEBUG_CHECKING, with r_debugContext) on the thread that records.
void FfxMessage( uint32_t type, const wchar_t * message ) {
	char text[1024];
	idStr::snPrintf( text, static_cast<int>( sizeof( text ) ), "%ls", ( message != nullptr ) ? message : L"" );
	common->Printf( "ffx %s: %s\n", ( type == FFX_API_MESSAGE_TYPE_ERROR ) ? "error" : "warning", text );
	messages++;
}

// With enhanced barriers the graph hands FSR its resources in COMMON, the one layout its legacy barriers share.
FfxApiResource Input( ID3D12Resource * resource, bool inCommon ) {
	const uint32_t state = inCommon ? FFX_API_RESOURCE_STATE_COMMON : FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
	return ( resource != nullptr ) ? ffxApiGetResourceDX12( resource, state ) : FfxApiResource{};
}

}

struct idD3D12Fsr::library_t {
	idD3D12Module upscaler;
	idD3D12Module loader; // freed first: it may hold the upscaler's functions
	PfnFfxCreateContext createContext = nullptr;
	PfnFfxDestroyContext destroyContext = nullptr;
	PfnFfxConfigure configure = nullptr;
	PfnFfxQuery query = nullptr;
	PfnFfxDispatch dispatch = nullptr;
};

// Destroyed only once no list that may use it is pending: the owner retires it, or waits for the device first.
struct idD3D12Fsr::context_t {
	const idD3D12Device & device;
	PfnFfxDestroyContext destroy;
	ffxContext handle = nullptr;
	uint32 width = 0;
	uint32 height = 0;
	uint64 version = 0; // the override's id, 0 none
	bool debugChecking = false;
	idStr running;
	bool dispatched = false; // the last dispatch's, which a new history must differ from
	bool failing = false;	 // the last dispatch failed: said once per run of failures
	uint32 epoch = 0;
	uint32 sequence = 0;
	std::array<uint32, 2> renderSize = {};
	std::array<uint32, 2> outputSize = {};

	context_t( const idD3D12Device & owner, PfnFfxDestroyContext destroyContext ) : device( owner ), destroy( destroyContext ) {}
	~context_t() {
		if ( handle != nullptr ) {
			device.BeginForeignCalls();
			destroy( &handle, nullptr );
			device.EndForeignCalls();
		}
	}
	context_t( const context_t & ) = delete;
	context_t & operator=( const context_t & ) = delete;
};

idD3D12Fsr::idD3D12Fsr( const idD3D12Device & owner ) : device( owner ) {
	auto loaded = std::make_unique<library_t>();
	// the upscaler first: the loader takes a module of that name already there before it searches
	idStr reason;
	loaded->upscaler.reset( LoadNextToExe( UPSCALER_DLL, reason ) );
	if ( loaded->upscaler ) {
		loaded->loader.reset( LoadNextToExe( LOADER_DLL, reason ) );
	}
	if ( !loaded->upscaler || !loaded->loader ) {
		status = "not available: " + reason;
		return;
	}
	HMODULE loader = loaded->loader.get();
	if ( !Resolve( loader, "ffxCreateContext", loaded->createContext ) || !Resolve( loader, "ffxDestroyContext", loaded->destroyContext )
		|| !Resolve( loader, "ffxConfigure", loaded->configure ) || !Resolve( loader, "ffxQuery", loaded->query )
		|| !Resolve( loader, "ffxDispatch", loaded->dispatch ) ) {
		status = va( "not available: %s lacks an FFX API function", LOADER_DLL );
		return;
	}

	ffxQueryDescGetVersions query = {};
	query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
	query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	query.device = &device.Get();
	uint64_t count = 0;
	query.outputCount = &count;
	std::vector<uint64_t> ids;
	std::vector<const char *> names;
	device.BeginForeignCalls();
	bool listed = loaded->query( nullptr, &query.header ) == FFX_API_RETURN_OK && count > 0;
	if ( listed ) {
		ids.resize( count );
		names.resize( count );
		query.versionIds = ids.data();
		query.versionNames = names.data();
		listed = loaded->query( nullptr, &query.header ) == FFX_API_RETURN_OK;
	}
	device.EndForeignCalls();
	if ( !listed ) {
		status = "not available: no FSR version for this device";
		return;
	}
	for ( uint64_t i = 0; i < count; i++ ) {
		const char * name = ( names[i] != nullptr ) ? names[i] : "";
		versions.push_back( { ids[i], va( "FSR %s", name ), VersionNumber( name ) } );
	}
	for ( const version_t & version : versions ) {
		status += va( "%s%s", status.IsEmpty() ? "" : ", ", version.name.c_str() );
	}
	library = std::move( loaded );
}

bool idD3D12Fsr::Prepare( int eye, uint32 width, uint32 height, const version_t * version, bool debugChecking, uint64 fence ) {
	if ( !library || eye < 0 || eye >= static_cast<int>( eyes.size() ) || width == 0 || height == 0 ) {
		return false;
	}
	const uint64 id = ( version != nullptr ) ? version->id : 0;
	std::unique_ptr<context_t> & current = eyes[eye];
	if ( current && current->width == width && current->height == height && current->version == id && current->debugChecking == debugChecking ) {
		return true;
	}
	// a refused context is not asked for again: every try costs FFX's resources and pipelines
	const refusal_t wanted = { width, height, id, debugChecking };
	if ( refusals[eye] == wanted ) {
		return false;
	}
	if ( current ) {
		retired.emplace_back( std::move( current ), fence );
	}

	auto made = std::make_unique<context_t>( device, library->destroyContext );
	ffxCreateContextDescUpscale upscale = {};
	upscale.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	// dynamic resolution: a preset of another render size runs on the same context (FSR 4 checks the ratio)
	upscale.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INFINITE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION
		| ( debugChecking ? FFX_UPSCALE_ENABLE_DEBUG_CHECKING : 0u );
	upscale.maxRenderSize = { width, height };
	upscale.maxUpscaleSize = { width, height };
	upscale.fpMessage = FfxMessage;
	ffxCreateBackendDX12Desc backend = {};
	backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
	backend.device = &device.Get();
	ffxCreateContextDescUpscaleVersion apiVersion = {};
	apiVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
	apiVersion.version = FFX_UPSCALER_VERSION;
	ffxOverrideVersion override = {};
	override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
	override.versionId = id;
	upscale.header.pNext = &backend.header;
	backend.header.pNext = &apiVersion.header;
	apiVersion.header.pNext = ( id != 0 ) ? &override.header : nullptr;

	ffxQueryGetProviderVersion provider = {};
	provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
	device.BeginForeignCalls();
	const ffxReturnCode_t result = library->createContext( &made->handle, &upscale.header, nullptr );
	if ( result == FFX_API_RETURN_OK ) {
		library->query( &made->handle, &provider.header );
	}
	device.EndForeignCalls();
	if ( result != FFX_API_RETURN_OK || made->handle == nullptr ) {
		made->handle = nullptr;
		common->Warning( "d3d12: FSR: ffxCreateContext failed (%u) for %u x %u%s", result, width, height,
			( version != nullptr ) ? va( ", %s", version->name.c_str() ) : "" );
		refusals[eye] = wanted;
		return false;
	}
	refusals[eye].reset();
	made->width = width;
	made->height = height;
	made->version = id;
	made->debugChecking = debugChecking;
	made->running = va( "FSR %s", ( provider.versionName != nullptr ) ? provider.versionName : "?" );
	common->Printf( "d3d12: %s for eye %d, output up to %u x %u\n", made->running.c_str(), eye, width, height );
	current = std::move( made );
	return true;
}

bool idD3D12Fsr::Dispatch( ID3D12GraphicsCommandList4 & list, int eye, const dispatch_t & dispatch ) {
	context_t * const context = ( library && eye >= 0 && eye < static_cast<int>( eyes.size() ) ) ? eyes[eye].get() : nullptr;
	if ( context == nullptr || dispatch.color == nullptr || dispatch.depth == nullptr || dispatch.motion == nullptr || dispatch.output == nullptr ) {
		return false;
	}
	ffxDispatchDescUpscale desc = {};
	desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	desc.commandList = static_cast<ID3D12GraphicsCommandList *>( &list );
	const bool inCommon = device.EnhancedBarriers();
	desc.color = Input( dispatch.color, inCommon );
	desc.depth = Input( dispatch.depth, inCommon );
	desc.motionVectors = Input( dispatch.motion, inCommon );
	desc.exposure = Input( dispatch.exposure, inCommon );
	desc.reactive = Input( dispatch.reactive, inCommon );
	desc.output = ffxApiGetResourceDX12( dispatch.output, inCommon ? FFX_API_RESOURCE_STATE_COMMON : FFX_API_RESOURCE_STATE_UNORDERED_ACCESS );
	desc.jitterOffset = { dispatch.jitter[0], dispatch.jitter[1] };
	desc.motionVectorScale = { 1.0f, 1.0f };
	desc.renderSize = { dispatch.renderSize[0], dispatch.renderSize[1] };
	desc.upscaleSize = { dispatch.outputSize[0], dispatch.outputSize[1] };
	desc.enableSharpening = false;
	desc.frameTimeDelta = ( dispatch.frameMs > 0.0f ) ? dispatch.frameMs : FIRST_FRAME_MS;
	desc.preExposure = Max( dispatch.preExposure, 1e-20f );
	// the frame after the last one, or that one again (a screenshot): FFX's history is of no older frame
	const bool follows = context->dispatched && dispatch.epoch == context->epoch
		&& ( dispatch.sequence == context->sequence || dispatch.sequence == context->sequence + 1 );
	desc.reset = !follows || dispatch.renderSize != context->renderSize || dispatch.outputSize != context->outputSize;
	desc.cameraNear = dispatch.cameraNear;
	desc.cameraFar = std::numeric_limits<float>::max();
	desc.cameraFovAngleVertical = dispatch.fovY;
	desc.viewSpaceToMetersFactor = d3d12Fsr::METERS_PER_UNIT;
	device.BeginForeignCalls();
	const bool dispatched = library->dispatch( &context->handle, &desc.header ) == FFX_API_RETURN_OK;
	device.EndForeignCalls();
	if ( !dispatched && !context->failing ) {
		common->Warning( "d3d12: FSR: ffxDispatch failed for eye %d", eye );
	}
	context->failing = !dispatched;
	context->dispatched = dispatched;
	if ( dispatched ) {
		context->epoch = dispatch.epoch;
		context->sequence = dispatch.sequence;
		context->renderSize = dispatch.renderSize;
		context->outputSize = dispatch.outputSize;
	}
	return dispatched;
}

const idStr & idD3D12Fsr::Running( int eye ) const {
	static const idStr none;
	return ( eye >= 0 && eye < static_cast<int>( eyes.size() ) && eyes[eye] ) ? eyes[eye]->running : none;
}

std::optional<std::array<uint32, 2>> idD3D12Fsr::QueryRenderSize( int eye, uint32 width, uint32 height, fsrQuality_t quality ) const {
	if ( !library || eye < 0 || eye >= static_cast<int>( eyes.size() ) || !eyes[eye] ) {
		return std::nullopt;
	}
	std::array<uint32, 2> size = {};
	ffxQueryDescUpscaleGetRenderResolutionFromQualityMode query = {};
	query.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
	query.displayWidth = width;
	query.displayHeight = height;
	query.qualityMode = static_cast<uint32_t>( quality );
	query.pOutRenderWidth = &size[0];
	query.pOutRenderHeight = &size[1];
	ffxContext handle = eyes[eye]->handle;
	device.BeginForeignCalls();
	const bool answered = library->query( &handle, &query.header ) == FFX_API_RETURN_OK;
	device.EndForeignCalls();
	return answered ? std::optional( size ) : std::nullopt;
}

std::optional<uint32> idD3D12Fsr::QueryJitterPhases( int eye, uint32 renderWidth, uint32 outputWidth ) const {
	if ( !library || eye < 0 || eye >= static_cast<int>( eyes.size() ) || !eyes[eye] ) {
		return std::nullopt;
	}
	int32_t phases = 0;
	ffxQueryDescUpscaleGetJitterPhaseCount query = {};
	query.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
	query.renderWidth = renderWidth;
	query.displayWidth = outputWidth;
	query.pOutPhaseCount = &phases;
	ffxContext handle = eyes[eye]->handle;
	device.BeginForeignCalls();
	const bool answered = library->query( &handle, &query.header ) == FFX_API_RETURN_OK;
	device.EndForeignCalls();
	return ( answered && phases > 0 ) ? std::optional( static_cast<uint32>( phases ) ) : std::nullopt;
}

std::optional<std::array<float, 2>> idD3D12Fsr::QueryJitter( int eye, uint32 index, uint32 phases ) const {
	if ( !library || eye < 0 || eye >= static_cast<int>( eyes.size() ) || !eyes[eye] ) {
		return std::nullopt;
	}
	std::array<float, 2> jitter = {};
	ffxQueryDescUpscaleGetJitterOffset query = {};
	query.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
	query.index = static_cast<int32_t>( index );
	query.phaseCount = static_cast<int32_t>( phases );
	query.pOutX = &jitter[0];
	query.pOutY = &jitter[1];
	ffxContext handle = eyes[eye]->handle;
	device.BeginForeignCalls();
	const bool answered = library->query( &handle, &query.header ) == FFX_API_RETURN_OK;
	device.EndForeignCalls();
	return answered ? std::optional( jitter ) : std::nullopt;
}

void idD3D12Fsr::Drop( uint64 fence ) {
	for ( std::unique_ptr<context_t> & eye : eyes ) {
		if ( eye ) {
			retired.emplace_back( std::move( eye ), fence );
		}
	}
	refusals = {};
}

uint32 idD3D12Fsr::Messages() {
	return messages;
}

void idD3D12Fsr::Retire( uint64 waitedFence ) {
	std::erase_if( retired, [waitedFence]( const std::pair<std::unique_ptr<context_t>, uint64> & entry ) { return entry.second <= waitedFence; } );
}

#endif

// The device is idle (the owner waits before its members die): the contexts go before the DLLs.
idD3D12Fsr::~idD3D12Fsr() {
	retired.clear();
	for ( std::unique_ptr<context_t> & eye : eyes ) {
		eye.reset();
	}
}

const idD3D12Fsr::version_t * idD3D12Fsr::Newest( int major ) const {
	const version_t * newest = nullptr;
	for ( const version_t & version : versions ) {
		if ( ( major == 0 || version.number[0] == major ) && ( newest == nullptr || version.number > newest->number ) ) {
			newest = &version;
		}
	}
	return newest;
}

const idD3D12Fsr::version_t * idD3D12Fsr::Pick( fsrVersion_t version ) const {
	const int major = ( version == fsrVersion_t::FSR4 ) ? 4 : ( version == fsrVersion_t::FSR3 ) ? 3
																								: 0;
	const version_t * picked = Newest( major );
	return ( picked != nullptr ) ? picked : Newest();
}
