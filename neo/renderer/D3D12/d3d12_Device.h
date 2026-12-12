// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include "d3d12_Local.h"

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

// d3d12.dll and dxgi.dll from System32 only, dxcompiler.dll and dxil.dll (which signs the DXIL) from the exe's folder
// only; resolved by name, loaded at Init.
class idD3D12Library {
public:
	[[nodiscard]] static std::expected<idD3D12Library, idStr> Load();

	PFN_D3D12_CREATE_DEVICE createDevice = nullptr;
	PFN_D3D12_GET_DEBUG_INTERFACE getDebugInterface = nullptr;
	PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serializeRootSignature = nullptr;
	HRESULT( WINAPI * createFactory2 )( UINT flags, REFIID riid, void ** factory ) = nullptr;
	HRESULT( WINAPI * getDxgiDebug )( UINT flags, REFIID riid, void ** debug ) = nullptr;
	DxcCreateInstanceProc dxcCreateInstance = nullptr;
	uint64 dxcVersion = 0; // file version of dxcompiler.dll

private:
	idD3D12Library() = default;
	idD3D12Module d3d12, dxgi, dxil, dxc; // freed last: the context declares the library first
};

// What the adapter can do, read once in Create.
struct d3d12Features_t {
	idStr adapterName;	 // UTF-8 of DXGI_ADAPTER_DESC1::Description
	idStr versionString; // what caps.versionString points at
	uint32 vendorId = 0;
	uint64 dedicatedVideoMemory = 0;
	uint64 driverVersion = 0; // UMD version, in the pipeline library key
	bool warp = false;
	D3D_SHADER_MODEL shaderModel = D3D_SHADER_MODEL_6_6;						// the highest the adapter runs
	idStr runtime;																// "Agility SDK 1.620.2" or "system 10.0.26100.1"
	bool depthBounds = false;													// OPTIONS2, not on WARP
	bool unalignedBlocks = false;												// OPTIONS8
	bool gpuUploadHeap = false;													// OPTIONS16
	bool dynamicDepthBias = false;												// OPTIONS16
	bool anisoPointMip = false;													// OPTIONS19
	bool enhancedBarriers = false;												// OPTIONS12
	int resourceHeapTier = 0;													// OPTIONS: 2 places any resource in any heap
	bool tearing = false;														// DXGI_FEATURE_PRESENT_ALLOW_TEARING
	D3D12_RAYTRACING_TIER raytracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED; // OPTIONS5; 1.1 is part of 12_2
};

// CheckFeatureSupport1 with the Agility SDK's version where the runtime has it (the debug layer flags the old call):
// the answers never go beyond what this SDK knows. The plain call on an older runtime.
[[nodiscard]] bool D3D12_CheckFeature( ID3D12Device & device, D3D12_FEATURE feature, void * data, UINT size );

// One DRED list: its names, how far the GPU got through it and the operation it stopped before.
[[nodiscard]] idStr D3D12_BreadcrumbText( const D3D12_AUTO_BREADCRUMB_NODE & node );

// The adapter's local memory as DXGI counts it for this process; zeros when it does not tell.
struct d3d12VideoMemory_t {
	uint64 used = 0;
	uint64 budget = 0;
};

// The names of the debug groups the recent lists began, in order. DRED names a BeginEvent from it where the driver
// keeps no context string (AMD's): the newest list that began as many events as DRED's.
class idD3D12EventLog {
public:
	void NewList();
	void Began( const char * name );
	[[nodiscard]] const std::vector<std::string> * Find( size_t events ) const; // nullptr: no list began that many
private:
	static constexpr size_t LISTS = 32;
	std::deque<std::vector<std::string>> lists;
};

class idD3D12Device {
public:
	// adapter: "" = high performance, "warp", or an index. debugLevel: 1 layer + info queue, 2 + GBV, 3 + DRED.
	[[nodiscard]] static std::expected<idD3D12Device, idStr> Create( const idD3D12Library & library, const char * adapter, int debugLevel );

