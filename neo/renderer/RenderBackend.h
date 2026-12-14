/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.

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

#ifndef __RENDERBACKEND_H__
#define __RENDERBACKEND_H__

/*
===============================================================================

	idRenderBackend: the graphics-API-neutral interface of the renderer.

	All shared render code talks to one object, renderBackend: the Direct3D 12 backend of
	renderer/D3D12/, created in R_InitBackend. The API stays behind this interface, so shared
	code has no #ifdef and no API name.

	  game, front end (game thread)            frame back end (main thread)
	  -----------------------------            ----------------------------------------------
	  idRenderSystemLocal, idRenderWorld       command loop, stereo compositor
	  idVertexCache (writes into the mapped    tr_backend_draw.cpp          the passes
	   set of the frame)                       tr_backend_rendertools.cpp   debug tools
	  idImage, idRenderProgManager, idMaterial RenderLog.cpp                r_pix
	        |  handles                                |  State / Cull / BindTexture / BindProgram / DrawIndexed
	        v                                         v
	  +-----------------------------------------------------------------------------------+
	  | idRenderBackend  (RenderBackend.h, RenderBackend.cpp)                             |
	  |   renderLatch_t + inline wrappers (shared, no API)  ->  API_Clear, API_DrawIndexed |
	  +-----------------------------------------+-----------------------------------------+
	                                            v
	                               renderer/D3D12/  ->  the window (HWND) of the platform layer

	A draw is the latch (the GLS_* state vector, face culling, the program, the textures per slot)
	plus a drawCall_t and one virtual call, DrawIndexed. The latch lives in the base class: it is
	the record of what shared code asked for. The inline wrappers only update it; the backend
	builds a pipelineKey_t from it in API_DrawIndexed and looks a pipeline up only when the key
	differs from the last one.

	Two rules of id's OpenGL renderer change pixels, so they are part of this contract, of the latch
	and of pipelineKey_t: after a TWO_SIDED Cull face culling stays off until a one-sided Cull right
	after a TWO_SIDED one (renderLatch_t::cullEnabled; the CULL_UNSET of SetViewMirror does not turn
	it on), and the depth test is strict LESS after SetDefaultState until a State changes the depth
	function (renderLatch_t::depthFuncStrict).

	Diagnostics every backend has, in the shared wrappers and the frame loop: r_debugMaxDraws N
	drops the draws of a frame after the first N, r_hashDrawStream 1 prints a hash of every frame's
	draws without handles and buffer offsets (two runs of a visual demo print the same hashes),
	r_testClearPattern 1 ends every frame with a fixed pattern of clears (tools/vdemo/check-pattern.py).

	Where the API lives. Only renderer/D3D12/ (and its tests, neo/tests/d3d12_*) includes the
	Direct3D 12, DXGI and DXC headers, and nothing includes OpenGL's. The precompiled header includes
	neither, so an API type or call in shared code does not compile. The backend loads Windows' DLLs
	from System32 in its Init. The script tools/check-render-api-leaks.ps1 finds the rest (gl*
	functions that windows.h declares, API includes, code no config builds) and fails when it finds
	a name:

	  ctest --test-dir build/vs2022-x64 -C Release -R renderApiLeaks

	Shared code keeps the engine's own names: the GLS_* state bits (RenderState.h), screenConfig
	(the window and the screen), renderProgManager, RB_* for the passes.

	The window is made by sys/sys_window.h before Init and arrives as renderBackendInit_t::nativeWindow
	(an HWND). The visual demos (tools/vdemo) are the check of the frames, against the stored frames
	of id's OpenGL renderer and the backend's own earlier ones.

	The rules of the contract:

	R1	Every method is called on the owner thread (IsOwnerThread). The exception: memory returned
		by MapBuffer may be written by any thread until UnmapBuffer.
	R2	Draws, clears, copies and latch changes are legal between BeginFrame and EndFrame. Creating,
		uploading, changing the sampler of and destroying resources is legal at any time. Nothing
		is bound or drawn between frames.
	R3	Destroy* makes the handle invalid at once and takes it out of the latch; the memory and the
		API's descriptor slots are released after the next Present.
	R4	Uploads and sampler changes inside a frame are ordered: draws issued before see the old
		contents, draws issued after see the new. A backend may run an upload to a texture not yet
		drawn with in this frame before all draws of the frame. An upload to a texture already
		drawn with in this frame is legal but breaks the pass of a pipeline backend.
	R5	A copy (CopyOutputToTexture, CopyDepthToTexture) changes the size and the contents of the
		texture for the draws after it; the handle stays. Recreating a resource inside a backend
		never changes what already issued draws sample.
	R6	MapBuffer of a FRAME buffer returns memory no unfinished draw reads; the pointer is stable
		until UnmapBuffer, which comes before the first draw that reads the buffer. A STATIC buffer
		needs the exact dirty range.
	R7	drawCall_t and its parms are read during the call only. reuseParms is the promise of shared
		code that the program and the parm values are those of the previous DrawIndexed.
	R8	Present blocks until the GPU has finished the frame before the one it shows, which may stay in
		flight (the vertex cache keeps three sets). ReadOutputPixels is legal after EndFrame and before
		Present and reads the frame just drawn.
	R9	One device per run: a mode switch or vid_restart calls ResizeOutput, and the device stays until
		Shutdown.
	R10	A pipeline backend opens its pass at BeginScenePass (R29), or at the first draw or clear outside
		one after BeginFrame or after a copy, and closes it at EndScenePass, a copy and in EndFrame.
		SetDefaultState does not close the pass.
	R11	A slot the program samples and shared code did not bind reads as opaque black, from a 2D
		or a cube texture as programInfo_t::cubeMask says.
	R12	A stage the game data lacks still gets a handle, and CreateProgram with it raises idLib::Error
		with the text of id's failed GLSL link (the visual demos retry a load on it), which ends the
		map load. A stage that fails to compile is NONE. A draw with program NONE is illegal: Debug
		asserts, the backend skips it.
	R13	With caps.hdrScene, the draws, clears and copies between BeginHdrScene and ResolveHdrScene go to a
		linear float scene: in the render programs an 8-bit colour texture and the colour parms decode
		from sRGB, the output is pre-exposed, a copy is float. Shared code decodes the colour parms it
		sets (backEnd.hdrPhase). ResolveHdrScene tonemaps the scene into the output's rectangle, and the
		draws after it go to the output as without HDR; EndHdrScene ends a phase no resolve ended.
		SetHdrSceneGamma( true ) turns a view's rectangle of the scene into its sRGB encoding, and the
		draws until SetHdrSceneGamma( false ) blend there in gamma without decoding (backEnd.hdrGamma);
		a copy meanwhile is the decoded scene, linear as any, and a ResolveHdrScene of a scene still in
		gamma decodes it first.
		A resolve moves the eye adaptation by its step; LastHdrExposure is what a resolve the CPU has
		read back chose (a frame or more late). With settings.Taa() it anti-aliases first: shared code
		drew the view with the jitter of rtView_t::jitter (R14), and the resolve blends the scene into
		its eye's TAA history (R18), found through the G-buffer's motion where rtView_t::gbuffer says
		it holds the frame, else through the camera; the tonemap reads that blend, sharpened by
		settings.taaSharpness (0 none) inside each pixel's range of itself and its four neighbours. The
		history keeps the blend unsharpened.
		TAAU: given an output rectangle larger than the viewport, TAA reconstructs the view at the output's
		size from its jittered samples (the jitter stays in the viewport's pixels), keeps the history at that
		size, and the rest of the resolve works there: the tonemapped frame fills the output's rectangle, and
		ResolveHdrScene says so, so shared code does not stretch it. Shared code asks for it where a main view
		under TAA is drawn smaller than the rectangle it would be stretched to (the resolution scale), with
		no debug view drawn over it, and draws the view with TextureLodBias of the scale. The history then
		keeps its accumulated sample weight: a frame counts as much as its samples cover the pixel, against
		the weight so far (held to what the current frame's weight implies), so a pixel every frame covers
		whole blends at that weight and a sample that rarely lands on a thin feature counts in full; a still
		thin feature that a frame's samples missed keeps its history for a few frames. A native view blends
		as before.
		FSR (settings.Fsr(), caps.fsr): AMD FSR in TAA's place under the same contract (jitter, LOD bias,
		output rectangle, no stretch), with a history of its own per eye; shared code draws the view at the
		preset's R_FsrRenderSize with the jitter R_FsrJitter, and the sharpen is settings.fsrSharpness. A
		resolve that cannot run FSR (its context fails) leaves the view unfiltered in the viewport, and
		caps.fsr is false from the next Present until a resize or a level load lets FSR be asked again.
		BeginTaaResponsive, in the scene after its lights, clears the responsive mask inside the viewport and
		keeps the scene as it is; until the resolve the draws whose state has GLS_TAA_RESPONSIVE and no stencil
		test of their own set it where they pass the depth test; elsewhere the bit changes nothing. Where the
		mask is set, a resolve with settings.taaResponsive above 0 takes up to that much of the frame, within a
		box up to half as wide, as much as the pixel changed from the kept scene (all of it when a gamma switch
		after BeginTaaResponsive overwrote what was kept); under FSR its reactive mask is that change times
		settings.fsrReactive.
	R14	In the HDR scene's linear phase: BeginGBuffer clears the viewport's rectangle of the
		thin G-buffer (all zero) and sends the draws until EndGBuffer into its five targets with the scene's
		depth, and into the scene as a sixth, which alone obeys the colour masks and the blend of the state
		(a draw that only fills the G-buffer masks it off): GB0 the octahedral world normal, GB1 F0 (sRGB) and roughness, GB2 the
		motion in pixels of the scene since the previous frame (rows count up from the bottom, as GL's),
		GB3 the albedo (sRGB) and in alpha what was drawn: 0 nothing, 1 a surface, 0.5 the weapon; GB4 the
		id (R32_UINT): the surface's geometry record of the GPU scene + 1 in the low 24 bits (0: the tables do
		not hold it), bit 24 the scene is not reflected in it (the weapon, a GUI, a mirror: F0 is still its
		own, the roughness that of F0 0 or its map's), bit 25 its lights cannot be told from the G-buffer (include/gbuffer.hlsli).
		Under TAA or FSR every clip matrix of the HDR main view has the frame's jitter (RB_SetMVP): the depth
		and the targets have it, GB2 has none (its previous matrix has the same jitter), so a still
		surface under a still camera still has no motion to the bit.
		Only the gbuffer programs draw there (R21's too), and nothing clears. The G-buffer has the scene's size and holds
		until the next BeginGBuffer; DrawGBufferDebug shows one target in the output.
	R15	With caps.rayTracing, in a frame: UpdateGpuScene writes the frame's geometry and material records
		(GpuScene.h) into the backend's persistent copy of the scene and takes its instances for the frame,
		into a table of their own too. It applies a full update,
		or one whose writes follow the update it applied last (same scene, base that sequence), and the same one
		again as a no-op; otherwise, after a texture a held record views was destroyed, or on a lost device it
		returns false, keeps nothing the passes may trace this frame, and shared code sends a full update next.
		An applied update whose frame traces builds the acceleration structures of its instances with a mask
		and fills stats (one that does not trace builds none, and nothing may be traced): a full update
		those of all of them, so that its frame traces every caster; a delta may leave out an instance whose
		BLAS waits for a later frame; the no-op builds nothing. A triangle's front face is the side
		Doom 3 draws (clockwise in GL's window); the geometries of an instance are all two-sided (no ray culls
		a face of it) or all one-sided, all local (MF_NOSELFSHADOW) or none, and all drawn or none: its mask
		says which rays meet it (gpuSceneInstance_t::MASK_*; without MASK_VISIBLE only shadow rays: a hull
		that draws nothing, a body its own view leaves out). After the resolve, DrawRayTracingDebug traces a ray per pixel of the
		main view against what the last applied update built and draws what it hits over the output, and
		nothing while the scene is refused.
	R16	In the HDR scene's linear phase: BeginTracedLights clears a rectangle of the light target (a second
		float surface of the scene's size) to zero and sends the draws until EndTracedLights
		to both: a program's first colour output to the scene, its second to the light target, each through
		the draw's one blend; where it keeps the destination's alpha (ONE), the light target's alpha adds.
		Only programs with both outputs draw there, and nothing clears. The light target holds until the
		next BeginTracedLights. ResolveTracedShadows, after the bracket: per pixel of the viewport and
		channel, the light target over the scene (0 where the scene is black) is the part
		the shadows take, and the scene is multiplied by what is left, filtered (R18) when
		settings.Penumbrae() (NRD) or averaged with settings.reference; settings.show puts that in its
		place. With settings.Penumbrae() the light target's alpha holds, summed over the lights a caster shadows, the luminance each takes times the
		width of its penumbra there in world units (the nearest caster's) times PENUMBRA_SCALE; else 0.
	R17	A program whose table row traces (renderProgDef_t::traces) reads, in its pixel stage, what the last
		applied UpdateGpuScene built, and a noise texture. While nothing may be traced (no update yet, a
		refused one, a lost device) the draw still runs and is told so: it sends nothing to the light target.
		No shadow is drawn but these: the main view's (the one view of a frame left unmarked,
		viewDef_t::notMainView) are traced, and a frame that then cannot trace has none of its own
		(rtView_t::held, R18) and says so. Shared code sends the main view's update before the frame's
		first view; its subviews and the views drawn for it (a mirror, a camera, the portal sky) draw their
		lights' interactions with interaction_rt_hard: one ray toward the light's centre, the pixel
		shadowed in place, without the light target (rtShadowSettings_t::hard). So do the translucent
		interactions of the main view, after the resolve: they leave no depth to filter by. What only such a view
		gathered joins the update under the aux masks (gpuSceneInstance_t::MASK_AUX_SHADOW).
	R18	A ray traced pass may keep a history per eye for the next frame: that of its filter, NVIDIA NRD
		(rtDenoiser_t::NRD, with caps.nrd), or with settings.reference the plain mean of its rays while the
		eye stands still (it starts again when the eye moves). It reads only what the frame before of the
		same rtView_t::epoch stored (sequence - 1): shared code starts an epoch for a new view, viewport
		size, a frame without the view, a time that went back or a cut (renderView_t::viewCut), and the
		backend drops everything at ResizeOutput and EndLevelLoad.
		With rtView_t::store false (a screenshot) the pass reads the history
		and leaves it as it is: the frame after is the one without the screenshot. TAA's history goes by
		rtView_t::taaEpoch, by the same rule but for the size before the resolution scale (a new scale
		keeps it and resamples it; under TAAU it holds the output's size, which the scale does not move)
		and the same render world; its sequence picks the jitter. FSR's history starts again at a new
		taaEpoch, viewport or output size. NRD finds what it reads
		through the G-buffer's motion, so it needs the G-buffer of its frame. With rtView_t::held the frame
		traced nothing: a pass takes what its history holds and counts no frame; without one the shadows'
		resolve lights the pixel whole and the other passes add nothing. Without a filter
		(rtDenoiser_t::NONE) every frame's rays go as they are.
	R19	TraceRayTracedIndirect after the G-buffer of the frame, before the lights, and DrawRayTracedIndirect
		with the same viewport in the linear phase after the lights (the trace's rays and filter read nothing
		the lights write, so they may overlap them; without a trace the draw adds nothing): a ray per
		texel of a grid of settings.stride pixels of the main view gathers the light of one bounce (the hit lit
		by one light of the update's, picked by what it adds, with a shadow ray also for a light that casts no
		shadow, only not for an ambient one, plus what the hit emits), kept as its amount and
		direction, filtered (R18) over the frames and the neighbours of the same surface. Every pixel
		takes it by its own normal, times its albedo, added to the scene (settings.alone: as a white surface
		takes it, in the scene's place). While the scene is refused the frame takes what the history holds,
		and nothing where it holds nothing. Shared code dims the lights that stand in for bounced light
		(R_FillLight) by rayTracingSettings_t::fillLightScale, in the main view's interactions and for the rays.
		Through NRD (settings.denoiser) the grid is REBLUR_DIFFUSE_SH's; without a filter every frame's rays.
	R20	TraceRayTracedReflections and DrawRayTracedReflections, as R19's: a ray per
		pixel of the main view whose G-buffer reflects (F0 above 0, roughness below settings.maxRoughness).
		Smoother than settings.mirrorRoughness, or without settings.glossy, the pixel is a mirror: the ray
		leaves about its normal and the hit is lit by the first settings.maxLights lights of the update's
		that reach it, each with a shadow ray toward its centre; the same every frame, kept nowhere. A
		rougher pixel's ray leaves about a normal of its GGX lobe, its hit lit as R19's and with its
		highlight, filtered (R18) through NRD's REBLUR (settings.denoiser). What the rays met, times the
		surface's Fresnel and settings.scale, is added to the scene (settings.alone: in the scene's place).
		While the scene is refused a glossy pixel takes what NRD holds, a mirror and a pixel without a
		history nothing; with settings.reference every pixel keeps its mean.
	R21	A program whose stages read the scene members of b3 (include/sceneDraw.hlsli) draws from the GPU
		scene's tables: SetGpuSceneSpaces, after an applied UpdateGpuScene of the view, writes the view
		entities its draws name (gpuSceneSpace_t, whole, every time), and a draw of such a program sends
		drawCall_t::sceneRecord: the view entity, the material record of that update, and R14's id of the
		surface. The stages take the matrices, the textures and their samplers from the records; the
		draw's parms are the pass's only (reuseParms from the second on), its geometry the draw's as ever. Such a draw between BeginGBuffer and EndGBuffer only; while SetGpuSceneSpaces has
		not returned true since the last UpdateGpuScene it is skipped, so shared code sends none.
	R22	BuildLightClusters, after an applied UpdateGpuScene of the view, sorts the lights of the scene's
		table into the clusters of viewport (lightClusterGrid_t): a light is in every cluster its bounds
		meet, and may be in one they do not. The clusters stand until the next BuildLightClusters or
		UpdateGpuScene; DrawLightClusterDebug shows their counts in the output.
	R23	DrawScreenLights, between BeginTracedLights and EndTracedLights of a frame whose G-buffer is filled
		and whose scene traces: builds R22's clusters of viewport and adds, to every pixel whose id (R14)
		names a record without bits 24 and 25, the lights of the table that cast shadows, are not
		ambient and have no spectrum, as the traced interactions would (R17): whole into the scene,
		what a caster takes into the light target. Shared code then draws those lights' interactions
		for the other surfaces only. A table without lights adds nothing, and every interaction draws.
	R24	DrawScreenFog, in the gamma phase of a frame whose G-buffer is filled: a fog light, or a stage
		of a blend light, over the depth of rect, for every pixel whose id (R14) names a record without
		bit 26 and whose point lies in the light's volume (screenFog_t) give or take a world unit, as
		fog or blendlight would draw it there, with the blend asked. Shared code then draws that light
		for the other surfaces only; the fog volume's back faces stay its draw.
	R25	BeginSceneDraws, between BeginGBuffer and EndGBuffer of a view whose SetGpuSceneSpaces returned
		true: the view's R21 draws as commands (sceneDraw_t), all from one vertex and one index buffer and
		none of R26's vertices, which the GPU culls to the view's frustum by their bounds. DrawSceneDraws then draws a run of them
		with the latched state and program and dc's parms, as that many DrawIndexed would in their order.
		The commands stand until EndGBuffer.
	R26	SkinVertices, in a frame before its first draw: every skinned geometry the frame draws or traces
		(skinJob_t: its idDrawVert vertices, its joint block, the row of the previous joints in it), each
		skinned once into vertices of the backend's (SKINNED_VERT_BYTES) by the sum of id's skinning.
		A draw of layout LAYOUT_SKINNED_VERT names a geometry of the frame's jobs by
		vertexBuffer, baseVertex, jointBuffer and jointOffset, and reads its skinned vertices, binding no
		joints; one the jobs do not hold is skipped. R15's skinned instances are built from them too. The
		vertices stand until the next SkinVertices; a frame without one draws none.
	R27	A record of R15 may name the frame's vertex cache (gpuSceneGeometry_t::GEO_FRAME_VERTS,
		GEO_FRAME_INDEXES): its offsets are into the buffers of the frame being drawn, which the update
		names, and stand for that frame only. Its instance (INST_FRAME) is built into a BLAS of its own in
		every frame that has it; one whose frame buffers the update lacks waits.
	R28	SetOutputMode, between frames, with the device kept (R9). Outside SDR the output is a float
		surface, sRGB-encoded as before with 1.0 at settings.uiWhiteNits and the same curve above it, so
		everything drawn after the resolve blends as in SDR. HDR10 presents its nits, cut at
		settings.peakNits, as ST 2084 over Rec.2020 and ignores the gamma ramp; HDR_EMULATED presents
		it cut at 1.0. ReadOutputPixels gives the cut frame in every mode. The frames before the switch
		are forgotten as at ResizeOutput. Init leaves SDR.
	R29	BeginScenePass( name ) and EndScenePass, in a frame, bracket a run of a view's draws and clears into
		the phase's colour target (R13) and the scene's depth, as its depth, interactions, shader passes,
		fog and post-process surfaces: a pipeline backend makes the run its pass of that name. What ends a
		pass inside the run (a copy, an upload, a call that says so) ends that one, and the next draw opens
		another of the same name. Scene passes do not nest: BeginGBuffer..EndGBuffer and
		BeginTracedLights..EndTracedLights are scene passes of their own, and BeginScenePass inside one of
		them changes nothing. Shared code draws and clears nothing outside a scene pass: the motion blur, the
		post-process stretch, the debug tools, the stereo composite and the frame's clears have theirs too.
		A pipeline backend that gets a draw outside one still makes a pass of it (R10) and may report it.
	R30	With settings.lightGrid a hit of R19's and R20's rays tests the lights of the update's table that a
		grid of the world about the eye holds in its cell, in the table's order: the same lights as all of
		them, so the frames are the same bytes. Built again when the update's lights or the eye's cell change.
	R31	With settings.cache R19's trace keeps an irradiance cache of the world about the eye: a hit of R19's
		and R20's rays adds its albedo times what the cache holds of the light that falls on its side, and
		a texel in a few adds what its ray and a second ray from that ray's hit bring, so the bounces grow
		by one a frame. The same frames from an empty cache give the same bytes; a frame that stores no
		history (a screenshot) only reads it; UpdateGpuScene of another scene empties it.
	R32	With settings.volume R19's trace also keeps an irradiance volume: probes in the air about the eye,
		each the light that falls on it per direction of the axes, lit as R19's hits with R31's cache, the
		lights' own radiance there, and how far the walls stand around it. A point with no surface reads the probes about it that no wall
		parts from it; a probe in a wall is not read. A frame that stores no history leaves it as it is;
		UpdateGpuScene of another scene empties it. A draw with the latch's volumeLit above 0 of a program whose
		vertex stage reads b5 takes the volume of the last update, the eye it was updated about and that scale
		there; without an update since the volume was made or emptied b5 names no probes and the colour stays.

===============================================================================
*/

