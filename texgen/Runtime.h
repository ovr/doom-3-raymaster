// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include "Image.h"

#include <memory>
#include <string>
#include <vector>

/*
	The models run through ONNX Runtime, on the GPU through its DirectML provider or on the CPU.

	onnxruntime.dll and DirectML.dll are not ours to link into every start: the module that uses
	the generator delay-loads onnxruntime.dll, and LoadRuntime loads both by their full path from
	one folder first, so that neither Windows' own older copies in System32 nor the exe's folder
	are searched. Without the two files the generator still does what needs no model.
*/
namespace texgen {

// one ONNX file and how a picture goes through it
struct ModelDesc {
	std::string id;		   // "" is no model: the operation's own arithmetic
	std::string path;	   // the .onnx file, UTF-8
	int scale = 1;		   // a side of the output over one of the input
	int inputChannels = 3; // 1: the picture's luma
	int tile = 256;
	int overlap = 16;
	int multiple = 1;
	bool fixedTile = false;
	bool zeroBlue = false;	// a normal map goes in and comes out as x, y, 0
	bool flipGreen = false; // the model's normals have +y down (Direct3D's)
};

enum class DeviceKind {
	AUTO, // the GPU, the CPU when it cannot make a session
	GPU,
	CPU
};

struct DeviceDesc {
	DeviceKind kind = DeviceKind::AUTO;
	int adapter = 0; // DirectML's index, as DXGI enumerates the adapters
};

struct AdapterInfo {
	int index = 0;		   // what DeviceDesc::adapter takes
	std::string name;	   // UTF-8
	uint64_t memory = 0;   // dedicated video memory, bytes
	bool software = false; // WARP
};

// the graphics adapters of the machine, in DirectML's order; needs no runtime
[[nodiscard]] std::vector<AdapterInfo> ListAdapters();
// what DeviceKind::AUTO runs on: the hardware adapter with the most dedicated memory, not the first one
[[nodiscard]] int BestAdapter();
// This process's video memory on the adapter: what Windows lets it take now, and what it holds.
[[nodiscard]] bool VideoMemory( int adapter, uint64_t & budget, uint64_t & usage );
// physical memory nothing uses, bytes
[[nodiscard]] uint64_t FreeSystemMemory();

struct GpuStatus {
	std::string name;		   // UTF-8
	uint64_t dedicated = 0;	   // the adapter's video memory
	uint64_t used = 0;		   // of it, by every process; 0: not known
	uint64_t processUsage = 0; // by this process
	uint64_t budget = 0;	   // what this process may take
	float load = -1.0f;		   // 0 .. 100, the busiest of the adapter's engines; -1: not known yet
};

// The adapter's load and memory, as the Task Manager counts them (Windows' GPU performance counters).
// The load is a rate: it is known from the second Sample on, a second or so after the first.
class GpuMonitor {
public:
	GpuMonitor();
	~GpuMonitor();
	GpuMonitor( const GpuMonitor & ) = delete;
	GpuMonitor & operator=( const GpuMonitor & ) = delete;

	[[nodiscard]] bool Sample( int adapter, GpuStatus & status );

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

// folder: where onnxruntime.dll and DirectML.dll lie. False with the reason; again after a failure tries again.
[[nodiscard]] bool LoadRuntime( const std::string & folder, std::string & error );
[[nodiscard]] bool RuntimeLoaded();
// e.g. "ONNX Runtime 1.24.4"; "" before LoadRuntime
[[nodiscard]] std::string RuntimeVersion();

// One model on one device. A session holds the model's weights in GPU memory until it dies.
class Session {
public:
	Session();
	~Session();
	Session( const Session & ) = delete;
	Session & operator=( const Session & ) = delete;

	[[nodiscard]] bool Load( const ModelDesc & model, const DeviceDesc & device, std::string & error );
	// "DirectML" or "CPU", what Load ended up with
	[[nodiscard]] const std::string & DeviceName() const;
	[[nodiscard]] const ModelDesc & Model() const;

	// tile: the model's input channels; out: its output, scale times a side
	[[nodiscard]] bool Run( const Image & tile, Image & out, std::string & error );
	// stops a Run in progress on another thread; it fails with "cancelled"
	void Terminate();

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

} // namespace texgen
