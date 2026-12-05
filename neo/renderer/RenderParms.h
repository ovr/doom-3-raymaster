/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company. 
Copyright (C) 2026 Dmitry Patsura

This file is part of the Doom 3 BFG Edition GPL Source Code ("Doom 3 BFG Edition Source Code").  

Doom 3 BFG Edition Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 BFG Edition Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 BFG Edition Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 BFG Edition Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 BFG Edition Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/
#ifndef __RENDERPARMS_H__
#define __RENDERPARMS_H__

/*
===============================================================================

	What the render programs read: the vertex attribute indexes of the PC layout and the render
	parms, the vec4 constants every stage picks from by name (R_RenderParmName: "rpColor").
	Base types only, so a test includes it without the renderer.

===============================================================================
*/

// the attribute index a VS_IN semantic binds to (R_VertexInputs, vertexLayouts)
constexpr int PC_ATTRIB_INDEX_VERTEX	= 0;
constexpr int PC_ATTRIB_INDEX_NORMAL	= 2;
constexpr int PC_ATTRIB_INDEX_COLOR		= 3;
constexpr int PC_ATTRIB_INDEX_COLOR2	= 4;
constexpr int PC_ATTRIB_INDEX_ST		= 8;
constexpr int PC_ATTRIB_INDEX_TANGENT	= 9;
constexpr int PC_ATTRIB_INDEX_PREV		= 10;	// R26: a skinned vertex's position under the previous joints

// This enum list corresponds to the global constant register indecies as defined in global.inc for all
// shaders.  We used a shared pool to keeps things simple.  If something changes here then it also
// needs to change in global.inc and vice versa
enum renderParm_t {
	// For backwards compatibility, do not change the order of the first 17 items
	RENDERPARM_SCREENCORRECTIONFACTOR = 0,
	RENDERPARM_WINDOWCOORD,
	RENDERPARM_DIFFUSEMODIFIER,
	RENDERPARM_SPECULARMODIFIER,

	RENDERPARM_LOCALLIGHTORIGIN,
	RENDERPARM_LOCALVIEWORIGIN,

	RENDERPARM_LIGHTPROJECTION_S,
	RENDERPARM_LIGHTPROJECTION_T,
	RENDERPARM_LIGHTPROJECTION_Q,
	RENDERPARM_LIGHTFALLOFF_S,

	RENDERPARM_BUMPMATRIX_S,
	RENDERPARM_BUMPMATRIX_T,

	RENDERPARM_DIFFUSEMATRIX_S,
	RENDERPARM_DIFFUSEMATRIX_T,

	RENDERPARM_SPECULARMATRIX_S,
	RENDERPARM_SPECULARMATRIX_T,

	RENDERPARM_VERTEXCOLOR_MODULATE,
	RENDERPARM_VERTEXCOLOR_ADD,

	// The following are new and can be in any order

	RENDERPARM_COLOR,
	RENDERPARM_VIEWORIGIN,
	RENDERPARM_GLOBALEYEPOS,

	RENDERPARM_MVPMATRIX_X,
	RENDERPARM_MVPMATRIX_Y,
	RENDERPARM_MVPMATRIX_Z,
	RENDERPARM_MVPMATRIX_W,

	RENDERPARM_MODELMATRIX_X,
	RENDERPARM_MODELMATRIX_Y,
	RENDERPARM_MODELMATRIX_Z,
	RENDERPARM_MODELMATRIX_W,

	RENDERPARM_PROJMATRIX_X,
	RENDERPARM_PROJMATRIX_Y,
	RENDERPARM_PROJMATRIX_Z,
	RENDERPARM_PROJMATRIX_W,

	RENDERPARM_MODELVIEWMATRIX_X,
	RENDERPARM_MODELVIEWMATRIX_Y,
	RENDERPARM_MODELVIEWMATRIX_Z,
	RENDERPARM_MODELVIEWMATRIX_W,

	RENDERPARM_TEXTUREMATRIX_S,
	RENDERPARM_TEXTUREMATRIX_T,

	RENDERPARM_TEXGEN_0_S,
	RENDERPARM_TEXGEN_0_T,
	RENDERPARM_TEXGEN_0_Q,
	RENDERPARM_TEXGEN_0_ENABLED,

	RENDERPARM_TEXGEN_1_S,
	RENDERPARM_TEXGEN_1_T,
	RENDERPARM_TEXGEN_1_Q,
	RENDERPARM_TEXGEN_1_ENABLED,

	RENDERPARM_WOBBLESKY_X,
	RENDERPARM_WOBBLESKY_Y,
	RENDERPARM_WOBBLESKY_Z,

	RENDERPARM_OVERBRIGHT,
	RENDERPARM_ALPHA_TEST,

	// the G-buffer (R14): the previous frame's MVP, the viewport and the gloss
	RENDERPARM_PREVMVPMATRIX_X,
	RENDERPARM_PREVMVPMATRIX_Y,
	RENDERPARM_PREVMVPMATRIX_Z,
	RENDERPARM_PREVMVPMATRIX_W,
	RENDERPARM_GBUFFER,

	// the traced interactions: the light's world origin and its emitter's radius; x the mask of the casters
	// (gpuSceneInstance_t::MASK_*), y the index of the noise
	RENDERPARM_RT_LIGHT,
	RENDERPARM_RT_SHADOW,

	// a material's own maps (include/pbr.hlsli): x which it has, y the depth of the parallax
	RENDERPARM_PBR,

	// the output past UI white, in linear multiples of it: x the peak, y the scene's white, z 10000 nits; 1 in SDR
	RENDERPARM_OUTPUT,

	// a draw from the GPU scene's tables (R21): x the bias of every mip level, y 1 when height maps shift the textures
	RENDERPARM_SCENEDRAW,
	RENDERPARM_SOFTPARTICLE,		// 1 / fade depth, GLS_SoftParticleMode or -1, the viewport's origin
	RENDERPARM_PARTICLE,			// x 1: the material's heat ramp, y its boost, z 1 / near fade distance, w that fade's mode
	RENDERPARM_PARTICLE_GRID,		// the size of a flipbook cell in texture coordinates
	RENDERPARM_LAVA,				// the flow's cycle count (wrapped), its reach in texture repeats, the boost, 1: a ramp
	RENDERPARM_LAVA_DRIFT,			// xy the drift of the crust field, z the pulse's time (all wrapped to 0..1)
	// a particleLit material: four point lights in the surface's space, xyz the origin and w 1 / radius, then
	// their colours; the first colour's w is the material's ambient
	RENDERPARM_PARTICLE_LIGHT_ORIGIN_0,
	RENDERPARM_PARTICLE_LIGHT_ORIGIN_1,
	RENDERPARM_PARTICLE_LIGHT_ORIGIN_2,
	RENDERPARM_PARTICLE_LIGHT_ORIGIN_3,
	RENDERPARM_PARTICLE_LIGHT_COLOR_0,
	RENDERPARM_PARTICLE_LIGHT_COLOR_1,
	RENDERPARM_PARTICLE_LIGHT_COLOR_2,
	RENDERPARM_PARTICLE_LIGHT_COLOR_3,

	RENDERPARM_TOTAL,
	RENDERPARM_USER = 128,
};

// rpUser0 .. rpUser7 follow RENDERPARM_USER: the parms a material's own program reads
constexpr int NUM_USER_RENDERPARMS = 8;

#endif // !__RENDERPARMS_H__
