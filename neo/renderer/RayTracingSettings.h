// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	What the main view's G-buffer (R14) and its ray traced passes do: the r_gbuffer* and r_rt* cvars, read by
	the front end into viewDef_t (R_DefaultRayTracingSettings), so the back end and the backends read no cvar.
	Nothing is written while no consumer asks for it: the frames are then those without the G-buffer.
*/

enum class gbufferDebug_t : uint8 {
	NONE,
	NORMAL, // the world normal as colour, 0.5 + 0.5 n
	F0,		// the reflectance at normal incidence
	ROUGHNESS,
	MOTION, // direction as hue, length as brightness (8 pixels = full)
	ALBEDO, // the diffuse map times its stage colour
	ID,		// a hue per geometry record, grey without one; dim where it does not reflect, striped where lit forward
	COUNT
};

// r_rtDebug: a ray per pixel of the main view against the GPU scene's acceleration structures.
enum class rtDebug_t : uint8 {
	NONE,
	INSTANCES,	// a colour per instance (its first geometry record, stable while its slot lives), shaded by the facing
	PRIMARY,	// against the depth: grey agrees, red misses a drawn surface, blue hits in front of one, yellow a back face
	NORMAL,		// the hit's interpolated vertex normal in world space, 0.5 + 0.5 n
	ALBEDO,		// the hit's diffuse texture times its stage colour, as stored (gamma)
	REFLECTION, // the reflections alone, in place of the lights (the passes after them still draw)
	SHADOWS,	// what the traced shadows leave of the traced lights, in place of the lights; blue where none reaches
	INDIRECT,	// the indirect light alone, as a white surface takes it, in place of the scene's colour
	COUNT
};

// r_rtDenoiser: what averages the noise of a ray traced pass over the frames and the neighbours (R18).
enum class rtDenoiser_t : uint8 {
	NONE, // every frame's rays as they are
	NRD,  // NVIDIA NRD: needs renderCaps_t::nrd
	COUNT
};

// The main view as its rays need it: GL's clip space of shared code, the eye, the angle of a pixel; and its
// place in the eye's history (R18), which a pass reads only from the frame before of the same epoch.
struct rtView_t {
	float clipToWorld[4][4] = {};	  // rows of the inverse of the view's MVP with the jitter: a pixel's centre to its point
	float worldToClip[4][4] = {};	  // rows of the MVP, without the jitter, as the motion has it
	float prevWorldToClip[4][4] = {}; // of the frame before; this frame's when there is none
	// GL's model view of the world and projection, columns one after the other (glLoadMatrixf's order)
	float worldToView[16] = {};
	float viewToClip[16] = {};
	float prevWorldToView[16] = {}; // of the frame before; this frame's when there is none
	float prevViewToClip[16] = {};
	float frameMs = 0.0f; // the view's time since the frame before of the epoch; 0 at its first
	float origin[3] = {};
	float pixelSpread = 0.0f; // radians per pixel of the viewport's height: the texture level of a hit
	uint32 epoch = 0;		  // changes when the history starts again: a new view, size, a gap, time going back
	uint32 sequence = 0;	  // frames of the epoch before this one
	// TAA's own epoch and sequence: the same rule, but by the size before the resolution scale and the world (R18)
	uint32 taaEpoch = 0;
	uint32 taaSequence = 0;
	// TAA's jitter (R_TaaJitter), pixels +y up: clipToWorld has it, the other matrices not; 0 without TAA
	float jitter[2] = {};
	float prevJitter[2] = {}; // of the frame before of TAA's epoch; this frame's when there is none
	int eye = 0;			  // 0, or 1 for the second eye of a stereo pair
	bool store = true;		  // false: a screenshot reads the history and leaves it as it is
	bool held = false;		  // nothing of the frame could be traced: what the history holds of it stands
	bool gbuffer = false;	  // the G-buffer holds this frame's main view (BeginGBuffer can refuse)
};

// REBLUR's optional passes, for the glossy reflections and the indirect light (SIGMA keeps its own stabilization).
struct rtReblurSettings_t {
	bool stabilize = true; // r_rtNrdStabilize: the temporal stabilization after the blurs
	bool prepass = true;   // r_rtNrdPrepass: the blur before the accumulation (the checkerboard keeps the pass)
};

