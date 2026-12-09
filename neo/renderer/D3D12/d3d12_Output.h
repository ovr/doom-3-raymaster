// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_StateMap.h"

// The frame every draw, clear, copy and readback works on, in GL row order: memory row 0 is the bottom of
// the screen, so the rectangles of shared code are used as they are and only the present blit flips rows.
// Colour and depth are TYPELESS (UNORM + SRGB render target views, an R24 depth shader view), one sample each.
// The HDR scene (R13) is a second colour surface of RGBA16F with the same depth, made at its first phase, with
// one more that the gamma composite draws into and then trades roles with (OtherHdr, SwapHdr); the
// G-buffer (R14) five more, d3d12TargetId_t::GBUFFER_FORMATS, made at the first BeginGBuffer; the light target
// (R16) one more of RGBA16F: a transient of the frame's graph (RG5), the surface here only for a caller without one.
// For an HDR display the colour is RGBA16F with one view (OutputFloat): encoded as before, white at 1, values above it.
class idD3D12SceneTarget {
public:
	struct surface_t {
		idComPtr<ID3D12Resource> resource;
		d3d12ResourceState_t state;
		d3d12Descriptor_t srv; // colour: UNORM or RGBA16F; depth: R24_UNORM_X8_TYPELESS
	};
	static constexpr size_t GBUFFER_TARGETS = d3d12TargetId_t::GBUFFER_FORMATS.size();
	static constexpr size_t GBUFFER_ID = 4; // the id target: Texture2D<uint>

	idD3D12SceneTarget( const idD3D12Device & device, idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool,
		idD3D12DescriptorPool & rtvPool, idD3D12DescriptorPool & dsvPool );
	void Create( int width, int height, bool floatOutput = false ); // Init and Resize; the old resources are buried
	[[nodiscard]] bool OutputFloat() const { return outputFloat; }
	// What a draw into Color() keys its PSO with; Rtv( srgb ) is its view.
	[[nodiscard]] d3d12TargetId_t OutputId( bool srgb ) const { return d3d12TargetId_t::Output( srgb, outputFloat ); }
	// The HDR scene, black, when it is missing: the clear goes into the open list.
	void EnsureHdr( idD3D12Barriers & barriers, idD3D12Submitter & submitter );
	// The HDR scene when it is missing: true when made now, for ClearHdr (in RENDER_TARGET) to make it black.
	[[nodiscard]] bool CreateHdr();
	void ClearHdr( ID3D12GraphicsCommandList4 & list ) const { ClearHdr( list, Rtv( false, true ) ); }
	static void ClearHdr( ID3D12GraphicsCommandList4 & list, D3D12_CPU_DESCRIPTOR_HANDLE rtv ); // one HDR surface's view
	// The G-buffer's surfaces when they are missing; false when one could not be made (a lost device).
	[[nodiscard]] bool EnsureGBuffer();
	[[nodiscard]] surface_t & GBuffer( size_t target ) { return gbuffer[target]; }
	[[nodiscard]] std::array<D3D12_CPU_DESCRIPTOR_HANDLE, GBUFFER_TARGETS> GBufferRtvs() const;
	// Every target to zero inside rect, which lies inside the scene; leaves them in RENDER_TARGET.
	void ClearGBuffer( idD3D12Barriers & barriers, ID3D12GraphicsCommandList4 & list, const D3D12_RECT & rect );
	// The light target when it is missing; false when it could not be made (a lost device).
	[[nodiscard]] bool EnsureLights();
	[[nodiscard]] surface_t & Lights() { return lights; }
	// RG5: in a frame's graph the light target is a transient, made by the light target clear; without it (no graph,
	// the tests) the passes use Lights().
	void SetLightsNode( d3d12GraphResource_t node, uint64 graphGeneration ) {
		lightsNode = node;
		lightsGeneration = graphGeneration;
	}
	[[nodiscard]] d3d12GraphResource_t LightsNode( uint64 graphGeneration ) const {
		return ( graphGeneration == lightsGeneration ) ? lightsNode : d3d12GraphResource_t();
	}
	// The HDR scene and the light target, d3d12TargetId_t::Lights.
	[[nodiscard]] std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> LightsRtvs() const { return { Rtv( false, true ), rtvPool.Cpu( rtvLights ) }; }
	// The light target to zero inside rect, which lies inside the scene; leaves it in RENDER_TARGET.
	void ClearLights( idD3D12Barriers & barriers, ID3D12GraphicsCommandList4 & list, const D3D12_RECT & rect );
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Rtv( bool srgb, bool hdr = false ) const {
		return rtvPool.Cpu( hdr ? rtvHdr[hdrScene] : ( srgb ? rtvSrgb : rtvUnorm ) );
	}
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE Dsv() const { return dsvPool.Cpu( dsv ); }
	[[nodiscard]] surface_t & Color( bool hdr = false ) { return hdr ? hdrSurfaces[hdrScene] : color; }
	// The HDR scene's other surface, made at the first call; nullptr without the HDR scene or when it cannot be made.
	[[nodiscard]] surface_t * OtherHdr();
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE OtherHdrRtv() const { return rtvPool.Cpu( rtvHdr[1 - hdrScene] ); }
	// The other surface becomes the HDR scene and Rtv( false, true ) its view. Each keeps its resource, state and
	// views, so a pass declared before it still has the surface it named.
	void SwapHdr() { hdrScene = 1 - hdrScene; }
	[[nodiscard]] surface_t & Depth() { return depth; }
	// The depth's stencil plane, X24_TYPELESS_G8_UINT (.g): R13's TAA reads its responsive mask there.
	[[nodiscard]] d3d12Descriptor_t StencilSrv() const { return stencilSrv; }
	[[nodiscard]] int Width() const { return width; }
	[[nodiscard]] int Height() const { return height; }

private:
	void CreateColor( surface_t & surface, DXGI_FORMAT format, const wchar_t * name );
	void CreateDepth();
	void Bury( surface_t & surface );
	void CreateHdrRtv( const surface_t & surface, D3D12_CPU_DESCRIPTOR_HANDLE rtv );

