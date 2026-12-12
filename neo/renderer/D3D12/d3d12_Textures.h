// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include "d3d12_Descriptors.h"
#include "d3d12_Formats.h"
#include "d3d12_HandleTable.h"
#include "d3d12_Memory.h"
#include "d3d12_RenderGraph.h"

#include <functional>
#include <map>

/*
	Textures: one resource per textureHandle_t (committed; one SetLevels makes is placed), created in COPY_DEST with every level and face
	(a cube is a 2D array of 6 in GL's face order, subresource = level + face * levels). Uploads are copies
	recorded in the open list (R4); a texture leaves COPY_DEST only when a pass samples it (Read).
	Rows are never flipped: row 0 of an upload is row 0 of the texture, as in GL.

	With RecordUploads( true ) every upload keeps a hash of the bytes it copied after conversion (the
	blocks, idDxtDecoder's output, the swapped 565 words), and idD3D12TextureCheck reads every such
	subresource back and hashes it again: d3d12_checkImages and r_d3d12CheckImages.

	A copy (CopyOutputToTexture, CopyDepthToTexture) redefines level 0 at the size of its box, as
	glCopyTexImage2D does; a colour copy of the HDR scene (R13) is an RGBA16F surface, which marks its
	contents linear. The texture keeps the surfaces of its last two sizes and formats: the current one and
	a spare, swapped back in when a copy has them again, so resolution scaling and a frame that copies the
	HDR scene and then the output (heat haze, then RB_PostProcess) never recreate one.
	A third size buries the spare after the open list (R5). Levels 1 and up of GL's texture keep the
	size of its creation, so after a copy at another size GL sees an incomplete texture under a mipmap
	filter and samples (0,0,0,1): SampledView gives the black fallback then (T6).
*/

// A range of one of idD3D12TextureHeaps' heaps.
struct d3d12HeapBlock_t {
	uint32 heap = 0;
	uint64 offset = 0;
	uint64 size = 0;
};

// Heaps for the surfaces SetLevels makes: a placed resource costs a small part of a committed one (0.43 ms each on
// an RX 7900 XTX). First fit at the resource's alignment; free blocks merge, and an empty heap goes once another is.
class idD3D12TextureHeaps {
public:
	static constexpr uint64 HEAP_BYTES = 64ull << 20;
	explicit idD3D12TextureHeaps( const idD3D12Device & device ) : device( device ) {}
	// nullptr when it does not fit a heap or the device refuses: the caller makes a committed one
	[[nodiscard]] idComPtr<ID3D12Resource> Create( const D3D12_RESOURCE_DESC & desc, const d3d12FormatInfo_t & format, D3D12_RESOURCE_STATES initial,
		d3d12HeapBlock_t & block );
	void Free( const d3d12HeapBlock_t & block ); // once the GPU is done with the resource; a heap gone ignores it
	void DestroyAll();							 // after every placed resource
	[[nodiscard]] int Heaps() const;
	[[nodiscard]] uint64 Used() const;

private:
	struct heap_t {
		idComPtr<ID3D12Heap> heap;
		std::map<uint64, uint64> free; // offset, size
		uint64 used = 0;
	};
	[[nodiscard]] bool Take( heap_t & heap, uint64 size, uint64 alignment, uint64 & offset );
	const idD3D12Device & device;
	std::vector<std::unique_ptr<heap_t>> heaps; // a heap's index stays; a released one is null
};

// 64-bit hash of bytes, continued from hash; 8 bytes a step. The upload and the check hash the same rows.
[[nodiscard]] uint64 D3D12_HashBytes( uint64 hash, std::span<const byte> bytes );
constexpr uint64 D3D12_HASH_SEED = 0x9E3779B97F4A7C15ull;

// The last upload of one subresource, as the check compares it.
struct d3d12UploadRecord_t {
	uint64 hash = D3D12_HASH_SEED;
	uint32 rowBytes = 0; // of each row it wrote, from x = 0
	uint32 rows = 0;	 // pixel rows, or block rows of a BC resource
	bool uploaded = false;
};