// r_rtReflection*: a ray per pixel of the main view whose G-buffer may reflect, added to the HDR scene after the
// lights (R20). A pixel smoother than mirrorRoughness is a mirror: one ray about its normal, the hit lit by the
// first lights that reach it, the same every frame. A rougher one sends a ray of its GGX lobe, lit by one light,
// filtered by NRD over the frames and the neighbours of the same surface (R18).
struct rtReflectionSettings_t {
	static constexpr float FADE = 0.15f;	   // the roughness over which the reflections fade out below maxRoughness
	rtDenoiser_t denoiser = rtDenoiser_t::NRD; // of the glossy pixels
	bool enabled = false;					   // with scene and gbuffer
	bool validation = false;				   // r_rtNrdValidation 1: NRD's view of its inputs over the output
	bool alone = false;						   // rtDebug_t::REFLECTION: the reflections replace the lights' sum
	bool shadows = true;					   // a mirror's hit: a shadow ray per light that lights it
	bool glossy = true;						   // r_rtReflectionGlossy; false: every pixel that reflects is a mirror
	bool history = true;					   // r_rtHistory; false: every frame alone, with the same noise
	bool reference = false;					   // r_rtReference: the glossy pixels' plain mean while the eye stands still
	bool checkerboard = false;				   // r_rtReflectionCheckerboard: under NRD half the glossy pixels trace a frame
	rtReblurSettings_t reblur;
	int maxLights = 8; // a mirror's hit: lights per hit, the first that reach it
	float scale = 1.0f;
	float distance = 2048.0f;	   // the longest ray
	float maxRoughness = 0.6f;	   // rougher pixels send no ray; the weight fades in over 0.15 below it
	float mirrorRoughness = 0.08f; // r_rtReflectionMirror
};

// r_rtIndirect: one bounce of light in the main view (R19). A ray per texel of a grid of stride pixels leaves the
// surface by the cosine about the plane its depth holds; what it hits is lit by one of the lights that reach it and
// by what it emits. NRD filters the amount and the direction it came from over the frames and the neighbours of
// the same surface (R18), then every pixel takes them by its own bumped normal, times its albedo.
struct rtIndirectSettings_t {
	rtDenoiser_t denoiser = rtDenoiser_t::NRD;
	bool enabled = false;		// with scene and gbuffer
	bool validation = false;	// r_rtNrdValidation 2: NRD's view of its inputs over the output
	bool alone = false;			// rtDebug_t::INDIRECT
	bool history = true;		// r_rtHistory; false: every frame alone, with the same noise
	bool reference = false;		// r_rtReference: a plain mean while the eye stands still, unfiltered
	int stride = 2;				// pixels a side per texel: R_IndirectStride of the view's height
	float scale = 1.0f;			// r_rtIndirectScale
	float emissiveScale = 1.0f; // r_rtEmissiveScale: what a hit emits, times this
	float distance = 1024.0f;	// the longest ray
	float maxRadiance = 8.0f;	// r_rtIndirectClamp: the most a ray brings, times the exposure; 0 any
	rtReblurSettings_t reblur;
};

// id's stand-ins for bounced light: an ambient light, and a point light that casts no shadow. A projected light
// without shadows is a lamp of its own (the flashlight).
[[nodiscard]] constexpr bool R_FillLight( bool ambient, bool pointLight, bool castsShadows ) {
	return ambient || ( pointLight && !castsShadows );
}

// r_rtShadows: the main view's lights that cast shadows trace them in their interactions (R16, R17), a ray per
// lit pixel and light toward the light's disk, instead of drawing stencil shadow volumes.
// NRD filters what is left of the lights before the scene takes it (R18), from the penumbra of the nearest caster.
// The front end makes no stencil shadow volumes for such a view once the back end has traced its world's main view
// (volumes false): a frame that then cannot trace keeps the shadows its history holds, and the next has volumes.
// A subview of what the main view's scene holds (a mirror, a camera in a room the view's areas reach) traces a hard
// shadow in each interaction (hard).
struct rtShadowSettings_t {
	// NRD: the light target's alpha holds the luminance a caster takes times its penumbra's radius times this
	static constexpr float PENUMBRA_SCALE = 1.0f / 64.0f;
	// No shadow ray where a light adds less than this to every channel of the exposed scene (1 about white):
	// unshadowed, it lifts a black pixel by 2 of 255 at most after the curve; r_rtReference traces them
	static constexpr float LEAST_LIGHT = 1.0f / 2048.0f;
	rtDenoiser_t denoiser = rtDenoiser_t::NRD;
	bool enabled = false;	  // with scene; never in a view that is not its frame's main one
	bool hard = false;		  // such a subview, of a frame that traces: one ray to each light's centre, no light target
	bool volumes = true;	  // the view's traced lights have their stencil shadow volumes
	bool keepVolumes = false; // r_rtShadowVolumes: they are made whatever the back end traced
	bool show = false;		  // rtDebug_t::SHADOWS
	bool history = true;	  // r_rtHistory; false: every frame alone, with the same noise
	bool reference = false;	  // r_rtReference: a plain mean while the eye stands still, unfiltered
	// the interactions send NRD the nearest caster's penumbra; NRD reads the G-buffer
	[[nodiscard]] bool Penumbrae() const { return enabled && denoiser == rtDenoiser_t::NRD; }
	// A subview of what the main view's scene holds: hard shadows where its parent's are traced, and its volumes.
	void TraceHard() {
		hard = enabled || hard;
		enabled = false;
	}
	// Any other view that is not its frame's main one (a portal sky's, a camera elsewhere): the stencil shadows.
	void KeepStencil() {
		enabled = false;
		hard = false;
		volumes = true;
	}
	// no volume is made for a light the view would trace
	[[nodiscard]] bool WithoutVolumes() const { return ( enabled || hard ) && !volumes; }
};