	[[nodiscard]] ID3D12Device5 & Get() const { return *device.Get(); }
	[[nodiscard]] IDXGIFactory6 & Factory() const { return *factory.Get(); }
	[[nodiscard]] const d3d12Features_t & Features() const { return features; }
	[[nodiscard]] int DebugLevel() const { return debugLevel; }
	// r_d3d12UncompressedTargets, before anything is made: see D3D12_WrittenTextureFlags
	void SetUncompressedTargets( bool on ) { uncompressedTargets = on; }
	[[nodiscard]] bool UncompressedTargets() const { return uncompressedTargets; }
	// r_d3d12EnhancedBarriers, before anything is made: textures are made in COMMON (D3D12_CreatedTextureState)
	void SetEnhancedBarriers( bool on ) { enhancedBarriers = on && features.enhancedBarriers; }
	[[nodiscard]] bool EnhancedBarriers() const { return enhancedBarriers; }
	// r_d3d12GraphAliasing, before the resource pool is made: its transients placed in heaps (RG5), 2 in heaps by kind,
	// as resource heap tier 1 always has them
	void SetGraphAliasing( int mode ) {
		graphAliasing = mode > 0;
		heapsByKind = mode > 1 || features.resourceHeapTier < D3D12_RESOURCE_HEAP_TIER_2;
	}
	[[nodiscard]] bool GraphAliasing() const { return graphAliasing; }
	[[nodiscard]] bool HeapsByKind() const { return graphAliasing && heapsByKind; }

	// In a frame: false and the lost flag on removal or reset; FatalError on every other failure.
	bool Check( HRESULT hr, const char * what ) const;
	[[nodiscard]] bool IsLost() const { return lost; }
	void FillCaps( renderCaps_t & caps ) const;
	int DrainMessages() const; // info queues → "d3d12 debug: <severity> #<id> <text>"; returns the errors
	void ReportLoss() const;   // reason, DRED breadcrumbs and page fault, once
	// d3d12_removeDevice: the device is removed at once, and the next failing call reports the loss.
	void RemoveDevice() const;
	[[nodiscard]] d3d12VideoMemory_t VideoMemory() const;
	void PrintInfo() const;
	// r_debugContext 3: what the debug groups write into, for ReportLoss; nullptr below
	[[nodiscard]] idD3D12EventLog * EventLog() const { return ( debugLevel >= 3 ) ? &eventLog : nullptr; }
	// The messages of the teardown; Debug builds with the layer also print every object still alive.
	void ReportLiveObjects() const;
	// Around calls into AMD's FidelityFX DLLs, which ask the device with the plain CheckFeatureSupport: the layer
	// keeps quiet about deprecated calls (#989) in between. Ours go through D3D12_CheckFeature.
	void BeginForeignCalls() const;
	void EndForeignCalls() const;

private:
	idD3D12Device() = default;
	void ReadFeatures();
	void ReportDred() const;

	idComPtr<IDXGIFactory6> factory;
	idComPtr<IDXGIAdapter1> adapter;
	idComPtr<ID3D12Device5> device;
	idComPtr<ID3D12InfoQueue> infoQueue;	// r_debugContext >= 1
	idComPtr<IDXGIInfoQueue> dxgiInfoQueue; // r_debugContext >= 1, when the DXGI debug layer is installed
	d3d12Features_t features;
	int debugLevel = 0;
	bool uncompressedTargets = false;
	bool enhancedBarriers = false;
	bool graphAliasing = false;
	bool heapsByKind = false;
	mutable bool lost = false;
	mutable bool lossReported = false;
	mutable idD3D12EventLog eventLog;
};

// Reports the live device objects in its destructor. The context declares it right after the device,
// so it runs when every other member is gone and the device still exists.
class idD3D12LiveObjectReport {
public:
	explicit idD3D12LiveObjectReport( const idD3D12Device & device ) : device( device ) {}
	~idD3D12LiveObjectReport() { device.ReportLiveObjects(); }
	idD3D12LiveObjectReport( const idD3D12LiveObjectReport & ) = delete;
	idD3D12LiveObjectReport & operator=( const idD3D12LiveObjectReport & ) = delete;

private:
	const idD3D12Device & device;
};