#include "RenderState.h"
#include "RenderBackendTypes.h"
#include "PostProcessSettings.h"
#include "RayTracingSettings.h"

#include <expected>

class idImageOpts;
struct gpuSceneUpdate_t;
struct gpuSceneSpace_t;
struct gpuSceneStats_t;

// R25: a draw of the GPU scene's tables (R21) as a command of the view's list, with the surface's local bounds for
// the GPU's culling; bounds whose min is above their max are never culled.
struct sceneDraw_t {
	uint32			sceneRecord[3] = {};
	int				numIndexes = 0;
	int				indexOffset = 0;	// bytes, as drawCall_t's
	int				baseVertex = 0;
	float			bounds[2][3] = {};
};

// R26: a skinned geometry of the frame.
struct skinJob_t {
	bufferHandle_t	vertexBuffer = bufferHandle_t::NONE;	// idDrawVert
	int				baseVertex = 0;
	int				numVerts = 0;
	bufferHandle_t	jointBuffer = bufferHandle_t::NONE;
	int				jointOffset = 0;	// bytes, as drawCall_t's
	int				prevJointRow = 0;	// float4 rows past jointOffset of the previous frame's joints; 0 the same
};

// R24: a fog light or a blend light's stage over the depth, in world space, as RB_FogPass and RB_BlendLight
// set it per surface.
struct screenFog_t {
	enum class blend_t : uint8 {
		ALPHA,	   // the fog, a blend light's blend: SRC_ALPHA, ONE_MINUS_SRC_ALPHA
		ADD,	   // ONE, ONE
		MULTIPLY, // filter, modulate: a factor, not exposed
	};
	bool blendLight = false;			 // false: the fog, fog.hlsl's maps; true: blendlight.hlsl's
	blend_t blend = blend_t::ALPHA;
	float texGen[4][4] = {};			 // the fog: its S0, T0, T1, S1 planes; a blend light: S, T, Q, falloff
	float volume[4][4] = {};			 // the light's S, T, Q and falloff: inside where Q > 0 and the three are in [0, 1]
	float color[4] = {};				 // RB_SetColor's
	textureHandle_t images[2] = {};	 // the fog and its entering fade; a blend light's projection and falloff
	renderRect_t rect;					 // the light's scissor in the scene
};

