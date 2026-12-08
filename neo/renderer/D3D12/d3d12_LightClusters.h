// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R22: the lights of the GPU scene's table by cluster of a view (GpuScene.h's lightClusterGrid_t,
	include/lightClusters.hlsli), in one buffer that grows:

	  light clusters       COMPUTE  internal/lightClusters.hlsl, a thread per cluster: the bits of the lights whose
	                                bounds meet the cluster's box
	  light cluster debug  RASTER   r_lightClusterDebug: the lights of each pixel's cluster over the output

	The buffer holds the last Build's grid until the next one; a scene without lights builds nothing and its grid
	has numLights 0, which a reader checks before it loads a word.
*/

#include "../GpuScene.h"
#include "../RayTracingSettings.h"
#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_Pipelines.h"
#include "d3d12_RenderGraph.h"

class idD3D12GpuScene;
class idD3D12InternalPasses;
class idD3D12SceneTarget;

class idD3D12LightClusters {
public:
	idD3D12LightClusters( const idD3D12Device & device, const idD3D12ComputeRootSignature & computeRoot, idD3D12InternalPasses & passes,
		idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool );
	idD3D12LightClusters( const idD3D12LightClusters & ) = delete;
	idD3D12LightClusters & operator=( const idD3D12LightClusters & ) = delete;

	// The clusters of viewport for the lights of gpuScene's last update, executed. False: the scene is not valid,
	// the device is lost or the buffer could not grow; the grid is then empty.
	[[nodiscard]] bool Build( idD3D12RenderGraph & graph, idD3D12GpuScene & gpuScene, const rtView_t & view, const renderRect_t & viewport,
		idD3D12DebugGroups * groups );
	// After the resolve and a Build of the same view: the count of each pixel's cluster over viewport of the output.
	void Debug( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const rtView_t & view, const renderRect_t & viewport,
		idD3D12DebugGroups * groups );
	// The lights changed: the grid is empty until the next Build.
	void Drop() { grid = lightClusterGrid_t(); }
	[[nodiscard]] const lightClusterGrid_t & Grid() const { return grid; }
	[[nodiscard]] ID3D12Resource * Buffer() const { return buffer.Get(); }
	[[nodiscard]] d3d12ResourceState_t & BufferState() { return state; }
	[[nodiscard]] d3d12Descriptor_t BufferSrv() const { return srv; }

private:
	[[nodiscard]] bool Reserve( idD3D12RenderGraph & graph, uint64 bytes );

	const idD3D12Device & device;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	d3d12ComputePipeline_t pipeline; // on first use, as the debug view's
	idComPtr<ID3D12PipelineState> debug;
	idComPtr<ID3D12Resource> buffer;
	d3d12ResourceState_t state;
	d3d12Descriptor_t srv;
	d3d12Descriptor_t uav;
	uint64 capacity = 0; // bytes
	lightClusterGrid_t grid;
};
