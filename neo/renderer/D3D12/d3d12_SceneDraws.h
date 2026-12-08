// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R25: the commands of a view's draws from the GPU scene's tables, in one buffer that grows:
	  [commands: d3d12SceneCommand_t][bounds: two float4 each]   written through the uploader, then
	  scene cull   COMPUTE  internal/sceneCull.hlsl, a thread per command: its instance count goes to 0 when its
	                        bounds lie past one side plane of its view entity's clip space
	The recorder draws runs of them with ExecuteIndirect (idD3D12DrawRecorder::DrawScene) in their order: a culled
	command draws nothing, the others what DrawIndexed would. The commands stand until End.
*/

#include "../RenderBackend.h"
#include "d3d12_Buffers.h"
#include "d3d12_Descriptors.h"
#include "d3d12_Draw.h"
#include "d3d12_Memory.h"
#include "d3d12_Pipelines.h"
#include "d3d12_RenderGraph.h"

class idD3D12GpuScene;
class idD3D12InternalPasses;

// One command as the signature reads it: the records of b3, the draw.
struct d3d12SceneCommand_t {
	uint32 sceneRecord[3];
	D3D12_DRAW_INDEXED_ARGUMENTS draw;
};
static_assert( sizeof( d3d12SceneCommand_t ) == 32 );

class idD3D12SceneDraws {
public:
	idD3D12SceneDraws( const idD3D12Device & device, const idD3D12RootSignature & root, const idD3D12ComputeRootSignature & computeRoot,
		idD3D12InternalPasses & passes, idD3D12Graveyard & graveyard, idD3D12Barriers & barriers, idD3D12DescriptorPool & srvPool,
		idD3D12BufferStore & buffers, idD3D12Uploader & uploader );
	idD3D12SceneDraws( const idD3D12SceneDraws & ) = delete;
	idD3D12SceneDraws & operator=( const idD3D12SceneDraws & ) = delete;
	// The view's commands, written and culled. False: none taken (a lost device, no tables, the buffer could not
	// grow).
	[[nodiscard]] bool Begin( idD3D12RenderGraph & graph, idD3D12GpuScene & gpuScene, std::span<const sceneDraw_t> draws, bufferHandle_t vertexBuffer,
		bufferHandle_t indexBuffer, idD3D12DebugGroups * groups );
	void End() { count = 0; }
	// Commands [first, first + num) of the last Begin, drawn from vertexBuffer and indexBuffer; none past them.
	[[nodiscard]] std::optional<d3d12SceneRun_t> Run( int first, int num, bufferHandle_t vertexBuffer, bufferHandle_t indexBuffer );

private:
	[[nodiscard]] bool Reserve( idD3D12RenderGraph & graph, uint64 bytes );

	const idD3D12Device & device;
	const idD3D12RootSignature & root;
	const idD3D12ComputeRootSignature & computeRoot;
	idD3D12InternalPasses & passes;
	idD3D12Graveyard & graveyard;
	idD3D12Barriers & barriers;
	idD3D12DescriptorPool & srvPool;
	idD3D12BufferStore & buffers;
	idD3D12Uploader & uploader;
	idComPtr<ID3D12CommandSignature> signature;
	d3d12ComputePipeline_t pipeline; // both on first use
	idComPtr<ID3D12Resource> buffer;
	d3d12ResourceState_t state;
	d3d12Descriptor_t uav;
	uint64 capacity = 0;
	std::vector<byte> bytes;
	std::shared_ptr<std::vector<uint32>> materials; // of each command, a new one per Begin: the runs before hold theirs
	bufferHandle_t vertices = bufferHandle_t::NONE;
	bufferHandle_t indexes = bufferHandle_t::NONE;
	int count = 0;
};