// r_debugMaxDraws and r_hashDrawStream for every backend. The cvars are read once a frame, so with
// both off a draw pays one compare.
class idDrawStreamCheck {
public:
	void				BeginFrame();
	void				EndFrame();		// prints the frame's hash with r_hashDrawStream
	bool				Active() const { return active; }
	// counts and hashes the draw; false when r_debugMaxDraws drops it
	[[nodiscard]] bool	Admit( const renderLatch_t & latch, const drawCall_t & dc );

private:
	bool				active = false;
	bool				hashing = false;
	int					maxDraws = -1;
	int					numDraws = 0;
	int					numFrames = 0;
	uint64				hash = 0;
};

class idRenderBackend {
public:
	virtual					~idRenderBackend() = default;

	// ---- device: main thread, outside a frame ------------------------------------------------
	// Attaches to the window, creates the device and the output, fills caps. The error says why this API
	// cannot run here with these parms; nothing is left behind and Init may be called again.
	[[nodiscard]] virtual std::expected<void, idStr>	Init( const renderBackendInit_t & init ) = 0;
	// Destroys everything still alive; every handle is invalid afterwards.
	virtual void			Shutdown() = 0;
	// What this device can do; constant between Init and Shutdown.
	const renderCaps_t &	Caps() const { return caps; }
	// True on the thread that created the backend. Every other method asserts it.
	bool					IsOwnerThread() const { return Sys_GetCurrentThreadID() == ownerThread; }
	// The window's client area changed (mode switch, vid_restart).
	virtual void			ResizeOutput( int width, int height ) = 0;
	// The size of the last Init or ResizeOutput.
	int						OutputWidth() const { return outputWidth; }
	int						OutputHeight() const { return outputHeight; }
	// A hint between frames; a backend without the notion does nothing.
	virtual void			SetOption( renderOption_t option, bool enable ) = 0;
	// Display gamma tables from R_SetColorMappings, applied in the present blit.
	virtual void			SetGammaRamp( const unsigned short red[256], const unsigned short green[256], const unsigned short blue[256] ) = 0;
	// R28. Returns the mode now set: SDR when HDR10 was asked for and the display or the device refused it.
	virtual outputMode_t	SetOutputMode( const outputSettings_t & settings ) = 0;
	outputMode_t			OutputMode() const { return outputMode; }
	// Asks the system at every call: not for every frame.
	virtual outputDisplay_t	OutputDisplay() = 0;
	// Reports pending API errors or validation messages to the console; may do nothing.
	virtual void			CheckErrors() = 0;
	// Prints the gfxInfo block of this API.
	virtual void			PrintInfo() const = 0;
	// A com_showFPS line of API counters, "" for none; it changes only in Present.
	[[nodiscard]] virtual const char *	OverlayStats() const { return ""; }

