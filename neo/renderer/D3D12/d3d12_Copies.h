// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include "d3d12_InternalPasses.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_Textures.h"

/*
	glCopyTexImage2D from the scene into a texture, for heat haze, glass, mirrors and remote views
	(RB_CopyRender), motion blur and resolution scaling. Rows keep GL order on both sides: scene row
	y + r becomes texture row r, so the box (x, y, width, height) of shared code is used as it is.

	  colour   the box through CopyTextureRegion into an R8G8B8A8_UNORM texture, or from the HDR scene into
	           an RGBA16F one. While the HDR scene holds the gamma composite, a pass decodes the box into
	           the RGBA16F texture (internal/sceneCopy.hlsl), so that a float copy is linear
	  depth    the depth-copy pass into an R32_FLOAT texture: a depth-stencil resource is copied whole
	           or not at all, and GL's copy keeps the 24-bit depth as a value

	The pass is ended first (R10). The target gets the size of the box (idD3D12TextureStore::PrepareCopyTarget),
	and texels whose pixel lies outside the scene are undefined, as in GL.
*/
class idD3D12ScreenCopies {
public:
	struct stats_t {
		int color = 0;
		int depth = 0;
	};

	idD3D12ScreenCopies( idD3D12Submitter & submitter, idD3D12Barriers & barriers, idD3D12SceneTarget & scene,
		idD3D12TextureStore & textures, idD3D12InternalPasses & passes, idD3D12DescriptorPool & rtvPool );
	// Leaves the scene colour in COPY_SOURCE and the target in COPY_DEST. hdr: the HDR
	// scene into a float surface (R13); gamma: its gamma composite's rectangle, decoded by an internal pass (the
	// caller invalidates the recorder), which leaves the scene in PIXEL_SHADER_RESOURCE and the target in RENDER_TARGET.
	void Color( textureHandle_t texture, int x, int y, int width, int height, bool hdr = false,
		std::optional<D3D12_RECT> gamma = std::nullopt );
	// An internal pass: the caller invalidates the recorder. Leaves the scene depth in DEPTH_READ | PIXEL_SHADER_RESOURCE.
	void Depth( textureHandle_t texture, int x, int y, int width, int height );
	[[nodiscard]] stats_t TakeStats(); // the frame's, and zero again
	// The frame's graph: each copy is a pass of it. Without one (a test) it goes into the list.
	void SetGraph( idD3D12RenderGraph * frameGraph, idD3D12DebugGroups * passGroups ) {
		graph = frameGraph;
		groups = passGroups;
	}

private:
	[[nodiscard]] d3d12GraphResource_t Import( const char * name, idD3D12SceneTarget::surface_t & surface );
	[[nodiscard]] d3d12GraphResource_t Import( d3d12TextureSurface_t & target ) { return graph->Import( "copy target", { target.resource.Get(), &target.state } ); }

	idD3D12Submitter & submitter;
	idD3D12Barriers & barriers;
	idD3D12SceneTarget & scene;
	idD3D12TextureStore & textures;
	idD3D12InternalPasses & passes;
	idD3D12DescriptorPool & rtvPool;
	idD3D12RenderGraph * graph = nullptr;
	idD3D12DebugGroups * groups = nullptr;
	stats_t stats;
};