// What the surface of a colour copy holds.
enum class d3d12CopyColor_t : uint8 {
	BYTES,		 // the texture's own format
	FLOAT_GAMMA, // RGBA16F: the float output, encoded as the bytes are, with values above 1
	FLOAT_LINEAR // RGBA16F: the HDR scene, radiance times PreExposure
};

// The resource formats r_d3d12Stats counts the texture bytes of.
enum class d3d12TextureClass_t : uint8 {
	BC1,
	BC3,
	BC4,
	BC5,
	BC6H,
	BC7,
	RGBA8,
	FLOAT,
	OTHER,
	COUNT
};
[[nodiscard]] const char * D3D12_TextureClassName( d3d12TextureClass_t textureClass );

struct d3d12TextureSurface_t {
	idComPtr<ID3D12Resource> resource;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // of the resource
	d3d12ResourceState_t state;
	d3d12Descriptor_t srv; // in the SRV pool, with the format's mapping
	d3d12Descriptor_t rtv; // a format with an RTV only (DEPTH_COPY, a linear COLOR_COPY)
	int width = 0;
	int height = 0;
	int levels = 0;
	int faces = 0;
	uint64 bytes = 0;		// GPU memory of the resource
	d3d12HeapBlock_t block; // placed in idD3D12TextureHeaps; size 0: committed
	d3d12CopyColor_t copy = d3d12CopyColor_t::BYTES;
	[[nodiscard]] bool Float() const { return copy != d3d12CopyColor_t::BYTES; }
	[[nodiscard]] bool Linear() const { return copy == d3d12CopyColor_t::FLOAT_LINEAR; }
	// a BC7 diffuse map holds RGB where id's hold YCoCg (image_modernFormats)
	[[nodiscard]] bool RgbDiffuse() const { return format == DXGI_FORMAT_BC7_UNORM; }
};

// What a copy writes into its target.
enum class d3d12CopyKind_t : uint8 {
	COLOR, // the scene's colour: an R8G8B8A8_UNORM 2D texture (COLOR_COPY)
	DEPTH  // the scene's depth through the depth-copy pass: an R32_FLOAT 2D texture with an RTV (DEPTH_COPY)
};

// What a textureHandle_t names.
struct d3d12Texture_t {
	idImageOpts opts; // as created: a copy changes the surface only
	textureRole_t role = textureRole_t::SAMPLED;
	textureKind_t kind = textureKind_t::TEX_2D;
	d3d12FormatInfo_t format;
	d3d12TextureSurface_t surface; // what draws sample
	d3d12TextureSurface_t spare;   // copy targets: the surface of the other recent size
	uint64 sampler = 0;			   // D3D12_PackSampler of the last SetSampler; a colour copy makes it LINEAR + CLAMP
	uint32 samplerSlot = 0;		   // sampler's slot in the shader-visible sampler heap
	bool copiedResized = false;	   // the last copy had another size than the creation (T6)
	int firstLevel = 0;			   // the level of opts that is the surface's level 0 (SetLevels)
	int allLevels = 1;			   // of opts, as the size allows
	idStr name;
	std::vector<d3d12UploadRecord_t> uploads; // by subresource of surface, while uploads are recorded

	// GL's texture is incomplete: level 0 does not match the mips a mipmap filter reads.
	[[nodiscard]] bool IncompleteCopy() const;
};