	// ---- frame: main thread ----------------------------------------------------------------------
	// Opens the frame and starts the GPU timer. Draws, clears and copies are legal until EndFrame.
	virtual void			BeginFrame() = 0;
	// Closes the frame, hands every command to the GPU without waiting, stops the GPU timer.
	virtual void			EndFrame() = 0;
	// Shows the frame and blocks until the GPU has finished the one before it: on return no unfinished draw reads
	// the FRAME buffer set mapped next (that frame's; R8).
	// presentMode_t::NONE does all of it but the showing: the screen keeps the frame before.
	virtual presentResult_t	Present( presentMode_t mode ) = 0;
	// GPU time of the newest frame the GPU has finished, one or two frames old; never blocks; 0 without caps.gpuTimer.
	virtual uint64			GetFrameGpuMicroseconds() = 0;
	// Reads the finished frame: after EndFrame, before Present. RGB8, tightly packed, bottom row first.
	virtual void			ReadOutputPixels( int x, int y, int width, int height, byte * rgb ) = 0;
	// The frame loop brackets the draws of a frame with these: after BeginFrame, before EndFrame.
	void					BeginDrawStream() { drawStream.BeginFrame(); }
	void					EndDrawStream() { drawStream.EndFrame(); }
	// R13, in a frame, with caps.hdrScene: the main view's settings. Each ends the pass of a pipeline backend.
	virtual void			BeginHdrScene( const postProcessSettings_t & settings ) {}
	// True when TAA brought the view to output, a larger rectangle than viewport (TAAU); else the frame lies in viewport.
	virtual bool			ResolveHdrScene( const postProcessSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
								const renderRect_t & output, const hdrExposureStep_t & step ) { return false; }
	virtual void			EndHdrScene() {}
	virtual void			SetHdrSceneGamma( bool encoded, const renderRect_t & viewport ) {}
	// R13, in the HDR scene after its lights: what GLS_TAA_RESPONSIVE marks from here to the resolve. Ends the pass.
	virtual void			BeginTaaResponsive( const renderRect_t & viewport ) {}
	[[nodiscard]] virtual std::optional<hdrExposure_t>	LastHdrExposure() const { return std::nullopt; }
	// R14, in the linear phase. Each ends the pass of a pipeline backend. False: no G-buffer
	// (a lost device), draw nothing until EndGBuffer.
	[[nodiscard]] virtual bool	BeginGBuffer( const renderRect_t & viewport ) { return false; }
	virtual void			EndGBuffer() {}
	// R29, in a frame; name is a literal. Each ends the pass of a pipeline backend.
	virtual void			BeginScenePass( const char * name ) {}
	virtual void			EndScenePass() {}
	// After the resolve: the target r_gbufferDebug names, over the viewport of the output.
	virtual void			DrawGBufferDebug( gbufferDebug_t mode, const renderRect_t & viewport ) {}
	// R15, in a frame, with caps.rayTracing. Ends the pass of a pipeline backend.
	[[nodiscard]] virtual bool	UpdateGpuScene( const gpuSceneUpdate_t & update, gpuSceneStats_t & stats ) { return false; }
	// R21, after an applied UpdateGpuScene of the view. Ends the pass of a pipeline backend.
	[[nodiscard]] virtual bool	SetGpuSceneSpaces( const gpuSceneSpace_t * spaces, int numSpaces ) { return false; }
	// R23, between BeginTracedLights and EndTracedLights. False: nothing was added; true: the clusters stand too.
	[[nodiscard]] virtual bool	DrawScreenLights( const screenLightSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) { return false; }
	// R25, between BeginGBuffer and EndGBuffer. Ends the pass of a pipeline backend. False: none taken.
	[[nodiscard]] virtual bool	BeginSceneDraws( const sceneDraw_t * draws, int numDraws, bufferHandle_t vertexBuffer, bufferHandle_t indexBuffer ) { return false; }
	// R25: commands [first, first + count) of the last BeginSceneDraws. False: nothing was drawn.
	[[nodiscard]] bool			DrawSceneDraws( const drawCall_t & dc, int first, int count, int numIndexes );
	// R26, in a frame before its first draw. Ends the pass of a pipeline backend. False: none taken (no skinned
	// vertex will draw).
	[[nodiscard]] virtual bool	SkinVertices( const skinJob_t * jobs, int numJobs ) { return false; }
	// R24, in the gamma phase. False: nothing was drawn.
	[[nodiscard]] virtual bool	DrawScreenFog( const screenFog_t & fog, const rtView_t & view, const renderRect_t & viewport ) { return false; }
	// R22, in a frame. Ends the pass of a pipeline backend. False: there are no clusters.
	[[nodiscard]] virtual bool	BuildLightClusters( const rtView_t & view, const renderRect_t & viewport ) { return false; }
	// After the resolve and a BuildLightClusters or DrawScreenLights of the view that returned true: r_lightClusterDebug.
	virtual void			DrawLightClusterDebug( const rtView_t & view, const renderRect_t & viewport ) {}
	// R15, after the resolve: r_rtDebug's view over the viewport of the output.
	virtual void			DrawRayTracingDebug( rtDebug_t mode, const rtView_t & view, const renderRect_t & viewport ) {}
	// R20, R19, in the linear phase after the G-buffer and before the lights: the rays and their filters, which
	// read only the G-buffer, the GPU scene and the history; the Draw of the same viewport adds them later.
	virtual void			TraceRayTracedReflections( const rtReflectionSettings_t & settings, const rtView_t & view,
								const renderRect_t & viewport ) {}
	virtual void			TraceRayTracedIndirect( const rtIndirectSettings_t & settings, const rtView_t & view,
								const renderRect_t & viewport ) {}
	// R20 and R14, in the linear phase after the lights: the reflections into the viewport of the scene.
	virtual void			DrawRayTracedReflections( const rtReflectionSettings_t & settings, const rtView_t & view,
								const renderRect_t & viewport ) {}
	// R19, in the linear phase after the lights: one bounce of light into the viewport of the scene.
	virtual void			DrawRayTracedIndirect( const rtIndirectSettings_t & settings, const rtView_t & view,
								const renderRect_t & viewport ) {}
	// R16, in the linear phase. Each ends the pass of a pipeline backend. False: no light target (a lost
	// device), draw nothing until EndTracedLights.
	[[nodiscard]] virtual bool	BeginTracedLights( const renderRect_t & rect ) { return false; }
	virtual void			EndTracedLights() {}
	virtual void			ResolveTracedShadows( const rtShadowSettings_t & settings, const rtView_t & view, const renderRect_t & viewport ) {}

