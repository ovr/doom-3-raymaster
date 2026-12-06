// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "win_local.h"
#include "win_hdr.h"

namespace {

// precompiled.h pins WINVER to 0x501 and windows.h declares the display config API from 0x601 on:
// these mirror wingdi.h of SDK 10.0.26100 (the 24H2 parts included), the calls come from user32 by name.
constexpr UINT32 DISPCFG_ONLY_ACTIVE_PATHS = 0x00000002;
constexpr UINT32 DISPCFG_GET_SOURCE_NAME = 1;
constexpr UINT32 DISPCFG_GET_ADVANCED_COLOR_INFO = 9;
constexpr UINT32 DISPCFG_SET_ADVANCED_COLOR_STATE = 10;
// Windows 11 24H2: HDR apart from "advanced color", which there is also SDR auto colour management
constexpr UINT32 DISPCFG_GET_ADVANCED_COLOR_INFO_2 = 15;
constexpr UINT32 DISPCFG_SET_HDR_STATE = 16;
constexpr UINT32 DISPCFG_COLOR_MODE_WCG = 1;
constexpr UINT32 DISPCFG_COLOR_MODE_HDR = 2;

// bits of dispCfgColorInfo_t::value
constexpr UINT32 COLOR_SUPPORTED = 1 << 0;
constexpr UINT32 COLOR_ENABLED = 1 << 1;
constexpr UINT32 COLOR_WIDE_ENFORCED = 1 << 2;
constexpr UINT32 COLOR_FORCE_DISABLED = 1 << 3;
// bits of dispCfgColorInfo2_t::value
constexpr UINT32 COLOR2_LIMITED_BY_POLICY = 1 << 3;
constexpr UINT32 COLOR2_HDR_SUPPORTED = 1 << 4;

struct dispCfgPathSource_t {
	LUID adapterId;
	UINT32 id;
	UINT32 modeInfoIdx;
	UINT32 statusFlags;
};

struct dispCfgPathTarget_t {
	LUID adapterId;
	UINT32 id;
	UINT32 modeInfoIdx;
	UINT32 outputTechnology;
	UINT32 rotation;
	UINT32 scaling;
	UINT32 refreshRateNumerator;
	UINT32 refreshRateDenominator;
	UINT32 scanLineOrdering;
	BOOL targetAvailable;
	UINT32 statusFlags;
};

struct dispCfgPath_t {
	dispCfgPathSource_t source;
	dispCfgPathTarget_t target;
	UINT32 flags;
};

// never read, the query only wants room for them
struct dispCfgMode_t {
	UINT64 opaque[8];
};

struct dispCfgHeader_t {
	UINT32 type;
	UINT32 size;
	LUID adapterId;
	UINT32 id;
};

struct dispCfgSourceName_t {
	dispCfgHeader_t header;
	WCHAR viewGdiDeviceName[CCHDEVICENAME];
};

struct dispCfgColorInfo_t {
	dispCfgHeader_t header;
	UINT32 value;
	UINT32 colorEncoding;
	UINT32 bitsPerColorChannel;
};

struct dispCfgColorInfo2_t {
	dispCfgHeader_t header;
	UINT32 value;
	UINT32 colorEncoding;
	UINT32 bitsPerColorChannel;
	UINT32 activeColorMode;
};

// the layout of both the old "advanced color" request and the 24H2 HDR one
struct dispCfgSetState_t {
	dispCfgHeader_t header;
	UINT32 value;
};

static_assert( sizeof( dispCfgPath_t ) == 72 && sizeof( dispCfgMode_t ) == 64 && sizeof( dispCfgHeader_t ) == 20 );
static_assert( sizeof( dispCfgSourceName_t ) == 84 && sizeof( dispCfgColorInfo_t ) == 32 && sizeof( dispCfgColorInfo2_t ) == 36 );

struct dispCfgApi_t {
	LONG( WINAPI * GetBufferSizes )( UINT32 flags, UINT32 * numPaths, UINT32 * numModes ) = nullptr;
	LONG( WINAPI * Query )( UINT32 flags, UINT32 * numPaths, dispCfgPath_t * paths, UINT32 * numModes, dispCfgMode_t * modes, void * topologyId ) = nullptr;
	LONG( WINAPI * GetDeviceInfo )( dispCfgHeader_t * packet ) = nullptr;
	LONG( WINAPI * SetDeviceInfo )( dispCfgHeader_t * packet ) = nullptr;
	bool valid = false;
};

struct hdrTarget_t {
	LUID adapterId;
	UINT32 id;
	char deviceName[32];
};

constexpr int MAX_SWITCHED_DISPLAYS = 8;
constexpr int SWITCH_POLL_MSEC = 50;
constexpr int SWITCH_TIMEOUT_MSEC = 3000;

// the displays this process switched on
hdrTarget_t s_switched[MAX_SWITCHED_DISPLAYS];
volatile LONG s_numSwitched = 0;

dispCfgApi_t Hdr_LoadApi() noexcept {
	dispCfgApi_t api;
	const HMODULE user32 = GetModuleHandleW( L"user32.dll" );
	if ( user32 == nullptr ) {
		return api;
	}
	api.GetBufferSizes = reinterpret_cast<decltype( api.GetBufferSizes )>( GetProcAddress( user32, "GetDisplayConfigBufferSizes" ) );
	api.Query = reinterpret_cast<decltype( api.Query )>( GetProcAddress( user32, "QueryDisplayConfig" ) );
	api.GetDeviceInfo = reinterpret_cast<decltype( api.GetDeviceInfo )>( GetProcAddress( user32, "DisplayConfigGetDeviceInfo" ) );
	api.SetDeviceInfo = reinterpret_cast<decltype( api.SetDeviceInfo )>( GetProcAddress( user32, "DisplayConfigSetDeviceInfo" ) );
	api.valid = api.GetBufferSizes != nullptr && api.Query != nullptr && api.GetDeviceInfo != nullptr && api.SetDeviceInfo != nullptr;
	return api;
}

const dispCfgApi_t & Hdr_Api() noexcept {
	static const dispCfgApi_t api = Hdr_LoadApi();
	return api;
}

bool Hdr_SameTarget( const hdrTarget_t & a, const hdrTarget_t & b ) noexcept {
	return a.adapterId.LowPart == b.adapterId.LowPart && a.adapterId.HighPart == b.adapterId.HighPart && a.id == b.id;
}

const char * Hdr_StateName( const displayHdrState_t state ) noexcept {
	switch ( state ) {
		case displayHdrState_t::OFF:			return "off";
		case displayHdrState_t::ON:				return "on";
		case displayHdrState_t::FORCE_DISABLED: return "disabled by a policy";
		default:								return "unsupported";
	}
}

// the active paths; the set of displays may change between the two calls, so the size is asked again
bool Hdr_ActivePaths( std::unique_ptr<dispCfgPath_t[]> & paths, UINT32 & numPaths ) {
	const dispCfgApi_t & api = Hdr_Api();
	if ( !api.valid ) {
		return false;
	}
	for ( int attempt = 0; attempt < 4; attempt++ ) {
		UINT32 numModes = 0;
		numPaths = 0;
		if ( api.GetBufferSizes( DISPCFG_ONLY_ACTIVE_PATHS, &numPaths, &numModes ) != ERROR_SUCCESS || numPaths == 0 ) {
			return false;
		}
		paths = std::make_unique<dispCfgPath_t[]>( numPaths );
		const auto modes = std::make_unique<dispCfgMode_t[]>( numModes );
		const LONG result = api.Query( DISPCFG_ONLY_ACTIVE_PATHS, &numPaths, paths.get(), &numModes, modes.get(), nullptr );
		if ( result == ERROR_SUCCESS ) {
			return true;
		}
		if ( result != ERROR_INSUFFICIENT_BUFFER ) {
			return false;
		}
	}
	return false;
}

bool Hdr_SourceName( const dispCfgPath_t & path, dispCfgSourceName_t & name ) noexcept {
	name = {};
	name.header.type = DISPCFG_GET_SOURCE_NAME;
	name.header.size = sizeof( name );
	name.header.adapterId = path.source.adapterId;
	name.header.id = path.source.id;
	return Hdr_Api().GetDeviceInfo( &name.header ) == ERROR_SUCCESS;
}

// the target (the monitor's connection) of the display that holds most of the window
bool Hdr_FindTarget( const HWND hwnd, hdrTarget_t & target ) {
	target = {};

	const HMONITOR monitor = MonitorFromWindow( hwnd, MONITOR_DEFAULTTOPRIMARY );
	MONITORINFOEXW monitorInfo = {};
	monitorInfo.cbSize = sizeof( monitorInfo );
	if ( monitor == nullptr || !GetMonitorInfoW( monitor, &monitorInfo ) ) {
		return false;
	}

	std::unique_ptr<dispCfgPath_t[]> paths;
	UINT32 numPaths = 0;
	if ( !Hdr_ActivePaths( paths, numPaths ) ) {
		return false;
	}
	for ( UINT32 i = 0; i < numPaths; i++ ) {
		dispCfgSourceName_t name;
		if ( !Hdr_SourceName( paths[i], name ) || lstrcmpiW( name.viewGdiDeviceName, monitorInfo.szDevice ) != 0 ) {
			continue;
		}
		// a cloned source has several targets: the first one stands for it
		target.adapterId = paths[i].target.adapterId;
		target.id = paths[i].target.id;
		WideCharToMultiByte( CP_UTF8, 0, monitorInfo.szDevice, -1, target.deviceName, sizeof( target.deviceName ), nullptr, nullptr );
		target.deviceName[sizeof( target.deviceName ) - 1] = '\0';
		return true;
	}
	return false;
}

bool Hdr_QueryColorInfo2( const hdrTarget_t & target, dispCfgColorInfo2_t & color ) noexcept {
	color = {};
	color.header.type = DISPCFG_GET_ADVANCED_COLOR_INFO_2;
	color.header.size = sizeof( color );
	color.header.adapterId = target.adapterId;
	color.header.id = target.id;
	return Hdr_Api().valid && Hdr_Api().GetDeviceInfo( &color.header ) == ERROR_SUCCESS;
}

bool Hdr_QueryColorInfo( const hdrTarget_t & target, dispCfgColorInfo_t & color ) noexcept {
	color = {};
	color.header.type = DISPCFG_GET_ADVANCED_COLOR_INFO;
	color.header.size = sizeof( color );
	color.header.adapterId = target.adapterId;
	color.header.id = target.id;
	return Hdr_Api().valid && Hdr_Api().GetDeviceInfo( &color.header ) == ERROR_SUCCESS;
}

bool Hdr_QueryTarget( const hdrTarget_t & target, displayHdrInfo_t & info ) noexcept {
	info = {};
	memcpy( info.deviceName, target.deviceName, sizeof( info.deviceName ) );

	dispCfgColorInfo2_t color2;
	if ( Hdr_QueryColorInfo2( target, color2 ) ) {
		if ( ( color2.value & COLOR2_HDR_SUPPORTED ) == 0 ) {
			info.state = displayHdrState_t::UNSUPPORTED;
		} else if ( color2.activeColorMode == DISPCFG_COLOR_MODE_HDR ) {
			info.state = displayHdrState_t::ON;
		} else if ( ( color2.value & COLOR2_LIMITED_BY_POLICY ) != 0 ) {
			info.state = displayHdrState_t::FORCE_DISABLED;
		} else {
			info.state = displayHdrState_t::OFF;
		}
		info.wideColorEnforced = color2.activeColorMode == DISPCFG_COLOR_MODE_WCG;
		info.separateHdrState = true;
		info.bitsPerColorChannel = static_cast<int>( color2.bitsPerColorChannel );
		info.valid = true;
		return true;
	}

	dispCfgColorInfo_t color;
	if ( !Hdr_QueryColorInfo( target, color ) ) {
		return false;
	}
	if ( ( color.value & COLOR_SUPPORTED ) == 0 ) {
		info.state = displayHdrState_t::UNSUPPORTED;
	} else if ( ( color.value & COLOR_ENABLED ) != 0 ) {
		info.state = displayHdrState_t::ON;
	} else if ( ( color.value & COLOR_FORCE_DISABLED ) != 0 ) {
		info.state = displayHdrState_t::FORCE_DISABLED;
	} else {
		info.state = displayHdrState_t::OFF;
	}
	info.wideColorEnforced = ( color.value & COLOR_WIDE_ENFORCED ) != 0;
	info.bitsPerColorChannel = static_cast<int>( color.bitsPerColorChannel );
	info.valid = true;
	return true;
}

// only asks for the switch: Windows changes the display's mode some time later
LONG Hdr_RequestState( const hdrTarget_t & target, const bool on, const bool separateHdrState ) noexcept {
	dispCfgSetState_t set = {};
	set.header.type = separateHdrState ? DISPCFG_SET_HDR_STATE : DISPCFG_SET_ADVANCED_COLOR_STATE;
	set.header.size = sizeof( set );
	set.header.adapterId = target.adapterId;
	set.header.id = target.id;
	set.value = on ? 1 : 0;
	return Hdr_Api().SetDeviceInfo( &set.header );
}

void Hdr_Remember( const hdrTarget_t & target ) noexcept {
	const LONG num = s_numSwitched;
	for ( LONG i = 0; i < num; i++ ) {
		if ( Hdr_SameTarget( s_switched[i], target ) ) {
			return;
		}
	}
	if ( num < MAX_SWITCHED_DISPLAYS ) {
		s_switched[num] = target;
		s_numSwitched = num + 1;
	}
}

void Hdr_Forget( const hdrTarget_t & target ) noexcept {
	const LONG num = s_numSwitched;
	for ( LONG i = 0; i < num; i++ ) {
		if ( Hdr_SameTarget( s_switched[i], target ) ) {
			s_switched[i] = s_switched[num - 1];
			s_numSwitched = num - 1;
			return;
		}
	}
}

} // namespace

