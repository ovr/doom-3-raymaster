// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include "d3d12_Descriptors.h"
#include "d3d12_Memory.h"
#include "d3d12_StateMap.h"

// r_multiSamples → the scene's sample count: the largest of 2, 4, 8 at most requested that the adapter
// has for RGBA8, RGBA16F and D24S8 together (d3d12Features_t::samples, by log2); 1 below 2 or when none fits.
[[nodiscard]] UINT					D3D12_SceneSamples( int requested, std::span<const bool, 4> supported );

// The frame every draw, clear, copy and readback works on, in GL row order: memory row 0 is the bottom of
// the screen, so the rectangles of shared code are used as they are and only the present blit flips rows.
// Colour and depth are TYPELESS (UNORM + SRGB render target views, an R24 depth shader view); MSAA adds a resolve texture.
// The HDR scene (R13) is a second colour surface of RGBA16F with the same depth, made at its first phase, with
// one more that the gamma composite draws into and then trades places with (OtherHdr, SwapHdr); the
// G-buffer (R14) four more, d3d12TargetId_t::GBUFFER_FORMATS, made at the first BeginGBuffer (under MSAA see
// gbufferLayout_t); the light target (R16) one more of RGBA16F, made at the first BeginTracedLights. MSAA surfaces
// take the standard sample pattern (D3D12_SampleDesc).
class idD3D12SceneTarget {
public:
	struct surface_t {
		idComPtr<ID3D12Resource>	resource;
		d3d12ResourceState_t		state;
		d3d12Descriptor_t			srv;			// colour: UNORM or RGBA16F; depth: R24_UNORM_X8_TYPELESS
		d3d12Descriptor_t			uav;			// gbufferLayout_t::COPIED: the copies' store view
	};
	// R14 under MSAA, whose readers read one sample (ReadGBuffer; ReadDepth: the depth's sample 0 in D24S8, copied
	// first). AT_SAMPLE0: one sample drawn at sample 0's position against that copy, so a pixel gets what sample 0
	// would; COPIED: multisampled, and sample 0 copied out after the draws.
	enum class gbufferLayout_t : uint8 { SAMPLES, AT_SAMPLE0, COPIED };
	// With AT_SAMPLE0 the depth's copy is written and transitioned only while sample 0's position is set (D3D
	// requires it of a depth buffer), and rests in the render graph's DEPTH_READ state outside the G-buffer.
	static constexpr D3D12_RESOURCE_STATES	DEPTH_READ_STATE = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
	static constexpr size_t			GBUFFER_TARGETS = d3d12TargetId_t::GBUFFER_FORMATS.size();