	// ---- latched state: inside a frame ---------------------------------------------------------
	// Resets the latch: state bits 0, cull unset but enabled, strict depth test, offsets and bounds off,
	// emissive 1, volumeLit 0, scissor = output.
	void					SetDefaultState();
	// Sets the whole state vector. A draw uses the vector latched at its DrawIndexed.
	void					State( uint64 stateBits );
	// The latched vector: for asserts and for the shadow pass that carries stencil ops forward.
	uint64					GetStateBits() const { return latch.stateBits; }
	// Starts a view: the mirror flag reverses Cull; cull is unset until the next Cull().
	void					SetViewMirror( bool isMirror );
	// Face culling for the draws that follow: CT_FRONT_SIDED, CT_BACK_SIDED, CT_TWO_SIDED.
	void					Cull( int cullType );
	// The latched culling, CULL_UNSET before the first Cull() of a view: for code that changes it and puts it back.
	int						GetCull() const { return latch.cull; }
	// Depth offset = scale * slope + bias * (smallest depth step of the target); used while GLS_POLYGON_OFFSET is set.
	void					PolygonOffset( float scale, float bias );
	// Depth bounds test in window depth; ( 0, 0 ) turns it off; ignored without caps.depthBoundsTest or when zmin > zmax.
	void					DepthBoundsTest( float zmin, float zmax );
	// Scales the light the draws that follow add to the HDR scene (a material's hdrEmissive); 1 = none.
	// Not a draw whose blend multiplies the target; a copy of the HDR scene that a draw samples keeps its value.
	void					Emissive( float scale ) { latch.emissive = scale; }
	// Lights the colour of the draws that follow by the irradiance volume (a material's volumeLit, R32); 0 = not.
	void					VolumeLit( float scale ) { latch.volumeLit = scale; }
	// Viewport for the draws that follow.
	void					Viewport( int x, int y, int width, int height );
	// Scissor for the draws and clears that follow.
	void					Scissor( int x, int y, int width, int height );
	// Added to the LOD bias of every sampler with mips for the draws that follow (R13, TAAU); 0 after SetDefaultState.
	void					TextureLodBias( float bias ) { latch.lodBias = bias; }
	[[nodiscard]] float		GetTextureLodBias() const { return latch.lodBias; }
	// Clears inside the latched scissor, obeying the latched write masks. A depth clear needs depth writes on.
	void					Clear( bool color, bool depth, bool stencil, byte stencilValue, float r, float g, float b, float a );