displayHdrInfo_t Sys_DisplayHdrInfo( void * hwnd ) {
	hdrTarget_t target;
	displayHdrInfo_t info;
	if ( Hdr_FindTarget( static_cast<HWND>( hwnd ), target ) ) {
		Hdr_QueryTarget( target, info );
	}
	return info;
}

bool Sys_SetDisplayHdr( void * hwnd, const bool on ) {
	hdrTarget_t target;
	displayHdrInfo_t info;
	if ( !Hdr_FindTarget( static_cast<HWND>( hwnd ), target ) || !Hdr_QueryTarget( target, info ) ) {
		common->Printf( "hdr display: no display found to switch %s\n", on ? "on" : "off" );
		return false;
	}

	if ( ( info.state == displayHdrState_t::ON ) == on ) {
		// on already is the user's setting, not ours to take back
		if ( !on ) {
			Hdr_Forget( target );
		}
		common->DPrintf( "hdr display: %s is %s already\n", target.deviceName, Hdr_StateName( info.state ) );
		return true;
	}
	if ( on && info.state != displayHdrState_t::OFF ) {
		common->Printf( "hdr display: %s can't be switched on, HDR is %s\n", target.deviceName, Hdr_StateName( info.state ) );
		return false;
	}

	LONG result = Hdr_RequestState( target, on, info.separateHdrState );
	if ( result != ERROR_SUCCESS && info.separateHdrState ) {
		result = Hdr_RequestState( target, on, false );
	}
	if ( result != ERROR_SUCCESS ) {
		common->Printf( "hdr display: %s refused to switch %s (error %d)\n", target.deviceName, on ? "on" : "off", static_cast<int>( result ) );
		return false;
	}
	// remembered before the wait: a display that comes on after the timeout is still ours to switch off
	if ( on ) {
		Hdr_Remember( target );
	} else {
		Hdr_Forget( target );
	}

	int waited = 0;
	bool reached = false;
	while ( true ) {
		reached = Hdr_QueryTarget( target, info ) && ( info.state == displayHdrState_t::ON ) == on;
		if ( reached || waited >= SWITCH_TIMEOUT_MSEC ) {
			break;
		}
		Sleep( SWITCH_POLL_MSEC );
		waited += SWITCH_POLL_MSEC;
	}

	if ( reached ) {
		common->Printf( "hdr display: %s switched %s after %d ms\n", target.deviceName, on ? "on" : "off", waited );
	} else {
		common->Printf( "hdr display: %s is still %s %d ms after the switch %s\n", target.deviceName, Hdr_StateName( info.state ), waited, on ? "on" : "off" );
	}
	return reached;
}

