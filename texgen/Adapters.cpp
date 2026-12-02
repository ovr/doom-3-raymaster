// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Runtime.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <dxgi.h>

namespace texgen {

std::vector<AdapterInfo> ListAdapters() {
	std::vector<AdapterInfo> adapters;
	IDXGIFactory1 * factory = nullptr;
	if ( FAILED( CreateDXGIFactory1( IID_PPV_ARGS( &factory ) ) ) ) {
		return adapters;
	}
	// the order DirectML counts its device index in
	IDXGIAdapter1 * adapter = nullptr;
	for ( UINT i = 0; factory->EnumAdapters1( i, &adapter ) != DXGI_ERROR_NOT_FOUND; i++ ) {
		DXGI_ADAPTER_DESC1 desc = {};
		if ( SUCCEEDED( adapter->GetDesc1( &desc ) ) ) {
			AdapterInfo info;
			info.index = static_cast<int>( i );
			info.memory = desc.DedicatedVideoMemory;
			info.software = ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) != 0;
			const int length = WideCharToMultiByte( CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr );
			if ( length > 1 ) {
				info.name.resize( static_cast<size_t>( length ) - 1 );
				WideCharToMultiByte( CP_UTF8, 0, desc.Description, -1, info.name.data(), length, nullptr, nullptr );
			}
			adapters.push_back( std::move( info ) );
		}
		adapter->Release();
	}
	factory->Release();
	return adapters;
}

int BestAdapter() {
	int best = 0;
	uint64_t memory = 0;
	for ( const AdapterInfo & adapter : ListAdapters() ) {
		if ( !adapter.software && adapter.memory > memory ) {
			best = adapter.index;
			memory = adapter.memory;
		}
	}
	return best;
}

} // namespace texgen