	// ---- textures --------------------------------------------------------------------------------------
	// Allocates the levels of opts from firstLevel on (a 2D SAMPLED texture; others take all); contents undefined
	// until uploaded or copied. NONE on failure.
	virtual textureHandle_t	CreateTexture( const idImageOpts & opts, textureRole_t role, const samplerDesc_t & sampler, const char * debugName,
								int firstLevel = 0 ) = 0;
	// A 2D SAMPLED texture keeps the levels from firstLevel on, under the same handle. Levels it still holds keep their
	// contents, the others are undefined until uploaded; draws issued earlier read the old levels (R4), and the GPU
	// scene's records that name it are rewritten. Cheap enough for a frame (streaming calls it each one). False when
	// nothing changed: the same levels, or no memory for the new surface.
	virtual bool			SetTextureLevels( textureHandle_t texture, int firstLevel ) = 0;
	// The video memory the system lets the process use, in bytes; 0 unknown.
	[[nodiscard]] virtual uint64 VideoMemoryBudget() const { return 0; }
	// Removes the texture from the latch; the memory is released after the next Present.
	void					DestroyTexture( textureHandle_t texture );
	// Replaces one whole level (face = cube side). Draws issued earlier keep the old contents (rule R4).
	// width and height are the size the image file gives the level: a compressed cube level under 4 pixels says 4.
	// pixelPitch is the row length of pixels in pixels, 0 = width. A level the texture does not hold is dropped.
	virtual void			UploadTexture( textureHandle_t texture, int mipLevel, int face, int width, int height, const void * pixels, int pixelPitch ) = 0;
	// Changes filtering and addressing of the texture for the draws that follow.
	virtual void			SetTextureSampler( textureHandle_t texture, const samplerDesc_t & sampler ) = 0;
	// Makes a COLOR_COPY texture a width x height copy of that output rectangle. Earlier draws keep the old contents.
	virtual void			CopyOutputToTexture( textureHandle_t texture, int x, int y, int width, int height ) = 0;
	// The same for a DEPTH_COPY texture and the depth buffer.
	virtual void			CopyDepthToTexture( textureHandle_t texture, int x, int y, int width, int height ) = 0;
	// The images of a level are loaded (idRenderSystem::EndLevelLoad), outside a frame: a backend may check them.
	virtual void			EndLevelLoad() {}
	// What the draws that follow sample on this slot for this kind. A slot keeps one 2D and one cube entry.
	void					BindTexture( int slot, textureKind_t kind, textureHandle_t texture );

