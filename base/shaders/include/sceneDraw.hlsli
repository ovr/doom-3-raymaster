// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	A program that draws from the GPU scene's tables (R21 of RenderBackend.h): the draw sends three records in b3,
	and the stages read the view entity and the material by them, with no parm and no texture slot of the draw.

	  sceneRecord0   the view entity: gpuSceneSpace_t of the table sceneSpaces
	  sceneRecord1   low SCENE_MATERIAL_BITS the material: gpuSceneMaterial_t of the table sceneMaterials;
	                 above them the row of the previous frame's joints, 0 when the model has none
	  sceneRecord2   what the G-buffer's id gets (include/gbuffer.hlsli): the geometry record + 1 and its flags

	The matrices of a view entity are the ones the other programs of the view get as parms, to the bit: the same
	math in the same order gives the clip position a depth-equal pass lands on.
*/

static const uint SCENE_SPACE_BYTES = 176;
static const uint SCENE_SPACE_WEAPON = 1u << 0;

static const uint SCENE_MATERIAL_BYTES = 336;
static const uint SCENE_MATERIAL_BITS = 20;

// gpuSceneMaterial_t::MAT_*
static const uint SCENE_MAT_ROUGHNESS = 1u << 0;
static const uint SCENE_MAT_METALNESS = 1u << 1;
static const uint SCENE_MAT_OCCLUSION = 1u << 2;
static const uint SCENE_MAT_HEIGHT = 1u << 3;
static const uint SCENE_MAT_TWO_SIDED = 1u << 5;
static const uint SCENE_MAT_ALPHA_TEST = 1u << 7;

// the bytes of gpuSceneMaterial_t's members; a texture's matrix is two rows
static const uint SCENE_MAT_TEXTURES = 16;
static const uint SCENE_MAT_SAMPLERS = 64;
static const uint SCENE_MAT_COLORS = 112;
static const uint SCENE_MAT_MATRICES = 160;
static const uint SCENE_MAT_ALPHA = 320;

// gpuSceneTexture_t, then the material's own maps
static const uint SCENE_TEX_DIFFUSE = 0;
static const uint SCENE_TEX_BUMP = 1;
static const uint SCENE_TEX_SPECULAR = 2;
static const uint SCENE_TEX_ALPHA = 4;
static const uint SCENE_TEX_ROUGHNESS = 5;
static const uint SCENE_TEX_METALNESS = 6;
static const uint SCENE_TEX_OCCLUSION = 7;
static const uint SCENE_TEX_HEIGHT = 8;

struct SceneSpace {
	float4 mvp[4];
	float4 model[3];
	float4 prevMvpX;
	float4 prevMvpY;
	float4 prevMvpW;
};

SceneSpace SceneLoadSpace() {
	const ByteAddressBuffer spaces = ResourceDescriptorHeap[sceneSpaces];
	const uint at = sceneRecord0 * SCENE_SPACE_BYTES;
	SceneSpace space;
	space.mvp[0] = asfloat( spaces.Load4( at ) );
	space.mvp[1] = asfloat( spaces.Load4( at + 16 ) );
	space.mvp[2] = asfloat( spaces.Load4( at + 32 ) );
	space.mvp[3] = asfloat( spaces.Load4( at + 48 ) );
	space.model[0] = asfloat( spaces.Load4( at + 64 ) );
	space.model[1] = asfloat( spaces.Load4( at + 80 ) );
	space.model[2] = asfloat( spaces.Load4( at + 96 ) );
	space.prevMvpX = asfloat( spaces.Load4( at + 112 ) );
	space.prevMvpY = asfloat( spaces.Load4( at + 128 ) );
	space.prevMvpW = asfloat( spaces.Load4( at + 144 ) );
	return space;
}

uint SceneSpaceFlags() {
	const ByteAddressBuffer spaces = ResourceDescriptorHeap[sceneSpaces];
	return spaces.Load( sceneRecord0 * SCENE_SPACE_BYTES + 160 );
}

// The byte the draw's material record begins at.
uint SceneMaterial() {
	return ( sceneRecord1 & ( ( 1u << SCENE_MATERIAL_BITS ) - 1 ) ) * SCENE_MATERIAL_BYTES;
}

uint SceneJointRow() {
	return sceneRecord1 >> SCENE_MATERIAL_BITS;
}

// The S and T rows of a texture's stage matrix.
void SceneTextureMatrix( uint material, uint texture, out float4 s, out float4 t ) {
	const ByteAddressBuffer materials = ResourceDescriptorHeap[sceneMaterials];
	s = asfloat( materials.Load4( material + SCENE_MAT_MATRICES + texture * 32 ) );
	t = asfloat( materials.Load4( material + SCENE_MAT_MATRICES + texture * 32 + 16 ) );
}

Texture2D SceneTexture( uint material, uint texture ) {
	const ByteAddressBuffer materials = ResourceDescriptorHeap[sceneMaterials];
	return ResourceDescriptorHeap[materials.Load( material + SCENE_MAT_TEXTURES + texture * 4 )];
}

SamplerState SceneSampler( uint material, uint texture ) {
	const ByteAddressBuffer materials = ResourceDescriptorHeap[sceneMaterials];
	return SamplerDescriptorHeap[materials.Load( material + SCENE_MAT_SAMPLERS + texture * 4 )];
}