class idD3D12TextureStore {
public:
	// unalignedBlocks: OPTIONS8 (the device's, or false to test the decoding path).
	idD3D12TextureStore( const idD3D12Device & device, idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool,
		idD3D12DescriptorPool & rtvPool, idD3D12SamplerHeap & samplers, idD3D12Uploader & uploader,
		idD3D12Barriers & barriers, bool unalignedBlocks );
	void CreateDefaults(); // R11: the opaque black 2D and cube an unbound slot samples
	// Every level of opts; contents undefined until uploaded. NONE for FMT_NONE, a lost device or a full table.
	// firstLevel: the surface holds the levels of opts from it on (SetLevels).
	[[nodiscard]] textureHandle_t Create( const idImageOpts & opts, textureRole_t role, const samplerDesc_t & sampler, const char * name,
		int firstLevel = 0 );
	// A 2D SAMPLED texture keeps the levels from firstLevel on: a new surface whose view replaces the old, the levels
	// both hold copied on the GPU, the others undefined until uploaded; the old surface dies after the open list.
	// false when nothing changed (a dead handle, another kind or role, the same levels).
	bool SetLevels( textureHandle_t texture, int firstLevel );
	// Surfaces SetLevels replaced so far: views kept elsewhere of an older count may name a dead surface.
	[[nodiscard]] uint64 LevelChanges() const { return levelChanges; }
	[[nodiscard]] const idD3D12TextureHeaps & Heaps() const { return heaps; }
	void Destroy( textureHandle_t texture ); // the resource and its views die after the open list
	// One level of one face (R4); width, height and pixelPitch as UploadTexture gives them. mipLevel is a level of
	// opts: one before firstLevel is dropped.
	void Upload( textureHandle_t texture, int mipLevel, int face, int width, int height, const void * pixels,
		int pixelPitch );
	void SetSampler( textureHandle_t texture, const samplerDesc_t & sampler );
	[[nodiscard]] d3d12Texture_t * Find( textureHandle_t texture ) { return table.Find( texture ); }
	[[nodiscard]] d3d12Texture_t & Get( textureHandle_t texture ) { return table.Get( texture ); }
	[[nodiscard]] textureHandle_t FindByName( const char * name ); // case-insensitive; NONE when there is none
	// The surface a copy of a width x height box writes: the current one, the spare, or a new one-level surface.
	// A colour copy sets LINEAR and CLAMP, as GL's copy does. nullptr for a dead handle or a texture of another kind.
	// color: what a colour copy holds; a float one gets an RGBA16F surface.
	[[nodiscard]] d3d12TextureSurface_t * PrepareCopyTarget( textureHandle_t texture, d3d12CopyKind_t kind, int width, int height,
		d3d12CopyColor_t color = d3d12CopyColor_t::BYTES );
	// The texture's level 0 is a float copy of the HDR scene; false for NONE and a dead handle.
	[[nodiscard]] bool IsLinear( textureHandle_t texture ) const;
	// The view a slot of this kind samples: the texture's, or the black fallback for NONE, a dead handle, the
	// other kind or an incomplete copy.
	[[nodiscard]] d3d12Descriptor_t SampledView( textureHandle_t texture, textureKind_t kind );
	[[nodiscard]] d3d12Descriptor_t Fallback( textureKind_t kind ) const { return fallbacks[static_cast<size_t>( kind )].srv; }
	// ALL_SHADER_RESOURCE, batched, for a caller without a graph
	void MakeReadable( textureHandle_t texture );
	// What a pass that samples the texture uses so the graph makes it readable (RG3): one a pass of the frame's graph
	// names, or one out of ALL_SHADER_RESOURCE. nullopt for one that stays readable as it is, and a dead handle.
	[[nodiscard]] std::optional<d3d12GraphRead_t> Read( textureHandle_t texture );
	void RecordUploads( bool record ) { recordUploads = record; }
	// visit( handle, texture ) in handle index order; it must not create or destroy.
	template<typename F>
	void ForEach( F && visit ) { table.ForEach( std::forward<F>( visit ) ); }
	void DestroyAll();	 // Shutdown, the GPU idle
	void DestroyHeaps(); // after the graveyard's CollectAll: a placed surface buried last lives in one
	[[nodiscard]] int Num() const { return table.Num(); }
	[[nodiscard]] uint64 Bytes() const { return bytes; }
	[[nodiscard]] uint64 Bytes( d3d12TextureClass_t textureClass ) const { return classBytes[static_cast<size_t>( textureClass )]; }
	[[nodiscard]] int CopySurfacesThisFrame() const { return copySurfaces; } // P1: 0 while the copy sizes repeat
	// SAMPLED textures destroyed so far: views kept elsewhere (the GPU scene's records) of an older count may be dead.
	[[nodiscard]] uint64 SampledDestroyed() const { return sampledDestroyed; }
	// Creations, deaths, uploads, copy targets and readbacks so far: while the count stands, a texture a pass made
	// readable stays so.
	[[nodiscard]] uint64 StateChanges() const { return stateChanges; }
	void NoteStateChange() { stateChanges++; } // for a client that transitions a surface itself
	// The frame's graph, whose passes may name a surface Destroy ends or PrepareCopyTarget moves (RG3), and that
	// Read asks.
	void SetGraph( idD3D12RenderGraph * frameGraph ) { graph = frameGraph; }
	void ResetFrameCounters() { copySurfaces = 0; }

private:
	[[nodiscard]] bool CreateSurface( d3d12TextureSurface_t & surface, const d3d12FormatInfo_t & format, textureKind_t kind,
		int width, int height, int levels, const char * name, bool placed = false );
	void BurySurface( d3d12TextureSurface_t & surface );		   // after the open list; its bytes leave the total
	void Count( const d3d12TextureSurface_t & surface, bool add ); // its bytes into the totals or out of them
	void ChangeSampler( d3d12Texture_t & texture, uint64 packed ); // the new slot first, then the old one released
	// The rows of one region, converted, into staging and the copy; returns what the check compares.
	[[nodiscard]] d3d12UploadRecord_t CopyRegion( d3d12TextureSurface_t & surface, const d3d12FormatInfo_t & format, UINT subresource,
		bool wholeLevel, int width, int height, const byte * source, size_t sourcePitch, bool record );