// R23: what the traced lights' interactions take from tracedLight_t, for all the lights of a frame at once.
struct screenLightSettings_t {
	float penumbraScale = 0.0f; // rtShadowSettings_t::PENUMBRA_SCALE for NRD, else 0
	float leastLight = 0.0f;	// rtShadowSettings_t::LEAST_LIGHT, 0 for the reference
	uint32 noiseSequence = 0;	// a light's noise index is this + 97 x its index in the world
};

// What tells the front end that it may leave the volumes out: the GPU scene, and the update of it, of which the
// back end's last frame traced the shadows of every view that counted on it. A frame that draws none, one it could
// not trace, or two scenes name none, and the views after it make their volumes again.
struct rtTracedScene_t {
	uint32 scene = 0;	 // idGpuScene's id; 0 none
	uint32 sequence = 0; // the earliest of its updates the frame traced
	constexpr bool operator==( const rtTracedScene_t & ) const = default;
};

struct rtShadowLatch_t {
	rtTracedScene_t traced; // of the frame's views so far
	bool failed = false;

	void BeginFrame() {
		traced = {};
		failed = false;
	}
	void View( uint32 sceneId, uint32 sequence, bool wasTraced ) {
		failed = failed || !wasTraced || sceneId == 0 || ( traced.scene != 0 && traced.scene != sceneId );
		traced.sequence = ( traced.scene == 0 || sequence < traced.sequence ) ? sequence : traced.sequence;
		traced.scene = sceneId;
	}
	[[nodiscard]] rtTracedScene_t EndFrame() const { return failed ? rtTracedScene_t() : traced; }
};

// The front end's side of R13, the view the back end takes for its frame's main one: the last view of a world that
// is not marked (viewDef_t::notMainView), before the first GUI view that draws, per eye in stereo. A world's view
// after that GUI view, or after a view of the same world that may be the main one (a second Draw of the frame: the
// wipe at a level's end), is marked: the first stays the main one, the second keeps its stencil shadows.
struct rtMainViewForecast_t {
	static constexpr int MAX_WORLDS = 4;
	struct scan_t {
		bool guiDrawn = false;
		bool otherEye = false; // the last view that names an eye names the other one
		int numWorlds = 0;
		const void * worlds[MAX_WORLDS] = {}; // those with a view that may be the main one

		[[nodiscard]] bool Has( const void * world ) const {
			for ( int i = 0; i < numWorlds; i++ ) {
				if ( worlds[i] == world ) {
					return true;
				}
			}
			return false;
		}
	};
	scan_t scans[3]; // the left eye's, a mono frame's, the right eye's

	void BeginFrame() { *this = {}; }
	// Every draw view command of the frame, in order. world: of a view that may be the main one (it draws a world,
	// is no subview and is not marked), else null.
	void AddView( int eye, bool gui, bool draws, const void * world ) {
		for ( int i = 0; i < 3; i++ ) {
			scan_t & scan = scans[i];
			if ( i != 1 && eye != 0 ) {
				scan.otherEye = ( eye != i - 1 );
				if ( scan.otherEye ) {
					continue;
				}
			}
			if ( !draws || scan.guiDrawn ) {
				continue;
			}
			if ( gui ) {
				scan.guiDrawn = !scan.otherEye;
			} else if ( world != nullptr && scan.numWorlds < MAX_WORLDS && !scan.Has( world ) ) {
				scan.worlds[scan.numWorlds++] = world;
			}
		}
	}
	// whether a view of world, about to be made, may be its frame's main one
	[[nodiscard]] bool MayBeMain( int eye, const void * world ) const {
		const scan_t & scan = scans[( eye < 0 ) ? 0 : ( eye > 0 ) ? 2
																  : 1];
		return !scan.guiDrawn && !scan.Has( world );
	}
};

struct rayTracingSettings_t {
	bool gbuffer = false; // the main view writes the G-buffer: a consumer is on, HDR
	bool scene = false;	  // the main view gathers the GPU scene: caps.rayTracing, HDR
	bool trace = false;	  // its acceleration structures are built: a consumer of them is on
	gbufferDebug_t gbufferDebug = gbufferDebug_t::NONE;
	bool lightClusterDebug = false;		 // with scene: R22's counts over the frame
	bool screenFog = false;				 // with scene and gbuffer: R24 draws the fog and blend lights over the depth
	bool screenLights = false;			 // with scene, gbuffer and shadow.enabled: R23 draws the traced lights
	rtDebug_t rtDebug = rtDebug_t::NONE; // with scene
	rtReflectionSettings_t reflection;
	rtIndirectSettings_t indirect;
	// r_rtFillLightScale while the indirect light is on, else 1: the main view's lights that stand in for bounced
	// light (R_FillLight) are drawn, and gathered for the rays, times this
	float fillLightScale = 1.0f;
	rtShadowSettings_t shadow;
	float gloss = 1.0f;		// r_gbufferGloss: sqrt( specular luminance ) times this is the gloss
	float lightSize = 1.0f; // r_rtLightSize: scales every light's emitter; 0 = point lights
	int frameCount = 0;		// the front end's frame: the motion is against the frame before
};