	const idD3D12Device & device;
	idD3D12Graveyard & graveyard;
	idD3D12DescriptorPool & srvPool;
	idD3D12DescriptorPool & rtvPool;
	idD3D12DescriptorPool & dsvPool;
	surface_t color, depth;
	d3d12Descriptor_t stencilSrv;					// of depth, made and buried with it
	std::array<surface_t, 2> hdrSurfaces;			// R13: the scene none until EnsureHdr, the other until OtherHdr
	int hdrScene = 0;								// which of them is the scene
	std::array<surface_t, GBUFFER_TARGETS> gbuffer; // R14: none until EnsureGBuffer
	surface_t lights;								// R16: none until EnsureLights
	d3d12GraphResource_t lightsNode;
	uint64 lightsGeneration = UINT64_MAX;
	d3d12Descriptor_t rtvUnorm, rtvSrgb, rtvLights, dsv; // stable: Create rewrites the views, the SRVs are new
	std::array<d3d12Descriptor_t, 2> rtvHdr;			 // of hdrSurfaces
	std::array<d3d12Descriptor_t, GBUFFER_TARGETS> rtvGBuffer;
	int width = 0;
	int height = 0;
	bool outputFloat = false;
};

// What the present blit needs for an HDR10 back buffer: the nits of the output's 1.0 and the display's peak.
struct d3d12Hdr10_t {
	float uiWhiteNits;
	float peakNits;
};

// Flip-model swap chain on the engine's window: 3 buffers, the frames in flight as its latency, tearing only at interval
// 0, no Alt+Enter. 8-bit sRGB, or 10-bit ST 2084 over Rec.2020 (SetHdr10) for a display whose HDR is on.
class idD3D12SwapChain {
public:
	static constexpr UINT BUFFERS = 3;
	static constexpr DXGI_FORMAT FORMAT = DXGI_FORMAT_R8G8B8A8_UNORM;
	static constexpr DXGI_FORMAT HDR10_FORMAT = DXGI_FORMAT_R10G10B10A2_UNORM;

	struct backBuffer_t {
		idComPtr<ID3D12Resource> resource;
		d3d12ResourceState_t state; // COMMON is PRESENT
		d3d12Descriptor_t rtv;
	};

	[[nodiscard]] static std::expected<idD3D12SwapChain, idStr> Create( const idD3D12Device & owner, idD3D12Queue & queue,
		idD3D12DescriptorPool & rtvs, HWND window, int clientWidth, int clientHeight, UINT latencyFrames );
	[[nodiscard]] presentResult_t Present( presentMode_t mode ); // OCCLUDED → OK; removed, reset, hung → DEVICE_LOST
	void WaitForLatency();										 // the waitable object, at most 1 s
	void SetLatency( UINT frames );								 // SetMaximumFrameLatency when it changes
	void Resize( int newWidth, int newHeight );					 // GPU idle; ResizeBuffers with the creation flags
	// GPU idle; the same swap chain with other buffers. False, and the 8-bit chain, when HDR10 is refused.
	bool SetHdr10( bool enable );
	[[nodiscard]] bool Hdr10() const { return hdr10; }
	[[nodiscard]] backBuffer_t & Current();
	[[nodiscard]] int Width() const { return width; }
	[[nodiscard]] int Height() const { return height; }

private:
	idD3D12SwapChain() = default;
	void AcquireBuffers();

	const idD3D12Device * device = nullptr; // pointers: the object is moved once, out of Create
	idD3D12DescriptorPool * rtvPool = nullptr;
	idComPtr<IDXGISwapChain3> swapChain;
	std::array<backBuffer_t, BUFFERS> buffers;
	idD3D12Event latency;
	UINT flags = 0; // the same in CreateSwapChainForHwnd and ResizeBuffers
	UINT maxLatency = 1;
	int width = 0;
	int height = 0;
	bool hdr10 = false;
};

// A copy into a readback buffer with 256-byte rows, WaitIdle, RGBA → tight RGB, rows in memory order (GL's bottom-up).
class idD3D12Readback {
public:
	idD3D12Readback( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Barriers & barriers,
		idD3D12Graveyard & graveyard );
	// x, y in GL's output coordinates. flipRows: the source is a back buffer, whose row 0 is the top of the screen.
	void Read( ID3D12Resource & source, d3d12ResourceState_t & state, int x, int y, int width, int height,
		byte * rgb, bool flipRows );

private:
	const idD3D12Device & device;
	idD3D12Submitter & submitter;
	idD3D12Barriers & barriers;
	idD3D12Graveyard & graveyard;
	idComPtr<ID3D12Resource> buffer; // grows; the old one is buried
	uint64 size = 0;
};
