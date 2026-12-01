// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	AMD FSR (USE_FSR) through the FFX API of AMD's FidelityFX SDK (external/fidelityfx-x64, from
	tools/fsr/install-fidelityfx-sdk.ps1). AMD's signed amd_fidelityfx_loader_dx12.dll and
	amd_fidelityfx_upscaler_dx12.dll are never linked: both load at Init from the exe's folder only, the
	upscaler first, so that the loader takes the module already there. Unlike the exe they need the VC++
	runtime DLLs (MSVCP140), from System32. The upscaler holds FSR 4 (the ML upscaler: RX 9000, and RX 7000
	on INT8) and FSR 3.1; a newer driver may add versions of its own, whose names end in '*'. Without the SDK
	in the build, the DLLs, the runtime or a version for the device, FSR is not offered.
*/

#include "d3d12_Local.h"

class idD3D12Device;

class idD3D12Fsr {
public:
	struct version_t {
		uint64						id = 0;			// for ffxOverrideVersion
		idStr						name;			// "FSR " and the loader's name, "FSR 4.1.2" or a driver's "FSR 4.1.3 *"
		std::array<int, 3>			number = {};	// major, minor, patch read from the name
	};

	explicit						idD3D12Fsr( const idD3D12Device & device );	// loads the DLLs and lists the versions for device
									~idD3D12Fsr();
									idD3D12Fsr( const idD3D12Fsr & ) = delete;
	idD3D12Fsr &					operator=( const idD3D12Fsr & ) = delete;

	[[nodiscard]] bool				Available() const { return !versions.empty(); }
	[[nodiscard]] std::span<const version_t>	Versions() const { return versions; }
	// The newest version of a major one (4 the ML upscaler), 0 of all: what the loader takes without an override.
	[[nodiscard]] const version_t *	Newest( int major = 0 ) const;
	// "FSR 4.1.2, FSR 3.1.6, FSR 2.3.4" or why there is no FSR, for the log.
	[[nodiscard]] const idStr &		Status() const { return status; }

private:
	struct library_t;
	std::unique_ptr<library_t>		library;
	std::vector<version_t>			versions;
	idStr							status;
};