	// ---- buffers ----------------------------------------------------------------------------------------
	// Allocates size bytes; data may be nullptr. JOINT buffers get any tail padding the API needs.
	// capacity above size, STATIC only: MapBuffer returns that many bytes, and ResizeBuffer may grow the buffer to it.
	virtual bufferHandle_t	CreateBuffer( bufferType_t type, bufferUsage_t usage, int size, const void * data, int capacity ) = 0;
	// Gives a buffer made with a capacity newSize bytes and a new handle. MapBuffer's memory stays where it is;
	// the buffer itself is empty until UnmapBuffer reports what it holds. NONE: nothing changed.
	virtual bufferHandle_t	ResizeBuffer( bufferHandle_t buffer, int newSize ) = 0;
	// Releases the buffer after the next Present.
	virtual void			DestroyBuffer( bufferHandle_t buffer ) = 0;
	// Maps the whole buffer for writing only. The pointer may be written by any thread until UnmapBuffer.
	// No unfinished draw reads the memory returned for a FRAME buffer.
	virtual void *			MapBuffer( bufferHandle_t buffer ) = 0;
	// Ends the mapping; only [dirtyOffset, dirtyOffset + dirtyBytes) was written since MapBuffer.
	virtual void			UnmapBuffer( bufferHandle_t buffer, int dirtyOffset, int dirtyBytes ) = 0;

	// ---- programs ---------------------------------------------------------------------------------------
	// Loads one stage <name> from base/shaders (RenderProgTable.h). A stage it lacks gets a handle all
	// the same (R12); NONE when it fails to compile.
	virtual shaderHandle_t	CreateShaderStage( shaderStageType_t stage, const char * name, shaderStageInfo_t & info ) = 0;
	// Pairs two stages; fragment NONE = a program without a fragment stage. A stage the game data lacks
	// raises idLib::Error (R12), any other failure returns NONE.
	virtual programHandle_t	CreateProgram( shaderHandle_t vertex, shaderHandle_t fragment, const char * debugName, programInfo_t & info ) = 0;
	virtual void			DestroyShaderStage( shaderHandle_t shader ) = 0;
	virtual void			DestroyProgram( programHandle_t program ) = 0;
	// The program for the draws that follow; NONE = none, a draw is then illegal.
	void					BindProgram( programHandle_t program );

	// ---- draw -------------------------------------------------------------------------------------------
	// Draws with the latched state, program and textures. Reads dc and dc.parms during the call only.
	void					DrawIndexed( const drawCall_t & dc );

	// ---- GPU timestamps and debug groups (r_pix) --------------------------------------------------------
	// Records the GPU time of this point of the frame into slot index of a set (0 .. TIMESTAMP_SETS - 1).
	virtual void			WriteTimestamp( int set, int index ) = 0;
	// True when slot index of the set can be read without blocking.
	virtual bool			TimestampReady( int set, int index ) = 0;
	// Reads count slots of the set in nanoseconds; legal after TimestampReady of its last written slot.
	virtual void			ReadTimestamps( int set, int count, uint64 * nanoseconds ) = 0;
	// Releases every timestamp slot.
	virtual void			FreeTimestamps() = 0;
	// r_pix 4: the backend times each of its own passes (the render graph's) and prints them about once a second.
	virtual void			TimePasses( bool on ) = 0;
	// Named group for capture tools; nests up to caps.maxDebugGroupDepth; nothing without caps.debugGroups.
	virtual void			PushDebugGroup( const char * name ) = 0;
	virtual void			PopDebugGroup() = 0;

protected:
	// The backend reads the latch in these.
	virtual void			API_Clear( const clearDesc_t & clear ) = 0;
	virtual void			API_DestroyTexture( textureHandle_t texture ) = 0;
	virtual void			API_DrawIndexed( const drawCall_t & dc ) = 0;
	[[nodiscard]] virtual bool	API_DrawSceneDraws( const drawCall_t & dc, int first, int count ) { return false; }

