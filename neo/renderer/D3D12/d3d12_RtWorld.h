// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	What the traced passes keep of the world around the eye rather than of the screen:

	  light grid        COMPUTE  R30: the lights of the GPU scene's table by cell of a grid of the world about the eye
	                             (internal/lightGrid.hlsl, include/lightGrid.hlsli), built once per update of the scene
	                             and cell of the eye: a hit tests the lights of its cell, not every light
	  rt cache resolve  COMPUTE  R31: the frame's samples of the irradiance cache into its faces, a thread per face
	                             the frame touched (internal/rtCacheResolve.hlsl, include/rtCache.hlsli)
	  rt cache clear    COMPUTE  every face empty: a new level, the cache switched on again
	  rt volume clear   COMPUTE  R32: every probe of the irradiance volume empty, as the cache's faces

	The irradiance cache's three buffers live as long as the cache is on: the faces (RGB9E5 and a tag, 38 MB), the
	frame's sums (integers, 75 MB) and the list of the faces the frame touched with its two counters. The indirect
	light's trace adds the samples (internal/rtIndirect.hlsl), its resolve follows it in the same frame, and every
	trace of the next frame reads what it left.
*/

#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_Pipelines.h"
#include "d3d12_RenderGraph.h"

class idD3D12GpuScene;
class idD3D12InternalPasses;
struct rtView_t;

// R30, as include/lightGrid.hlsli has it.
struct d3d12LightGridUse_t {
	static constexpr int DIMS[3] = { 64, 64, 32 };
	static constexpr float CELL = 64.0f;
	d3d12GraphResource_t grid; // invalid: every hit tests every light
	float origin[3] = {};	   // the corner of cell 0
	uint32 words = 0;		   // per cell
};

class idD3D12LightGrid {
public:
	idD3D12LightGrid( const idD3D12Device & device, const idD3D12ComputeRootSignature & computeRoot, idD3D12InternalPasses & passes,
		idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool );
	idD3D12LightGrid( const idD3D12LightGrid & ) = delete;
	idD3D12LightGrid & operator=( const idD3D12LightGrid & ) = delete;

	// The grid about the eye of view for the lights of gpuScene's last update, imported into graph; built when the
	// update or the eye's cell changed since the last one. An invalid grid where there is none to build.
	[[nodiscard]] d3d12LightGridUse_t Use( idD3D12RenderGraph & graph, idD3D12GpuScene & gpuScene, const rtView_t & view );
	// The lights changed: the next Use builds again.
	void Drop() { built.reset(); }

private:
	[[nodiscard]] bool Reserve( uint64 bytes );

	const idD3D12Device & device;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	d3d12ComputePipeline_t pipeline; // on first use
	idComPtr<ID3D12Resource> buffer;
	d3d12ResourceState_t state;
	d3d12Descriptor_t srv;
	d3d12Descriptor_t uav;
	uint64 capacity = 0; // bytes
	struct built_t {
		int cell[3] = {}; // the corner's, in cells
		uint32 words = 0;
		uint32 numLights = 0;
	};
	std::optional<built_t> built; // what the buffer holds
};

// R31: what the indirect light's trace and the readers need of the irradiance cache in a graph.
struct d3d12IrradianceCacheUse_t {
	d3d12GraphResource_t entries;
	d3d12GraphResource_t accum;	  // only for the frame that adds samples
	d3d12GraphResource_t touched; // the same
	uint32 capacity = 0;		  // faces the touched list holds
	uint32 parity = 0;			  // the frame's counter
};

class idD3D12IrradianceCache {
public:
	static constexpr int CASCADES = 3;
	static constexpr int SIZE = 64; // cells a side
	static constexpr int FACES = 6; // per cell
	static constexpr uint64 FACES_TOTAL = static_cast<uint64>( CASCADES ) * SIZE * SIZE * SIZE * FACES;
	static constexpr uint32 MAX_SAMPLES = 131072; // a frame's texels that sample at most: two samples, three faces each

	idD3D12IrradianceCache( const idD3D12Device & device, const idD3D12ComputeRootSignature & computeRoot, idD3D12InternalPasses & passes,
		idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool );
	idD3D12IrradianceCache( const idD3D12IrradianceCache & ) = delete;
	idD3D12IrradianceCache & operator=( const idD3D12IrradianceCache & ) = delete;

