// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	R24: a fog light, or a stage of a blend light, over the depth of the HDR scene in its gamma phase:

	  screen fog  RASTER  internal/screenFog.hlsl over the light's scissor, blended into the scene as screenFog_t
	                      asks; a pixel outside the light's volume, or whose G-buffer id does not take it, is discarded

	The maps are the texture store's, each read through its own sampler as the light's draws read it.
*/

#include "../RenderBackend.h"
#include "d3d12_RenderGraph.h"

class idD3D12InternalPasses;
class idD3D12SceneTarget;
class idD3D12TextureStore;

class idD3D12ScreenFog {
public:
	idD3D12ScreenFog( const idD3D12Device & device, idD3D12InternalPasses & passes, idD3D12TextureStore & textures );
	idD3D12ScreenFog( const idD3D12ScreenFog & ) = delete;
	idD3D12ScreenFog & operator=( const idD3D12ScreenFog & ) = delete;

	// fog over fog.rect of the scene, executed; preExposure 1 for a factor. False: nothing was drawn (no G-buffer,
	// an empty rect, a map not loaded, a lost device).
	[[nodiscard]] bool Draw( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const screenFog_t & fog, const rtView_t & view,
		const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups );

private:
	const idD3D12Device & device;
	idD3D12InternalPasses & passes;
	idD3D12TextureStore & textures;
	std::array<idComPtr<ID3D12PipelineState>, 3> pipelines; // by screenFog_t::blend_t, on first use
};