									idD3D12SceneTarget( const idD3D12Device & device, idD3D12Graveyard & graveyard, idD3D12DescriptorPool & srvPool,
										idD3D12DescriptorPool & rtvPool, idD3D12DescriptorPool & dsvPool );
	void							Create( int width, int height, UINT samples );	// Init and Resize; the old resources are buried
	// The HDR scene, black, when it is missing: the clear goes into the open list.
	void							EnsureHdr( idD3D12Barriers & barriers, idD3D12Submitter & submitter );
	// The G-buffer's surfaces when they are missing; false when one could not be made (a lost device).
	[[nodiscard]] bool				EnsureGBuffer();
	[[nodiscard]] surface_t &		GBuffer( size_t target ) { return gbuffer[target]; }
	[[nodiscard]] gbufferLayout_t	GBufferLayout() const;
	[[nodiscard]] UINT				GBufferSamples() const { return ( GBufferLayout() == gbufferLayout_t::COPIED ) ? samples : 1; }
	// Tests: COPIED under MSAA although the adapter could draw at sample 0. The G-buffer is made again.
	void							ForceGBufferCopies( bool force );
	[[nodiscard]] surface_t &		ReadGBuffer( size_t target ) {
		return ( GBufferLayout() == gbufferLayout_t::COPIED ) ? gbufferSample0[target] : gbuffer[target];
	}
	[[nodiscard]] surface_t &		ReadDepth() { return ( samples > 1 ) ? depthSample0 : depth; }
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE	DepthSample0Dsv() const { return dsvPool.Cpu( dsvSample0 ); }
	// What the G-buffer's draws test against.
	[[nodiscard]] surface_t &		GBufferDepth() { return ( GBufferLayout() == gbufferLayout_t::AT_SAMPLE0 ) ? depthSample0 : depth; }
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE	GBufferDsv() const {
		return dsvPool.Cpu( ( GBufferLayout() == gbufferLayout_t::AT_SAMPLE0 ) ? dsvSample0 : dsv );
	}
	// COPIED: the view the copy reads target through, UNORM for an sRGB one, so every value keeps its bits.
	[[nodiscard]] d3d12Descriptor_t	GBufferCopySrv( size_t target ) const {
		return gbufferCopySrv[target].IsValid() ? gbufferCopySrv[target] : gbuffer[target].srv;
	}
	[[nodiscard]] std::array<D3D12_CPU_DESCRIPTOR_HANDLE, GBUFFER_TARGETS>	GBufferRtvs() const;
	// Every target to zero inside rect, which lies inside the scene; leaves them in RENDER_TARGET.
	void							ClearGBuffer( idD3D12Barriers & barriers, ID3D12GraphicsCommandList4 & list, const D3D12_RECT & rect );
	// The light target when it is missing; false when it could not be made (a lost device).
	[[nodiscard]] bool				EnsureLights();
	[[nodiscard]] surface_t &		Lights() { return lights; }
	// The HDR scene and the light target, d3d12TargetId_t::Lights.
	[[nodiscard]] std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2>	LightsRtvs() const { return { Rtv( false, true ), rtvPool.Cpu( rtvLights ) }; }
	// The light target to zero inside rect, which lies inside the scene; leaves it in RENDER_TARGET.
	void							ClearLights( idD3D12Barriers & barriers, ID3D12GraphicsCommandList4 & list, const D3D12_RECT & rect );
	[[nodiscard]] d3d12TargetId_t	Target( bool srgb, bool hdr = false ) const { return d3d12TargetId_t::Of( srgb, samples, hdr ); }
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE	Rtv( bool srgb, bool hdr = false ) const {
		return rtvPool.Cpu( hdr ? rtvHdr : ( srgb ? rtvSrgb : rtvUnorm ) );
	}
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE	Dsv() const { return dsvPool.Cpu( dsv ); }
	[[nodiscard]] surface_t &		Color( bool hdr = false ) { return hdr ? hdrColor : color; }
	// The HDR scene's other surface, made at the first call; nullptr without the HDR scene or when it cannot be made.
	[[nodiscard]] surface_t *		OtherHdr();
	[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE	OtherHdrRtv() const { return rtvPool.Cpu( rtvHdrOther ); }
	// The other surface becomes the HDR scene and Rtv( false, true ) its view; no transition of either may be pending.
	void							SwapHdr();
	[[nodiscard]] surface_t &		Depth() { return depth; }
	// One sample: Color(). MSAA: the colour resolved into the resolve texture first, only inside region when
	// there is one (a copy's box), which must lie inside the scene.
	[[nodiscard]] surface_t &		Resolved( idD3D12Barriers & barriers, idD3D12Submitter & submitter,
										std::optional<D3D12_RECT> region = std::nullopt, bool hdr = false );
	[[nodiscard]] int				Width() const { return width; }
	[[nodiscard]] int				Height() const { return height; }
	[[nodiscard]] UINT				Samples() const { return samples; }

private:
	void							CreateColor( surface_t & surface, DXGI_FORMAT format, UINT sampleCount, bool renderTarget, const wchar_t * name );
	void							CreateGBufferSurface( surface_t & surface, DXGI_FORMAT format, UINT sampleCount, bool renderTarget,
										const wchar_t * name );
	void							CreateDepth();
	void							CreateDepthSample0();
	void							Bury( surface_t & surface );
	void							BuryGBuffer();
	void							CreateHdrRtv( const surface_t & surface, D3D12_CPU_DESCRIPTOR_HANDLE rtv );

	const idD3D12Device &			device;
	idD3D12Graveyard &				graveyard;
	idD3D12DescriptorPool &			srvPool;
	idD3D12DescriptorPool &			rtvPool;
	idD3D12DescriptorPool &			dsvPool;
	surface_t						color, depth, resolved;
	surface_t						hdrColor, hdrResolved;	// R13: none until EnsureHdr
	surface_t						hdrOther;				// none until OtherHdr
	std::array<surface_t, GBUFFER_TARGETS>	gbuffer;		// R14: none until EnsureGBuffer
	std::array<surface_t, GBUFFER_TARGETS>	gbufferSample0;	// COPIED only
	surface_t						depthSample0;			// MSAA only, D24S8
	std::array<d3d12Descriptor_t, GBUFFER_TARGETS>	gbufferCopySrv;	// COPIED: the UNORM views of the sRGB targets
	bool							forceCopies = false;
	surface_t						lights;					// R16: none until EnsureLights
	d3d12Descriptor_t				rtvUnorm, rtvSrgb, rtvHdr, rtvHdrOther, rtvLights, dsv, dsvSample0;	// stable: Create rewrites the views, the SRVs are new
	std::array<d3d12Descriptor_t, GBUFFER_TARGETS>	rtvGBuffer;
	int								width = 0;
	int								height = 0;
	UINT							samples = 1;
};

// Flip-model swap chain on the engine's window: 3 buffers, the frames in flight as its latency, tearing only at interval
// 0, no Alt+Enter.
class idD3D12SwapChain {
public:
	static constexpr UINT			BUFFERS = 3;
	static constexpr DXGI_FORMAT	FORMAT = DXGI_FORMAT_R8G8B8A8_UNORM;

