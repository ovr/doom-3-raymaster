// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R26: the frame's skinned vertices, SKINNED_VERT_BYTES each, in one buffer that grows:
	  skin   COMPUTE  internal/skin.hlsl, a dispatch per geometry of the frame's jobs, the same geometry under the
	                  same joints once
	The draws of LAYOUT_SKINNED_VERT read them as vertices (idD3D12DrawRecorder), the skinned BLAS and their hits
	(idD3D12RayTracing) as raw bytes. They stand until the next Begin.
*/

#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "../RenderBackend.h"
#include "d3d12_Buffers.h"
#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_Pipelines.h"
#include "d3d12_RenderGraph.h"

class idD3D12InternalPasses;

class idD3D12Skinning {
public:
	idD3D12Skinning( const idD3D12Device & device, const idD3D12ComputeRootSignature & computeRoot, idD3D12InternalPasses & passes,
		idD3D12Graveyard & graveyard, idD3D12Barriers & barriers, idD3D12DescriptorPool & srvPool, idD3D12BufferStore & buffers );
	idD3D12Skinning( const idD3D12Skinning & ) = delete;
	idD3D12Skinning & operator=( const idD3D12Skinning & ) = delete;
	// The jobs skinned, but one whose buffer is gone. False: none (a lost device, no job left, the buffer could not grow).
	[[nodiscard]] bool Begin( idD3D12RenderGraph & graph, std::span<const skinJob_t> jobs, idD3D12DebugGroups * groups );
	void End(); // none stand
	// The first skinned vertex of a geometry of the last Begin; nullopt: not one of its jobs.
	[[nodiscard]] std::optional<uint32> Find( bufferHandle_t vertexBuffer, int baseVertex, bufferHandle_t jointBuffer, int jointOffset ) const;
	[[nodiscard]] bool Valid() const { return numVerts > 0; }
	[[nodiscard]] int NumVerts() const { return numVerts; }
	[[nodiscard]] ID3D12Resource * Buffer() const { return buffer.Get(); }
	[[nodiscard]] d3d12ResourceState_t & State() { return state; }
	[[nodiscard]] d3d12Descriptor_t Srv() const { return srv; }
	[[nodiscard]] D3D12_VERTEX_BUFFER_VIEW VertexView() const;

private:
	struct key_t {
		bufferHandle_t vertexBuffer;
		int baseVertex;
		bufferHandle_t jointBuffer;
		int jointOffset;
		bool operator==( const key_t & ) const = default;
	};
	struct keyHash_t {
		size_t operator()( const key_t & key ) const;
	};
	struct dispatch_t {
		std::array<uint32, 8> constants; // b1 of internal/skin.hlsl
		uint32 numVerts;
	};

	[[nodiscard]] bool Reserve( uint64 bytes );
	[[nodiscard]] d3d12Descriptor_t BufferSrv( bufferHandle_t handle );

	const idD3D12Device & device;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12Graveyard & graveyard;
	idD3D12Barriers & barriers;
	idD3D12DescriptorPool & srvPool;
	idD3D12BufferStore & buffers;
	d3d12ComputePipeline_t pipeline; // on first use
	idComPtr<ID3D12Resource> buffer;
	d3d12ResourceState_t state;
	d3d12Descriptor_t srv;
	d3d12Descriptor_t uav;
	uint64 capacity = 0;
	std::unordered_map<key_t, uint32, keyHash_t> targets;
	std::vector<dispatch_t> dispatches;
	std::vector<std::pair<bufferHandle_t, d3d12Descriptor_t>> bufferSrvs; // raw views of the vertex and joint buffers
	int numVerts = 0;
};