	// The cache for a frame that adds samples (write) or only reads, imported into graph; the buffers made and cleared
	// first when they are new or were reset. nullopt: the cache is off this frame, or its buffers could not be made.
	[[nodiscard]] std::optional<d3d12IrradianceCacheUse_t> Use( idD3D12RenderGraph & graph, bool write );
	// After the trace that added use's samples, in the same graph: into the faces, executed.
	void Resolve( idD3D12RenderGraph & graph, const d3d12IrradianceCacheUse_t & use, const rtView_t & view, float preExposure, int history );
	// Every face empty before the next use: another level, the cache on again.
	void Reset() { cleared = false; }
	// A texel of the indirect light's grid in this many sends a ray for the cache: every eighth, or fewer, so that a
	// frame's samples stay within MAX_SAMPLES (internal/rtIndirect.hlsl takes x + 3 y + the frame, modulo it).
	[[nodiscard]] static uint32 SamplePeriod( uint32 width, uint32 height ) {
		uint32 period = 8;
		while ( static_cast<uint64>( height ) * ( ( width + period - 1 ) / period ) > MAX_SAMPLES ) {
			period++;
		}
		return period;
	}
	// The buffers go (the cache is off): 113 MB.
	void Release();
	[[nodiscard]] bool Held() const { return entries.buffer != nullptr; }

private:
	struct buffer_t {
		idComPtr<ID3D12Resource> buffer;
		d3d12ResourceState_t state;
		d3d12Descriptor_t srv;
		d3d12Descriptor_t uav;
	};
	[[nodiscard]] bool Make( buffer_t & made, uint64 bytes, const wchar_t * name );
	void Bury( buffer_t & buried );

	const idD3D12Device & device;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	d3d12ComputePipeline_t resolve; // on first use
	d3d12ComputePipeline_t clear;
	buffer_t entries;
	buffer_t accum;
	buffer_t touched;
	bool cleared = false;
	uint32 resolves = 0; // the frames resolved: the parity of the counters
};

// b0 of internal/rtVolume.hlsl.
struct rtVolumeParms_t {
	float eye[4];
	float limits[4]; // x the longest ray, y what a hit emits times this
	float lightGrid[4];
	uint32 tlasSrv;
	uint32 recordsSrv;
	uint32 instancesSrv;
	uint32 verticesSrv;
	uint32 indexesSrv;
	uint32 skinnedSrv;
	uint32 lightsSrv;
	uint32 numLights;
	uint32 linearSampler;
	uint32 clampSampler;
	uint32 sceneMaterialsSrv;
	uint32 frameVerticesSrv;
	uint32 frameIndexesSrv;
	uint32 lightGridSrv;
	uint32 lightGridWords;
	uint32 cacheSrv;
	uint32 probesUav;
	uint32 frame;
	uint32 unused[2];
};
static_assert( sizeof( rtVolumeParms_t ) == 128 );

// R32: the probes of the irradiance volume (include/rtVolume.hlsli), 1.5 MB. idD3D12RtPasses traces them
// (internal/rtVolume.hlsl); every pass that lights a point without a surface reads them.
class idD3D12IrradianceVolume {
public:
	static constexpr int CASCADES = 2;
	static constexpr int DIMS[3] = { 32, 32, 16 };
	static constexpr uint32 PROBES = CASCADES * 32 * 32 * 16;
	static constexpr uint32 PROBE_BYTES = 48;
	static constexpr uint32 RAYS = 8; // a thread each; a quarter of the probes a frame (internal/rtVolume.hlsl)

	idD3D12IrradianceVolume( const idD3D12Device & device, const idD3D12ComputeRootSignature & computeRoot, idD3D12InternalPasses & passes,
		idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool );
	idD3D12IrradianceVolume( const idD3D12IrradianceVolume & ) = delete;
	idD3D12IrradianceVolume & operator=( const idD3D12IrradianceVolume & ) = delete;

	// The probes imported into graph, made and cleared first when new or reset; invalid when they cannot be made.
	[[nodiscard]] d3d12GraphResource_t Use( idD3D12RenderGraph & graph );
	// The update pass of this frame went into the graph about eye: the window a read takes the probes in.
	void Updated( const idVec3 & eye ) {
		updatedEye = eye;
		updated = true;
	}
	// b5 of a volumeLit draw: the probes and their eye, with the probes added to reads; no probes before an update.
	[[nodiscard]] d3d12VolumeResources_t Resources( float scale, std::vector<d3d12GraphRead_t> & reads );
	void Reset() {
		cleared = false;
		updated = false;
	}
	void Release();
	[[nodiscard]] bool Held() const { return buffer != nullptr; }
	// for the tests' readback
	[[nodiscard]] ID3D12Resource * Resource() const { return buffer.Get(); }
	[[nodiscard]] d3d12ResourceState_t & State() { return state; }

private:
	const idD3D12Device & device;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	d3d12ComputePipeline_t clear; // on first use
	idComPtr<ID3D12Resource> buffer;
	d3d12ResourceState_t state;
	d3d12Descriptor_t srv;
	d3d12Descriptor_t uav;
	bool cleared = false;
	bool updated = false;
	idVec3 updatedEye = vec3_zero;
};
