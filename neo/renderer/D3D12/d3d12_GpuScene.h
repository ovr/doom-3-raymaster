// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The GPU scene's persistent half (R15): the geometry records and the material records, each in a DEFAULT buffer
	with a raw view, kept up to date by the writes of each update, and a CPU copy of both. A buffer only grows; a
	bigger one gets the old records by a GPU copy. A material's textures are the views of SAMPLED textures (the
	black fallback for anything else) and its samplers slots it holds for as long as it names them, so destroying
	a texture a record views invalidates the scene until the next full update. The instances and the lights are
	written whole by every applied update into buffers of their own, which only grow too.
*/

#include <array>
#include <map>
#include <span>

#include "../GpuScene.h"
#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_Textures.h"

class idD3D12GpuScene {
public:
	struct stats_t {
		int writes = 0;
		int copies = 0; // runs of consecutive geometry records
		int materials = 0;
		uint64 bytes = 0;
		bool full = false;
	};
	// A buffer of records with a raw view of all of them.
	struct table_t {
		idComPtr<ID3D12Resource> buffer;
		d3d12ResourceState_t state;
		d3d12Descriptor_t srv;
		int capacity = 0; // records
	};

	idD3D12GpuScene( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Graveyard & graveyard,
		idD3D12DescriptorPool & srvPool, idD3D12Barriers & barriers, idD3D12Uploader & uploader,
		idD3D12TextureStore & textures, idD3D12SamplerHeap & samplers );
	~idD3D12GpuScene();
	idD3D12GpuScene( const idD3D12GpuScene & ) = delete;
	idD3D12GpuScene & operator=( const idD3D12GpuScene & ) = delete;

	// R15. False: not applied, and nothing may be read until a full update applies.
	[[nodiscard]] bool Update( const gpuSceneUpdate_t & update );
	[[nodiscard]] bool Valid() const { return valid; }
	[[nodiscard]] gpuSceneRefusal_t Refusal() const { return refusal; } // of the last Update
	// The records as the GPU holds them, by index; entries of no live slot are stale.
	[[nodiscard]] std::span<const gpuSceneGeometry_t> Geometries() const { return mirror; }
	// With views in textures[] and sampler slots in samplers[]; entries no geometry names are stale.
	[[nodiscard]] std::span<const gpuSceneMaterial_t> Materials() const { return materialMirror; }
	// The last update's instances and static buffers: this frame's, while Valid.
	[[nodiscard]] std::span<const gpuSceneInstance_t> Instances() const { return instances; }
	[[nodiscard]] bufferHandle_t StaticVertexBuffer() const { return staticVertexBuffer; }
	[[nodiscard]] bufferHandle_t StaticIndexBuffer() const { return staticIndexBuffer; }
	[[nodiscard]] bufferHandle_t FrameVertexBuffer() const { return frameVertexBuffer; } // R27
	[[nodiscard]] bufferHandle_t FrameIndexBuffer() const { return frameIndexBuffer; }
	[[nodiscard]] ID3D12Resource * Buffer() const { return geometryTable.buffer.Get(); }
	[[nodiscard]] d3d12ResourceState_t & BufferState() { return geometryTable.state; }
	[[nodiscard]] d3d12Descriptor_t BufferSrv() const { return geometryTable.srv; } // raw, of every record
	[[nodiscard]] int Capacity() const { return geometryTable.capacity; }
	[[nodiscard]] table_t & MaterialTable() { return materialTable; }
	// gpuSceneInstanceRecord_t of Instances(), in their order; no buffer while there were none.
	[[nodiscard]] table_t & InstanceTable() { return instanceTable; }
	// R21: the view entities a view's draws name, whole; false when the table cannot hold them.
	[[nodiscard]] bool WriteSpaces( std::span<const gpuSceneSpace_t> spaces );
	[[nodiscard]] table_t & SpaceTable() { return spaceTable; }
	// The frame's graph: a grown table's copy is a COPY pass of it. Without one the copy goes into the list.
	void SetGraph( idD3D12RenderGraph * frameGraph, idD3D12DebugGroups * passGroups ) {
		graph = frameGraph;
		groups = passGroups;
	}
	// The texture has another view (SetLevels): the material and light records that name it get it, written at once.
	void TextureViewChanged( textureHandle_t texture );
	// What a draw from the tables reads: the space and material tables, uses of its pass.
	[[nodiscard]] std::array<d3d12GraphRead_t, 2> TableReads();
	// The reads of a material's textures that the graph must transition (TextureStore::Read), for a draw from the tables.
	void DrawReads( uint32 material, std::vector<d3d12GraphRead_t> & reads ) const;
	// The last update's lights (gpuSceneLight_t, views in projection and falloff); no buffer while there were none.
	[[nodiscard]] ID3D12Resource * LightBuffer() const { return lightBuffer.Get(); }
	[[nodiscard]] d3d12ResourceState_t & LightBufferState() { return lightState; }
	[[nodiscard]] d3d12Descriptor_t LightBufferSrv() const { return lightSrv; }
	[[nodiscard]] int NumLights() const { return numLights; }
	// A material written since the last full update has a roughness or a metalness map, or an RGB diffuse: the
	// passes that read the material's flags (RT_PBR).
	[[nodiscard]] bool HasPbr() const { return pbr; }
	// The last update asked for the acceleration structures.
	[[nodiscard]] bool Traces() const { return traces; }
	[[nodiscard]] const stats_t & LastStats() const { return stats; }
	// Before a pass traces: a record's texture may be read by no draw, or uploaded again (a video) since. The reads of
	// every texture a record or light names that the graph must transition.
	void TextureReads( std::vector<d3d12GraphRead_t> & reads ) const;
	// What was applied last: a build of the acceleration structures follows each new one.
	[[nodiscard]] uint32 SceneId() const { return sceneId; }
	[[nodiscard]] uint32 Sequence() const { return sequence; }
	[[nodiscard]] int StaticGeneration() const { return staticGeneration; }

private:
	// keep: the old records are copied into a bigger buffer.
	[[nodiscard]] bool Reserve( table_t & table, int records, size_t stride, const wchar_t * name, bool keep );
	[[nodiscard]] bool RecordTexturesLive();
	[[nodiscard]] gpuSceneRefusal_t DeltaRefusal( const gpuSceneFrame_t & frame );
	[[nodiscard]] bool WriteLights( std::span<const gpuSceneLightWrite_t> lights );
	[[nodiscard]] bool WriteInstances( std::span<const gpuSceneInstance_t> written );
	void WriteGeometries( const gpuSceneFrame_t & frame );
	void WriteMaterials( const gpuSceneFrame_t & frame );
	// The view a record holds of texture; sampled the texture when it is SAMPLED, else NONE (the fallback's view).
	[[nodiscard]] uint32 View( textureHandle_t texture, textureHandle_t & sampled );
	void SetRecordTexture( size_t record, int slot, textureHandle_t sampled );
	void SetRecordSampler( size_t record, int slot, textureHandle_t sampled );
	void DropRecordTextures();

	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	idD3D12Barriers & barriers;
	idD3D12Uploader & uploader;
	idD3D12TextureStore & textures;
	idD3D12SamplerHeap & samplers;
	idD3D12RenderGraph * graph = nullptr;
	idD3D12DebugGroups * groups = nullptr;