	struct backBuffer_t {
		idComPtr<ID3D12Resource>	resource;
		d3d12ResourceState_t		state;			// COMMON is PRESENT
		d3d12Descriptor_t			rtv;
	};

	[[nodiscard]] static std::expected<idD3D12SwapChain, idStr>	Create( const idD3D12Device & owner, idD3D12Queue & queue,
										idD3D12DescriptorPool & rtvs, HWND window, int clientWidth, int clientHeight, UINT latencyFrames );
	[[nodiscard]] presentResult_t	Present( presentMode_t mode );		// OCCLUDED → OK; removed, reset, hung → DEVICE_LOST
	void							WaitForLatency();					// the waitable object, at most 1 s
	void							SetLatency( UINT frames );			// SetMaximumFrameLatency when it changes
	void							Resize( int newWidth, int newHeight );	// GPU idle; ResizeBuffers with the creation flags
	[[nodiscard]] backBuffer_t &	Current();
	[[nodiscard]] int				Width() const { return width; }
	[[nodiscard]] int				Height() const { return height; }

private:
									idD3D12SwapChain() = default;
	void							AcquireBuffers();

	const idD3D12Device *			device = nullptr;	// pointers: the object is moved once, out of Create
	idD3D12DescriptorPool *			rtvPool = nullptr;
	idComPtr<IDXGISwapChain3>		swapChain;
	std::array<backBuffer_t, BUFFERS>	buffers;
	idD3D12Event					latency;
	UINT							flags = 0;		// the same in CreateSwapChainForHwnd and ResizeBuffers
	UINT							maxLatency = 1;
	int								width = 0;
	int								height = 0;
};

// A copy into a readback buffer with 256-byte rows, WaitIdle, RGBA → tight RGB, rows in memory order (GL's bottom-up).
class idD3D12Readback {
public:
									idD3D12Readback( const idD3D12Device & device, idD3D12Submitter & submitter, idD3D12Barriers & barriers,
										idD3D12Graveyard & graveyard );
	// x, y in GL's output coordinates. flipRows: the source is a back buffer, whose row 0 is the top of the screen.
	void							Read( ID3D12Resource & source, d3d12ResourceState_t & state, int x, int y, int width, int height,
										byte * rgb, bool flipRows );

private:
	const idD3D12Device &			device;
	idD3D12Submitter &				submitter;
	idD3D12Barriers &				barriers;
	idD3D12Graveyard &				graveyard;
	idComPtr<ID3D12Resource>		buffer;			// grows; the old one is buried
	uint64							size = 0;
};