// A slot of a descriptor pool; the pool turns it into a CPU handle.
struct d3d12Descriptor_t {
	uint32 index = UINT32_MAX;
	[[nodiscard]] constexpr bool IsValid() const { return index != UINT32_MAX; }
	constexpr bool operator==( const d3d12Descriptor_t & ) const = default;
};

// A queue (the direct one, or RG6's compute queue) and its fence timeline: each Execute and Signal signals the next value.
class idD3D12Queue {
public:
	explicit idD3D12Queue( const idD3D12Device & device, D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT );
	[[nodiscard]] ID3D12CommandQueue & Get() const { return *queue.Get(); }
	[[nodiscard]] D3D12_COMMAND_LIST_TYPE Type() const { return type; }
	uint64 Execute( std::span<ID3D12CommandList * const> lists ); // in one call, then signals; returns the value
	// RG6: executes with no signal; returns the value the next Signal gives, which covers it
	uint64 ExecuteUnsignaled( std::span<ID3D12CommandList * const> lists );
	// RG6: what is queued after this waits on the GPU for other's fence to reach value
	void WaitOn( const idD3D12Queue & other, uint64 value );
	uint64 Signal(); // after everything queued so far, Present included
	[[nodiscard]] uint64 LastSignaled() const { return lastSignaled; }
	// The value of the last explicit Wait. Everything that frees or reuses memory reads this, never the fence.
	[[nodiscard]] uint64 Waited() const { return waited; }
	void Wait( uint64 value ); // blocks; returns at once when the device is lost
	[[nodiscard]] uint64 TimestampFrequency() const;

private:
	const idD3D12Device & device;
	D3D12_COMMAND_LIST_TYPE type;
	idComPtr<ID3D12CommandQueue> queue;
	idComPtr<ID3D12Fence> fence;
	idD3D12Event event;
	uint64 lastSignaled = 0;
	uint64 waited = 0;
};

class idD3D12DescriptorPool;
class idD3D12SamplerHeap;

// The only place a GPU object dies: after the fence of the last list that could use it (R3).
class idD3D12Graveyard {
public:
	explicit idD3D12Graveyard( const idD3D12Queue & queue ) : queue( queue ) {}
	// Told of each object buried, before its owner resets what it kept of it (the frame's graph, RG3).
	void SetBuried( std::function<void( const ID3D12Pageable & )> told ) { buried = std::move( told ); }
	void Bury( idComPtr<ID3D12Pageable> object );					   // tagged LastSignaled() + 1: the open list
	void Bury( idD3D12DescriptorPool & pool, d3d12Descriptor_t slot ); // back into the pool then
	void BuryRange( idD3D12DescriptorPool & pool, d3d12Descriptor_t first, uint32 count );
	void Bury( idD3D12SamplerHeap & heap, uint32 slot ); // the same for a sampler
	void Bury( std::function<void()> release );			 // called then; its owner outlives the last CollectAll
	void Defer( uint64 fence );							 // the graves tagged fence wait for the list after it
	void Collect();										 // graves whose fence <= queue.Waited()
	void CollectAll();									 // Shutdown, after WaitIdle or device loss; slots go back too
	[[nodiscard]] int Pending() const { return static_cast<int>( graves.size() ); }

private:
	struct grave_t {
		uint64 fence;
		idComPtr<ID3D12Pageable> object;
		idD3D12DescriptorPool * pool = nullptr; // the pools outlive the graveyard's last CollectAll
		d3d12Descriptor_t slot;
		idD3D12SamplerHeap * samplers = nullptr; // so does the sampler heap
		uint32 samplerSlot = 0;
		uint32 rangeCount = 0;		   // a range of the pool from slot; 0 one slot
		std::function<void()> release; // last: graves are aggregates
	};
	static void Release( grave_t & grave );
	const idD3D12Queue & queue;
	std::deque<grave_t> graves; // fence order
	std::function<void( const ID3D12Pageable & )> buried;
};