	// The shared part of a pipeline key; the backend adds program, target format and depth-bias slot.
	pipelineKey_t			PipelineKey( const drawCall_t & dc ) const;

	renderLatch_t			latch;
	idDrawStreamCheck		drawStream;
	renderCaps_t			caps = {};
	uintptr_t				ownerThread = 0;
	outputMode_t			outputMode = outputMode_t::SDR;
	int						outputWidth = 0;
	int						outputHeight = 0;
	bool					inFrame = false;	// between BeginFrame and EndFrame; set by the backend, read by asserts
};

// The Direct3D 12 backend; shared code never names its class.
idRenderBackend *			R_CreateRenderBackend();

extern idRenderBackend *	renderBackend;	// created in R_InitBackend, destroyed in idRenderSystemLocal::Shutdown
extern idCVar				r_useStateCaching;
extern idCVar				r_debugMaxDraws;		// RenderSystem_init.cpp, like the two below
extern idCVar				r_hashDrawStream;
extern idCVar				r_testClearPattern;

/*
===============================================================================

	The hot path: the wrappers update the latch with the rules of id's OpenGL renderer.

===============================================================================
*/

// with caching off every State changes every bit, as id's renderer then re-sent them: the depth test is no longer strict
ID_INLINE void idRenderBackend::State( uint64 stateBits ) {
	uint64 changed = stateBits ^ latch.stateBits;
	if ( !r_useStateCaching.GetBool() ) {
		changed = ~0ull;
	} else if ( changed == 0 ) {
		return;
	}
	latch.stateBits = stateBits;
	if ( ( changed & GLS_DEPTHFUNC_BITS ) != 0 ) {
		latch.depthFuncStrict = false;
	}
}

ID_INLINE void idRenderBackend::SetViewMirror( bool isMirror ) {
	latch.viewIsMirror = isMirror;
	latch.cull = CULL_UNSET;
}

ID_INLINE void idRenderBackend::Cull( int cullType ) {
	if ( latch.cull == cullType ) {
		return;
	}
	const int previous = latch.cull;
	latch.cull = cullType;
	if ( cullType == CT_TWO_SIDED ) {
		latch.cullEnabled = false;
	} else if ( previous == CT_TWO_SIDED ) {
		latch.cullEnabled = true;
	}
}

ID_INLINE void idRenderBackend::PolygonOffset( float scale, float bias ) {
	latch.polyOfsScale = scale;
	latch.polyOfsBias = bias;
}

ID_INLINE void idRenderBackend::DepthBoundsTest( float zmin, float zmax ) {
	if ( !caps.depthBoundsTest || zmin > zmax ) {
		return;
	}
	latch.depthBoundsMin = zmin;
	latch.depthBoundsMax = zmax;
}

ID_INLINE void idRenderBackend::Viewport( int x, int y, int width, int height ) {
	latch.viewport = { x, y, width, height };
}

// a negative size changes nothing, as in id's OpenGL renderer
ID_INLINE void idRenderBackend::Scissor( int x, int y, int width, int height ) {
	if ( width < 0 || height < 0 ) {
		return;
	}
	latch.scissor = { x, y, width, height };
}

ID_INLINE void idRenderBackend::BindTexture( int slot, textureKind_t kind, textureHandle_t texture ) {
	latch.textures[slot][static_cast<int>( kind )] = texture;
}

ID_INLINE void idRenderBackend::BindProgram( programHandle_t program ) {
	latch.program = program;
}

void PC_CountDraw( int numIndexes ); // RenderLog.h, which not every user of this header includes

ID_INLINE void idRenderBackend::DrawIndexed( const drawCall_t & dc ) {
	assert( IsOwnerThread() && inFrame );
	assert( latch.cull != CULL_UNSET );					// Cull() must follow SetViewMirror and SetDefaultState
	assert( latch.program != programHandle_t::NONE );
	if ( drawStream.Active() && !drawStream.Admit( latch, dc ) ) {
		return;
	}
	PC_CountDraw( dc.numIndexes );
	API_DrawIndexed( dc );
}

// R25: one call for the run, as the draw stream cannot count its commands; numIndexes: theirs together.
ID_INLINE bool idRenderBackend::DrawSceneDraws( const drawCall_t & dc, int first, int count, int numIndexes ) {
	assert( IsOwnerThread() && inFrame );
	assert( latch.cull != CULL_UNSET && latch.program != programHandle_t::NONE );
	if ( drawStream.Active() || count <= 0 || !API_DrawSceneDraws( dc, first, count ) ) {
		return false;
	}
	PC_CountDraw( numIndexes );
	return true;
}

// raster cull: 1 = cull the faces GL calls GL_FRONT (the engine winds clockwise), 2 = GL_BACK; a mirror
// swaps them. A one-sided cull counts only while latch.cullEnabled, as in GL.
constexpr int R_PipelineCull( int cullType, bool cullEnabled, bool viewIsMirror ) {
	if ( !cullEnabled || cullType == CT_TWO_SIDED ) {
		return 0;
	}
	return ( ( cullType == CT_BACK_SIDED ) != viewIsMirror ) ? 2 : 1;
}

ID_INLINE pipelineKey_t idRenderBackend::PipelineKey( const drawCall_t & dc ) const {
	pipelineKey_t key = {};
	key.stateBits = latch.stateBits & GLS_PIPELINE_BITS;
	key.layout = dc.layout;
	const int cull = R_PipelineCull( latch.cull, latch.cullEnabled, latch.viewIsMirror );
	key.raster = static_cast<uint8>( cull | ( dc.topology == primitive_t::LINES ? 4 : 0 ) | ( latch.depthFuncStrict ? 64 : 0 ) );
	return key;
}

#endif /* !__RENDERBACKEND_H__ */
