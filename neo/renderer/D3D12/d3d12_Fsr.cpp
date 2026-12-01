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

#include <string>
#endif

#if !defined( USE_FSR )

struct idD3D12Fsr::library_t {};

idD3D12Fsr::idD3D12Fsr( const idD3D12Device & ) {
	status = "not in this build (tools/fsr/install-fidelityfx-sdk.ps1)";
}

#else

namespace {

constexpr const char * LOADER_DLL = "amd_fidelityfx_loader_dx12.dll";
constexpr const char * UPSCALER_DLL = "amd_fidelityfx_upscaler_dx12.dll";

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

}

struct idD3D12Fsr::library_t {
	idD3D12Module					upscaler;
	idD3D12Module					loader;		// freed first: it may hold the upscaler's functions
	PfnFfxCreateContext				createContext = nullptr;
	PfnFfxDestroyContext			destroyContext = nullptr;
	PfnFfxConfigure					configure = nullptr;
	PfnFfxQuery						query = nullptr;
	PfnFfxDispatch					dispatch = nullptr;
};

idD3D12Fsr::idD3D12Fsr( const idD3D12Device & device ) {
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

#endif

idD3D12Fsr::~idD3D12Fsr() = default;

const idD3D12Fsr::version_t * idD3D12Fsr::Newest( int major ) const {
	const version_t * newest = nullptr;
	for ( const version_t & version : versions ) {
		if ( ( major == 0 || version.number[0] == major ) && ( newest == nullptr || version.number > newest->number ) ) {
			newest = &version;
		}
	}
	return newest;
}