	table_t geometryTable;
	std::vector<gpuSceneGeometry_t> mirror;
	table_t materialTable;
	std::vector<gpuSceneMaterial_t> materialMirror;
	bool pbr = false;
	bool traces = false;
	std::vector<std::array<textureHandle_t, GPU_SCENE_IMAGES>> recordTextures; // by material, the SAMPLED textures it views
	std::vector<std::array<uint32, GPU_SCENE_IMAGES>> recordSamplers;		   // by material, the slots it holds; NO_SAMPLER none
	std::map<textureHandle_t, int> textureUses;								   // of recordTextures: what TextureReads walks
	table_t instanceTable;
	table_t spaceTable;
	std::vector<gpuSceneInstance_t> instances;
	std::vector<gpuSceneInstanceRecord_t> instanceScratch;
	std::vector<byte> scratch;

	idComPtr<ID3D12Resource> lightBuffer;
	d3d12ResourceState_t lightState;
	d3d12Descriptor_t lightSrv;
	int lightCapacity = 0;
	int numLights = 0;
	std::vector<gpuSceneLight_t> lightScratch;						 // the records of the last update
	std::vector<std::array<textureHandle_t, 2>> lightRecordTextures; // by light, the SAMPLED textures it views
	std::vector<textureHandle_t> lightTextures;						 // SAMPLED ones the lights view, for TextureReads
	bufferHandle_t staticVertexBuffer = bufferHandle_t::NONE;
	bufferHandle_t staticIndexBuffer = bufferHandle_t::NONE;
	bufferHandle_t frameVertexBuffer = bufferHandle_t::NONE;
	bufferHandle_t frameIndexBuffer = bufferHandle_t::NONE;

	bool valid = false;
	gpuSceneRefusal_t refusal = gpuSceneRefusal_t::NONE;
	uint32 sceneId = 0;
	uint32 sequence = 0;
	int staticGeneration = -1;
	uint64 sampledDestroyed = 0;
	stats_t stats;
};