// One open graphics list; an allocator is reused when the fence of its last list has been waited for.
// Lists of the queue's type. An allocator is reused once retire's wait passed the fence it was tagged with: the
// queue's own (its signal, or its next one when unsignaled), or for RG6's compute lists the direct queue's next.
class idD3D12CommandStream {
public:
	idD3D12CommandStream( const idD3D12Device & device, idD3D12Queue & queue, const idD3D12Queue * retire = nullptr, const wchar_t * name = nullptr );
	[[nodiscard]] bool IsOpen() const { return open; }
	ID3D12GraphicsCommandList4 & Open();			   // a waited-for allocator or a new one; Reset; Serial()++
	[[nodiscard]] ID3D12GraphicsCommandList4 & List(); // asserts IsOpen()
	// After is executed right after it in the same call (RG7). Returns the fence: the queue's, or its next unsignaled.
	uint64 CloseAndExecute( bool signal = true, std::span<ID3D12CommandList * const> after = {} );
	[[nodiscard]] ID3D12CommandList * Close(); // for another's execute, Retire after it; nullptr: it failed to close
	void Retire( uint64 fence );			   // the allocator is reused once fence is waited for
	void Abandon();							   // Shutdown after an error: close without executing
	[[nodiscard]] uint64 Serial() const { return serial; }

private:
	struct allocator_t {
		idComPtr<ID3D12CommandAllocator> allocator;
		uint64 fence;
	};
	const idD3D12Device & device;
	idD3D12Queue & queue;
	const idD3D12Queue & retire;
	idComPtr<ID3D12GraphicsCommandList4> list;
	idComPtr<ID3D12CommandAllocator> current;
	std::deque<allocator_t> retired; // fence order
	const wchar_t * name = nullptr;
	uint64 serial = 0;
	bool open = false;
};

// RG7: lists recorded beside the open one, on other threads, and executed right after it in the same call.
class idD3D12ParallelLists {
public:
	static constexpr int MAX_LISTS = 8;
	idD3D12ParallelLists( const idD3D12Device & device, idD3D12Queue & queue );
	// count of them (at most MAX_LISTS), each bound by bind; with DRED (r_debugContext 3) named after the pass
	[[nodiscard]] std::span<ID3D12GraphicsCommandList4 * const> Open( int count, const char * pass, const std::function<void( ID3D12GraphicsCommandList4 & )> & bind );
	[[nodiscard]] std::span<ID3D12GraphicsCommandList4 * const> Lists() const { return { lists.data(), static_cast<size_t>( open ) }; }
	[[nodiscard]] std::span<ID3D12CommandList * const> Close(); // for the execute of the open one, then Retire
	void Retire( uint64 fence );
	void Abandon();

private:
	const idD3D12Device & device;
	idD3D12Queue & queue;
	std::vector<std::unique_ptr<idD3D12CommandStream>> streams;
	std::array<ID3D12GraphicsCommandList4 *, MAX_LISTS> lists = {};
	std::array<ID3D12CommandList *, MAX_LISTS> closed = {};
	int open = 0;
};

// What a subsystem may ask of submission without knowing the context. Implemented by idD3D12Context.
class idD3D12Submitter {
public:
	// The open list, opened on demand.
	[[nodiscard]] virtual ID3D12GraphicsCommandList4 & List() = 0;
	virtual uint64 SubmitChunk() = 0;					   // only between calls or before a draw records anything
	virtual void WaitFor( uint64 fence ) = 0;			   // then retires everything up to it
	virtual void WaitIdle() = 0;						   // SubmitChunk, then waits for a signal after the last Present
	[[nodiscard]] virtual uint64 PendingFence() const = 0; // what the open or the next list will signal
	[[nodiscard]] virtual uint64 ListSerial() const = 0;   // changes with every new list
	[[nodiscard]] virtual uint64 WaitedFence() const = 0;  // queue.Waited(): the only input of eviction and reuse
	// RG6, between a fork and its join: SubmitChunk executes with no signal, so the next signal (after the join's
	// wait) is the fence of what the compute list used
	virtual void SetUnsignaled( bool on ) = 0;
	// RG7: count lists to record beside the open one, bound as a new one is; the next SubmitChunk executes them right
	// after it, in order, in the same call. None where there are none.
	[[nodiscard]] virtual std::span<ID3D12GraphicsCommandList4 * const> OpenParallel( int count, const char * pass ) = 0;

protected:
	~idD3D12Submitter() = default;
};