	const idD3D12Device & device;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	idD3D12DescriptorPool & rtvPool;
	idD3D12SamplerHeap & samplers;
	idD3D12Uploader & uploader;
	idD3D12Barriers & barriers;
	bool unalignedBlocks;
	bool recordUploads = false;
	idD3D12TextureHeaps heaps;
	idD3D12HandleTable<d3d12Texture_t, textureHandle_t> table;
	std::array<d3d12TextureSurface_t, 2> fallbacks; // by textureKind_t
	std::vector<byte> scratch;						// a converted row, or a decoded DXT level
	std::vector<byte> rowScratch;
	uint64 bytes = 0;
	std::array<uint64, static_cast<size_t>( d3d12TextureClass_t::COUNT )> classBytes = {};
	uint64 sampledDestroyed = 0;
	uint64 levelChanges = 0;
	uint64 stateChanges = 0;
	idD3D12RenderGraph * graph = nullptr;
	int copySurfaces = 0; // created by PrepareCopyTarget this frame
};

struct d3d12TextureCheckResult_t {
	int textures = 0;
	int unrecorded = 0; // textures without a recorded upload: render copies, or loaded before recording
	int subresources = 0;
	int mismatches = 0;
	uint64 bytes = 0; // read back
};

// Reads every recorded subresource back through a READBACK buffer and compares its hash; prints each
// mismatch and a summary line. Submits and waits for the GPU: between frames only.
class idD3D12TextureCheck {
public:
	idD3D12TextureCheck( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Barriers & barriers,
		idD3D12Graveyard & graveyard );
	d3d12TextureCheckResult_t Run( idD3D12TextureStore & store );

private:
	static constexpr uint64 BATCH = 64 << 20; // read back per wait
	struct pending_t {
		const d3d12Texture_t * texture;
		UINT subresource;
		uint64 offset;
		UINT rowPitch;
		d3d12UploadRecord_t expected;
	};
	void Compare( d3d12TextureCheckResult_t & result ); // WaitIdle, then the hashes of pending

	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12Barriers & barriers;
	idD3D12Graveyard & graveyard;
	idComPtr<ID3D12Resource> buffer;
	uint64 size = 0;
	uint64 used = 0;
	std::vector<pending_t> pending;
};
