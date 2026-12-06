// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

// Windows' HDR switch of the display a window is on (Settings > Display > Use HDR).
// No Windows header: hwnd is a HWND, nullptr means the primary display.

enum class displayHdrState_t {
	UNSUPPORTED, // the display, its cable or its driver has no HDR, or the display was not found
	OFF,
	ON,
	FORCE_DISABLED // a policy of Windows keeps it off: it can't be switched on
};

struct displayHdrInfo_t {
	displayHdrState_t state = displayHdrState_t::UNSUPPORTED;
	// false: no display or no answer, the rest is unset
	bool valid = false;
	// wide gamut composition; with separateHdrState only the SDR one (auto colour management)
	bool wideColorEnforced = false;
	// Windows 11 24H2 answered: HDR is told apart from wide colour, older ones call both "advanced color"
	bool separateHdrState = false;
	int bitsPerColorChannel = 0;
	char deviceName[32] = {}; // GDI's name, "\\.\DISPLAY1"
};

// the display that holds most of the window
[[nodiscard]] displayHdrInfo_t Sys_DisplayHdrInfo( void * hwnd );

// Blocks up to 3 s, until Windows reports the new state; true when the display is in the wanted state.
// A display it switched on is remembered for Sys_RestoreDisplayHdr, one that was on already is not.
bool Sys_SetDisplayHdr( void * hwnd, bool on );

// Switches off the displays Sys_SetDisplayHdr switched on, also one that is still on its way there.
// A second call does nothing, nothing is thrown. wait: up to 3 s, until they are off; not for a process on its way out.
void Sys_RestoreDisplayHdr( bool wait = false ) noexcept;

[[nodiscard]] bool Sys_DisplayHdrEnabledByUs();

// The wndproc: the displays changed or the window moved, so an earlier Sys_DisplayHdrInfo may be stale.
void Sys_DisplayChanged() noexcept;
// True once after a Sys_DisplayChanged.
[[nodiscard]] bool Sys_TakeDisplayChanged() noexcept;