void Sys_RestoreDisplayHdr( const bool wait ) noexcept {
	// taken at once: a second call, or one from the error path of another thread, finds nothing
	const LONG num = InterlockedExchange( &s_numSwitched, 0 );
	for ( LONG i = 0; i < num; i++ ) {
		const hdrTarget_t & target = s_switched[i];
		displayHdrInfo_t info;
		// OFF too: a display that was slow to come on is still going there
		if ( !Hdr_QueryTarget( target, info ) || ( info.state != displayHdrState_t::ON && info.state != displayHdrState_t::OFF ) ) {
			continue;
		}
		const bool wasOn = ( info.state == displayHdrState_t::ON );
		LONG result = Hdr_RequestState( target, false, info.separateHdrState );
		if ( result != ERROR_SUCCESS && info.separateHdrState ) {
			result = Hdr_RequestState( target, false, false );
		}
		// a toggle of the option right after must find the display off, not on its way there
		for ( int waited = 0; wait && wasOn && result == ERROR_SUCCESS && waited < SWITCH_TIMEOUT_MSEC; waited += SWITCH_POLL_MSEC ) {
			if ( Hdr_QueryTarget( target, info ) && info.state != displayHdrState_t::ON ) {
				break;
			}
			Sleep( SWITCH_POLL_MSEC );
		}
		try {
			if ( common != nullptr ) {
				common->Printf( "hdr display: %s %s\n", target.deviceName, result == ERROR_SUCCESS ? "switched off again" : "refused to switch off again" );
			}
		} catch ( ... ) {
		}
	}
}

bool Sys_DisplayHdrEnabledByUs() {
	return s_numSwitched > 0;
}

static volatile LONG s_displayChanged = 0;

void Sys_DisplayChanged() noexcept {
	InterlockedExchange( &s_displayChanged, 1 );
}

bool Sys_TakeDisplayChanged() noexcept {
	return InterlockedExchange( &s_displayChanged, 0 ) != 0;
}
