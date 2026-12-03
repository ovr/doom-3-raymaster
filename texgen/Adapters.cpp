// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Runtime.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <dxgi1_4.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <cwchar>
#include <map>

namespace texgen {

namespace {

[[nodiscard]] IDXGIAdapter1 * OpenAdapter( int index ) {
	IDXGIFactory1 * factory = nullptr;
	if ( index < 0 || FAILED( CreateDXGIFactory1( IID_PPV_ARGS( &factory ) ) ) ) {
		return nullptr;
	}
	IDXGIAdapter1 * adapter = nullptr;
	if ( factory->EnumAdapters1( static_cast<UINT>( index ), &adapter ) == DXGI_ERROR_NOT_FOUND ) {
		adapter = nullptr;
	}
	factory->Release();
	return adapter;
}

[[nodiscard]] std::string Utf8( const wchar_t * text ) {
	std::string result;
	const int length = WideCharToMultiByte( CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr );
	if ( length > 1 ) {
		result.resize( static_cast<size_t>( length ) - 1 );
		WideCharToMultiByte( CP_UTF8, 0, text, -1, result.data(), length, nullptr, nullptr );
	}
	return result;
}

// the values of a counter with "(*)", one per instance; of the last collected sample
[[nodiscard]] std::vector<std::pair<std::wstring, double>> CounterValues( PDH_HCOUNTER counter ) {
	std::vector<std::pair<std::wstring, double>> values;
	DWORD size = 0;
	DWORD count = 0;
	if ( counter == nullptr || PdhGetFormattedCounterArrayW( counter, PDH_FMT_DOUBLE, &size, &count, nullptr ) != static_cast<PDH_STATUS>( PDH_MORE_DATA ) ) {
		return values;
	}
	// the items and behind them their names, in bytes
	std::vector<uint64_t> buffer( size / sizeof( uint64_t ) + 1 );
	auto * const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>( buffer.data() );
	if ( PdhGetFormattedCounterArrayW( counter, PDH_FMT_DOUBLE, &size, &count, items ) != ERROR_SUCCESS ) {
		return values;
	}
	for ( DWORD i = 0; i < count; i++ ) {
		if ( items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA ) {
			values.emplace_back( items[i].szName, items[i].FmtValue.doubleValue );
		}
	}
	return values;
}

} // namespace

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
			info.name = Utf8( desc.Description );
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

bool VideoMemory( int index, uint64_t & budget, uint64_t & usage ) {
	IDXGIAdapter1 * const adapter = OpenAdapter( index );
	if ( adapter == nullptr ) {
		return false;
	}
	IDXGIAdapter3 * adapter3 = nullptr;
	DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
	bool ok = false;
	if ( SUCCEEDED( adapter->QueryInterface( IID_PPV_ARGS( &adapter3 ) ) ) ) {
		ok = SUCCEEDED( adapter3->QueryVideoMemoryInfo( 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info ) );
		adapter3->Release();
	}
	adapter->Release();
	budget = info.Budget;
	usage = info.CurrentUsage;
	return ok;
}

uint64_t FreeSystemMemory() {
	MEMORYSTATUSEX status = {};
	status.dwLength = sizeof( status );
	return GlobalMemoryStatusEx( &status ) ? status.ullAvailPhys : 0;
}

struct GpuMonitor::Impl {
	PDH_HQUERY query = nullptr;
	PDH_HCOUNTER engines = nullptr;
	PDH_HCOUNTER memory = nullptr;
};

GpuMonitor::GpuMonitor() : impl( std::make_unique<Impl>() ) {
	if ( PdhOpenQueryW( nullptr, 0, &impl->query ) != ERROR_SUCCESS ) {
		impl->query = nullptr;
		return;
	}
	// the English names: the counters are translated with Windows
	if ( PdhAddEnglishCounterW( impl->query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &impl->engines ) != ERROR_SUCCESS ) {
		impl->engines = nullptr;
	}
	if ( PdhAddEnglishCounterW( impl->query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &impl->memory ) != ERROR_SUCCESS ) {
		impl->memory = nullptr;
	}
	PdhCollectQueryData( impl->query );
}

GpuMonitor::~GpuMonitor() {
	if ( impl->query != nullptr ) {
		PdhCloseQuery( impl->query );
	}
}

bool GpuMonitor::Sample( int index, GpuStatus & status ) {
	status = {};
	IDXGIAdapter1 * const adapter = OpenAdapter( index );
	DXGI_ADAPTER_DESC1 desc = {};
	if ( adapter == nullptr || FAILED( adapter->GetDesc1( &desc ) ) ) {
		if ( adapter != nullptr ) {
			adapter->Release();
		}
		return false;
	}
	adapter->Release();
	status.name = Utf8( desc.Description );
	status.dedicated = desc.DedicatedVideoMemory;
	static_cast<void>( VideoMemory( index, status.budget, status.processUsage ) );
	if ( impl->query == nullptr || PdhCollectQueryData( impl->query ) != ERROR_SUCCESS ) {
		return true;
	}

	// an instance is "pid_1234_luid_0x00000000_0x0000ABCD_phys_0_eng_3_engtype_3D", one per process and engine
	wchar_t luid[40];
	swprintf( luid, std::size( luid ), L"luid_0x%08lX_0x%08lX", static_cast<unsigned long>( desc.AdapterLuid.HighPart ), static_cast<unsigned long>( desc.AdapterLuid.LowPart ) );
	std::map<int, double> engines;
	for ( const auto & [name, value] : CounterValues( impl->engines ) ) {
		const size_t engine = name.find( L"_eng_" );
		if ( name.find( luid ) != std::wstring::npos && engine != std::wstring::npos ) {
			engines[static_cast<int>( std::wcstol( name.c_str() + engine + 5, nullptr, 10 ) )] += value;
		}
	}
	for ( const auto & [engine, load] : engines ) {
		status.load = std::max( status.load, static_cast<float>( std::min( load, 100.0 ) ) );
	}
	for ( const auto & [name, value] : CounterValues( impl->memory ) ) {
		if ( name.find( luid ) != std::wstring::npos ) {
			status.used = static_cast<uint64_t>( value );
		}
	}
	return true;
}

} // namespace texgen
