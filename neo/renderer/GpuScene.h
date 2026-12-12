// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

#include <algorithm>
#include <span>

#include "RenderBackendTypes.h"
#include "RayTracingSettings.h"

/*
	The GPU scene (R15 of RenderBackend.h): the main view's entities as tables, gathered whether the view traces
	or not. The ray traced passes read them; the raster is to follow.

	  front end (game thread)                     back end (main thread)              backend
	  idGpuScene::Gather, after R_AddModels  -->  RB_UpdateGpuScene: images to    --> UpdateGpuScene: the records
	    a slot per entityDef, its surfaces as       textures (EnsureNotPurged),         into its persistent buffers,
	    a range of geometry records; this frame's   joint handles to buffers            the instances into their
	    dirty records and live instances                                                table and, when the view
	    (gpuSceneFrame_t, frame memory)                                                 traces, the structures

	A geometry record names its material record. Equal materials are one record, counted by the geometries that
	name it; a material whose registers are not constant is written again when they change.

	A slot is built again when its entity changes (model, parms, a material that is not constant), and a record goes
	out only when it differs from what the GPU holds at its index. A slot's surfaces are up to eight instances: by
	side, since an instance culls as a whole, by MF_NOSELFSHADOW, since it has one mask (Doom 3's local surfaces
	take no shadow of each other), and by whether they are drawn: what only casts (a hull of
	textures/common/shadow, which has no stage) is an instance no ray but a shadow ray meets. So is every instance
	of an entity the view suppresses without its shadow (the player's body under g_showPlayerShadow). A full
	update (the first, the first that traces, new static buffers, a refused update) drops every slot and sends the records of
	the frame's instances. A model whose geometry is in the frame's vertex cache (one skinned on the CPU, a liquid,
	one the game builds: R27, r_sceneFrameGeometry) is built again every frame, and its instances into a BLAS of
	their own every frame; what no view drew goes into that cache while half of it stays free for what comes after
	the gather.
	Out for now: deforms, made per view and draw surface, and translucent surfaces (decals, particles). The weapon
	(weaponDepthHack) is an instance no ray meets (mask 0), after the others.

	Every view of a frame that sees other areas gathers again (a portal sky's view comes before the player's): its
	update has its own instances and lights and every write of the frame so far (base, the last sequence of the
	frame before), so whichever one the main view sends applies. A frame that is not sent leaves a gap, which the
	backend refuses.

	Every update also holds all the lights of the same areas, not only the view's (a reflected surface behind the
	eye is lit by lights the view culled): one per enabled light stage, without fog and blend lights and without
	the lights whose centre lies in an area the view is not connected to.
*/

class idImage;
class idMaterial;
class idRenderEntityLocal;
class idRenderModel;
class idRenderWorldLocal;
struct viewDef_t;

// The textures of a material record that have a stage matrix, in its textures[] order.
enum class gpuSceneTexture_t : uint8 {
	DIFFUSE,
	BUMP,
	SPECULAR,
	EMISSIVE,
	ALPHA,
	COUNT
};
constexpr int GPU_SCENE_TEXTURES = static_cast<int>( gpuSceneTexture_t::COUNT );
// after them the material's own maps, laid as its diffuse map: no matrix of their own
constexpr int GPU_SCENE_ROUGHNESS = GPU_SCENE_TEXTURES;
constexpr int GPU_SCENE_METALNESS = GPU_SCENE_TEXTURES + 1;
constexpr int GPU_SCENE_OCCLUSION = GPU_SCENE_TEXTURES + 2;
constexpr int GPU_SCENE_HEIGHT = GPU_SCENE_TEXTURES + 3;
constexpr int GPU_SCENE_IMAGES = GPU_SCENE_TEXTURES + 4;

// One surface of an instance as include/raytracing.hlsli reads it.
struct gpuSceneGeometry_t {
	static constexpr uint32 GEO_OPAQUE = 1u << 0;  // no alpha test: any hit is the hit
	static constexpr uint32 GEO_SKINNED = 1u << 1; // the vertices are the instance's skinned ones of the frame
	static constexpr uint32 GEO_TWO_SIDED = 1u << 2;
	static constexpr uint32 GEO_NO_SHADING = 1u << 3;	  // an occluder only: a GUI, a mirror
	static constexpr uint32 GEO_CASTS_SHADOW = 1u << 4;	  // without it the BLAS holds the geometry not opaque: shadow rays skip it
	static constexpr uint32 GEO_NO_SELF_SHADOW = 1u << 5; // MF_NOSELFSHADOW, a local surface: no shadow of or on another such
	static constexpr uint32 GEO_SHADOW_ONLY = 1u << 6;	  // nothing draws it: its instance is not MASK_VISIBLE
	static constexpr uint32 GEO_FRAME_VERTS = 1u << 7;	  // R27: vertexOffset is into the frame's vertex buffer
	static constexpr uint32 GEO_FRAME_INDEXES = 1u << 8;  // R27: indexOffset is into the frame's index buffer

	uint32 vertexOffset; // bytes into the static vertex buffer, or the frame's: idDrawVert
	uint32 indexOffset;	 // bytes into the static index buffer, or the frame's: triIndex_t
	uint32 numIndexes;
	uint32 numVerts;
	uint32 flags;		  // GEO_*
	uint32 skinnedOffset; // GEO_SKINNED: the bytes of the instance's skinned vertices (R26) before this geometry's
	uint32 material;	  // its gpuSceneMaterial_t
	uint32 surface;		  // of the model the slot was built from
};
static_assert( sizeof( gpuSceneGeometry_t ) == 32 );

// What a surface is drawn with, as include/raytracing.hlsli reads it. On the GPU textures[] are the backend's view
// indices and samplers[] slots of its sampler heap; shared code sends the textureHandle_t of each beside the
// record (gpuSceneMaterialWrite_t).
struct gpuSceneMaterial_t {
	static constexpr uint32 MAT_ROUGHNESS = 1u << 0; // textures[GPU_SCENE_ROUGHNESS] is its roughness
	static constexpr uint32 MAT_METALNESS = 1u << 1;
	static constexpr uint32 MAT_OCCLUSION = 1u << 2;
	static constexpr uint32 MAT_HEIGHT = 1u << 3;	  // textures[GPU_SCENE_HEIGHT] shifts the others by parallaxScale
	static constexpr uint32 MAT_BACK_SIDED = 1u << 4; // CT_BACK_SIDED: the face away from the eye is drawn
	static constexpr uint32 MAT_TWO_SIDED = 1u << 5;
	static constexpr uint32 MAT_POLYGON_OFFSET = 1u << 6; // drawn with polygonOffset
	// perforated, and alphaTest with textures[ALPHA] is all the depth pass draws of it: one plain stage, no offset of its own
	static constexpr uint32 MAT_ALPHA_TEST = 1u << 7;
	// its lights cannot be told from one bump, diffuse and specular: several stage groups, or a vertex colour on them
	static constexpr uint32 MAT_FORWARD = 1u << 8;
	static constexpr uint32 MAT_DIFFUSE_RGB = 1u << 9; // the back end's: textures[DIFFUSE] holds RGB, not YCoCg

	uint32 flags; // MAT_*
	float polygonOffset;
	float parallaxScale;
	int32 spectrum;							// a light of another spectrum does not light it
	uint32 textures[12];					// gpuSceneTexture_t, GPU_SCENE_ROUGHNESS to GPU_SCENE_HEIGHT, then unused
	uint32 samplers[12];					// of each texture
	idVec4 colors[3];						// diffuse, specular, emissive: the stage colours, clamped as the interactions clamp them
	idVec4 matrices[GPU_SCENE_TEXTURES][2]; // the S and T rows of each texture's stage matrix
	idVec4 alphaTest;						// x the reference, y the alpha stage's colour alpha
};
static_assert( sizeof( gpuSceneMaterial_t ) == 336 );

// A light stage as include/rtLighting.hlsli reads it, in world space; projection and falloff are the backend's views
// on the GPU, beside the record shared code sends their textureHandle_t (gpuSceneLightWrite_t).
struct gpuSceneLight_t {
	static constexpr uint32 LIGHT_SHADOWS = 1u << 0;  // LightCastsShadows
	static constexpr uint32 LIGHT_AMBIENT = 1u << 1;  // interactionAmbient's fixed direction, no shadows
	static constexpr uint32 LIGHT_SPECTRUM = 1u << 2; // lights only the surfaces of its spectrum

	idVec4 origin;	   // xyz globalLightOrigin
	idVec4 project[4]; // the S, T and Q planes of the projection, the stage's texture matrix baked in; the falloff's S
	idVec4 color;	   // r_lightScale times the stage's colour: RB_RenderInteractions' lightColor, in gamma
	idVec4 boundsMin;  // globalLightBounds; w the light's index in the world, its low 16 bits: the noise of its shadow rays
	idVec4 boundsMax;
	uint32 projection;
	uint32 falloff;
	uint32 flags;		 // LIGHT_*
	float emitterRadius; // of the disk at origin that emits (R_LightEmitterRadius); 0 a point
};
static_assert( sizeof( gpuSceneLight_t ) == 144 );

// R22: how a view finds its lights by pixel (include/lightClusters.hlsli). Tiles of TILE pixels of the viewport by
// SLICES of the view's depth; a cluster is `words` uint32 of bits, one per light of the table, in its order.
struct lightClusterGrid_t {
	static constexpr int TILE = 64;
	static constexpr int SLICES = 24;			// slice i begins at nearDepth x ( FAR_DEPTH / nearDepth )^( i / SLICES )
	static constexpr float FAR_DEPTH = 8192.0f; // the last slice has what is beyond, the first what is before nearDepth
	static constexpr int MAX_LIGHTS = 4096;		// the lights past it are in no cluster
	int tilesX = 0;
	int tilesY = 0;
	int words = 0;
	int numLights = 0;
	float nearDepth = 0.0f;
	[[nodiscard]] int Clusters() const { return tilesX * tilesY * SLICES; }
	[[nodiscard]] uint64 Bytes() const { return static_cast<uint64>( Clusters() ) * words * 4; }
};

[[nodiscard]] inline lightClusterGrid_t R_LightClusterGrid( int width, int height, int numLights, float nearDepth ) {
	lightClusterGrid_t grid;
	grid.tilesX = ( width + lightClusterGrid_t::TILE - 1 ) / lightClusterGrid_t::TILE;
	grid.tilesY = ( height + lightClusterGrid_t::TILE - 1 ) / lightClusterGrid_t::TILE;
	grid.numLights = Min( numLights, lightClusterGrid_t::MAX_LIGHTS );
	grid.words = Max( 1, ( grid.numLights + 31 ) / 32 );
	grid.nearDepth = nearDepth;
	return grid;
}

struct gpuSceneLightWrite_t {
	gpuSceneLight_t light;
	const idMaterial * material; // the light's: EnsureNotPurged
	idImage * images[2];		 // projection, falloff
	textureHandle_t textures[2]; // filled by the back end
};

// A geometry record of this frame.
struct gpuSceneWrite_t {
	int index;
	gpuSceneGeometry_t record;
};

// A material record of this frame: its images become textures on the main thread.
struct gpuSceneMaterialWrite_t {
	int index;
	gpuSceneMaterial_t record;
	const idMaterial * material; // EnsureNotPurged before its images are read
	idImage * images[GPU_SCENE_IMAGES];
	textureHandle_t textures[GPU_SCENE_IMAGES]; // filled by the back end
};

// A group of an entity's surfaces in this frame: its geometries cull and cast alike.
struct gpuSceneInstance_t {
	static constexpr uint32 MASK_VISIBLE = 1u << 0;		  // reflection and debug rays
	static constexpr uint32 MASK_SHADOW = 1u << 1;		  // shadow rays: every caster
	static constexpr uint32 MASK_SHADOW_GLOBAL = 1u << 2; // the shadow rays of a local surface: the casters that are not local
	// the same two for a view the sent update does not hold (a portal sky's, a far camera's: idGpuScene::FinishFrame)
	static constexpr uint32 MASK_AUX_SHADOW = 1u << 3;
	static constexpr uint32 MASK_AUX_SHADOW_GLOBAL = 1u << 4;

	static constexpr uint32 INST_DRAWN = 1u << 0; // the view draws it: no hull, not suppressed in the view
	static constexpr uint32 INST_SKINNED = 1u << 1;
	static constexpr uint32 INST_TWO_SIDED = 1u << 2;
	static constexpr uint32 INST_LOCAL = 1u << 3;					// MF_NOSELFSHADOW surfaces
	static constexpr uint32 INST_WEAPON = 1u << 4;					// weaponDepthHack
	static constexpr uint32 INST_DEPTH_HACK = 1u << 5;				// modelDepthHack, in depthHack
	static constexpr uint32 INST_NO_SELF_SHADOW = 1u << 6;			// the entity's noSelfShadow
	static constexpr uint32 INST_NO_SHADOW = 1u << 7;				// casts none in this view
	static constexpr uint32 INST_NO_DYNAMIC_INTERACTIONS = 1u << 8; // the entity's noDynamicInteractions
	static constexpr uint32 INST_FRAME = 1u << 9;					// R27: a record of the frame's buffers: a BLAS of its own, built anew

	float transform[3][4]; // object to world, the rows of the drawn model matrix
	float previous[3][4];  // of the frame before as the G-buffer's motion takes it; transform when not drawn then
	float boundsMin[3];	   // of its geometries, in object space; a skinned one's are the entity's reference bounds
	float boundsMax[3];
	uint32 flags; // INST_*
	float depthHack;
	uint32 firstGeometry;
	uint32 numGeometries;
	uint32 mask;				  // MASK_*; 0: no ray meets it, and it is after every instance one does
	uint32 skinnedVerts;		  // a skinned instance: the vertices of its geometries, else 0
	uint64 blasKey;				  // equal keys, equal positions and opacity: one BLAS; 0 a skinned or frame one of its own
	vertCacheHandle_t jointCache; // skinned: this frame's joints
	int numJoints;
	bufferHandle_t jointBuffer; // filled by the back end from jointCache
	int jointOffset;
};

// An instance as the GPU holds it, in the frame's order.
struct gpuSceneInstanceRecord_t {
	float transform[3][4];
	float previous[3][4];
	float boundsMin[3];
	uint32 firstGeometry;
	float boundsMax[3];
	uint32 numGeometries;
	uint32 flags;
	float depthHack;
	uint32 unused[2];
};
static_assert( sizeof( gpuSceneInstanceRecord_t ) == 144 );

[[nodiscard]] inline gpuSceneInstanceRecord_t GpuScene_InstanceRecord( const gpuSceneInstance_t & instance ) {
	gpuSceneInstanceRecord_t record = {};
	memcpy( record.transform, instance.transform, sizeof( record.transform ) );
	memcpy( record.previous, instance.previous, sizeof( record.previous ) );
	memcpy( record.boundsMin, instance.boundsMin, sizeof( record.boundsMin ) );
	memcpy( record.boundsMax, instance.boundsMax, sizeof( record.boundsMax ) );
	record.firstGeometry = instance.firstGeometry;
	record.numGeometries = instance.numGeometries;
	record.flags = instance.flags;
	record.depthHack = instance.depthHack;
	return record;
}

// A view entity as the programs that draw from the tables read it (include/sceneDraw.hlsli): the matrices the other
// programs of the view get as parms, to the bit, so a depth-equal pass lands on the depth these draws wrote.
struct gpuSceneSpace_t {
	static constexpr uint32 SPACE_WEAPON = 1u << 0; // drawn under the weapon's depth hack

	idVec4 mvp[4];	   // with the view's jitter
	idVec4 model[3];   // the rows of the model matrix
	idVec4 prevMvp[3]; // x, y and w of the frame before, with this frame's jitter
	uint32 flags;	   // SPACE_*
	uint32 unused[3];
};
static_assert( sizeof( gpuSceneSpace_t ) == 176 );

// A draw surface of a view by the records: its viewDef_t::sceneSpaces entry, its material record + 1 and what the
// G-buffer's id gets (R14); material 0 is a surface the tables do not hold, drawn with parms.
struct gpuSceneDraw_t {
	static constexpr uint32 MATERIAL_BITS = 20;	   // of the constant a draw sends: the material records it can name
	static constexpr uint32 ID_RECORD_BITS = 24;   // of the id: the geometry record + 1
	static constexpr uint32 ID_FORWARD = 1u << 25; // lit by the interactions only: MAT_FORWARD, a spectrum, a depth hack, no interactions, no lighting
	static constexpr uint32 ID_NO_FOG = 1u << 26;  // fogged by draws only: no lighting, a spectrum, the weapon, a depth hack, no interactions
	// the material record a draw's constant names, as sceneDraw.hlsli reads it
	static constexpr uint32 MaterialOf( uint32 constant ) { return constant & ( ( 1u << MATERIAL_BITS ) - 1 ); }
	uint32 space;
	uint32 material;
	uint32 id;
	float bounds[2][3]; // the surface's in its model, for the GPU's culling (R25); min above max: never culled
};

// R26: a geometry of a skinned instance the frame traces, in the order of the instances and their geometries.
struct gpuSceneSkin_t {
	uint32 vertexOffset; // bytes into the static vertex buffer: idDrawVert
	uint32 numVerts;
	vertCacheHandle_t jointCache;
	int prevJointRow; // R_SetupDrawSurfJoints'
};

// Slots the frame's gathers built, for r_rtStats.
struct gpuSceneBuilds_t {
	int built = 0;			 // slots built again
	int refreshed = 0;		 // slots of which only the material records that follow the time were made again
	int kept = 0;			 // slots of a material that is not constant that stood: every frame they were built before
	uint32 microseconds = 0; // BuildSlot's and RefreshSlot's
};

// Plan D: an image the frame's instances read, and the texture coordinates a pixel spans on it at least (0 every
// level). The back end asks for the levels under the view's LOD bias.
struct gpuSceneWant_t {
	idImage * image;
	float span;
};

// What a frame sends (frame memory; the back end fills the textures and joint buffers).
struct gpuSceneFrame_t {
	uint32 sceneId;			  // of the render world's scene
	uint32 sequence;		  // one more per gather of the scene
	uint32 base;			  // the update the writes follow: the last one of the frame before
	bool full;				  // every slot was dropped: the writes are the whole scene
	bool trace;				  // the view traces: the acceleration structures are built
	int staticGeneration;	  // idVertexCache's: the static buffers the offsets point into
	int geometryCapacity;	  // records the buffer holds; it only grows
	gpuSceneWrite_t * writes; // in index order
	int numWrites;
	int materialCapacity;					  // material records the buffer holds; it only grows
	gpuSceneMaterialWrite_t * materialWrites; // in index order
	int numMaterialWrites;
	gpuSceneInstance_t * instances;
	int numInstances;
	int numAuxInstances;	// of them, the casters of another view of the frame (FinishFrame), for r_rtStats
	gpuSceneSkin_t * skins; // of the skinned instances that a ray meets
	int numSkins;
	int numGeometries;			   // records in live slots, for r_rtStats
	int numMaterials;			   // material records in use, for r_rtStats
	gpuSceneLightWrite_t * lights; // all of the frame's
	int numLights;
	uint32 gatherMicroseconds; // what the frame's gathers up to this one took on the front end's thread, for r_rtStats
	gpuSceneBuilds_t builds;
	gpuSceneWant_t * wants; // of this gather's instances, an image once
	int numWants;
};

// What UpdateGpuScene gets: the frame with its static buffers and the frame's vertex cache (R27).
struct gpuSceneUpdate_t {
	const gpuSceneFrame_t * frame;
	bufferHandle_t staticVertexBuffer;
	bufferHandle_t staticIndexBuffer;
	bufferHandle_t frameVertexBuffer = bufferHandle_t::NONE;
	bufferHandle_t frameIndexBuffer = bufferHandle_t::NONE;
};

// What the backend made of an update's acceleration structures, for r_rtStats.
// Why the backend refused an update (R15), for r_rtStats.
enum class gpuSceneRefusal_t {
	NONE,
	DEVICE_LOST,
	NOTHING_HELD, // a delta while the backend holds no scene: after a refusal, before the first full one
	OTHER_SCENE,
	GAP,			   // its writes do not follow the update applied last
	STATIC_BUFFERS,	   // another generation of the static vertex cache
	TEXTURE_DESTROYED, // a SAMPLED texture that a held record views
	NO_MEMORY,
};
[[nodiscard]] constexpr const char * GpuScene_RefusalName( gpuSceneRefusal_t refusal ) {
	constexpr const char * names[] = { "none", "device lost", "no scene held", "another scene", "a gap", "new static buffers", "a texture destroyed", "no memory" };
	return names[static_cast<int>( refusal )];
}

struct gpuSceneStats_t {
	gpuSceneRefusal_t refusal = gpuSceneRefusal_t::NONE;
	bool traceable = false; // the structures of the update stand: the frame's passes and draws may trace
	int tlasInstances = 0;
	int waiting = 0;   // instances left out: their BLAS waits (the build budget, a buffer, a key)
	int lacking = 0;   // of those, what the last full update could not build either
	int blas = 0;	   // static BLAS kept, one per distinct model
	int built = 0;	   // static BLAS built this frame
	int compacted = 0; // static BLAS copied at their compacted size this frame
	int skinned = 0;   // skinned instances, skinned every frame
	int refitted = 0;  // of those, the BLAS refitted, not built again
	int skinnedVerts = 0;
	int frame = 0; // R27: instances of the frame's geometry, built every frame
	int frameVerts = 0;
	uint64 blasBytes = 0;  // of the static BLAS
	uint64 frameBytes = 0; // the TLAS, the skinned and frame BLAS, the scratch
};

// The instance a record of a slot belongs to: what is drawn before what only casts, in each the one-sided before
// the two-sided, in each of those the local ones last.
constexpr int GPU_SCENE_GROUPS = 8;
[[nodiscard]] constexpr int GpuScene_Group( uint32 flags ) {
	return ( ( flags & gpuSceneGeometry_t::GEO_SHADOW_ONLY ) != 0 ? 4 : 0 ) | ( ( flags & gpuSceneGeometry_t::GEO_TWO_SIDED ) != 0 ? 2 : 0 )
		| ( ( flags & gpuSceneGeometry_t::GEO_NO_SELF_SHADOW ) != 0 ? 1 : 0 );
}

// An entity with noShadow casts nothing; a local group's shadows do not fall on local surfaces; what only casts, and
// all of an entity the view does not draw (visible false), meets shadow rays alone. 0: no ray meets it.
[[nodiscard]] constexpr uint32 GpuScene_InstanceMask( int group, bool castsShadows, bool visible ) {
	const uint32 shadows = gpuSceneInstance_t::MASK_SHADOW | ( ( group & 1 ) != 0 ? 0 : gpuSceneInstance_t::MASK_SHADOW_GLOBAL );
	return ( ( visible && ( group & 4 ) == 0 ) ? gpuSceneInstance_t::MASK_VISIBLE : 0 ) | ( castsShadows ? shadows : 0 );
}

struct gpuSceneGroups_t {
	int count[GPU_SCENE_GROUPS] = {}; // records of each group, one after another
	int skinnedVerts[GPU_SCENE_GROUPS] = {};
};

// A slot's records in the order of its instances, each group keeping its order and counting its skinned vertices
// from 0.
[[nodiscard]] inline gpuSceneGroups_t GpuScene_OrderByGroup( std::span<gpuSceneWrite_t> writes ) {
	std::stable_sort( writes.begin(), writes.end(), []( const gpuSceneWrite_t & a, const gpuSceneWrite_t & b ) {
		return GpuScene_Group( a.record.flags ) < GpuScene_Group( b.record.flags );
	} );
	gpuSceneGroups_t groups;
	for ( gpuSceneWrite_t & write : writes ) {
		gpuSceneGeometry_t & record = write.record;
		const int group = GpuScene_Group( record.flags );
		record.skinnedOffset = static_cast<uint32>( groups.skinnedVerts[group] * SKINNED_VERT_BYTES );
		groups.skinnedVerts[group] += ( record.flags & gpuSceneGeometry_t::GEO_SKINNED ) != 0 ? static_cast<int>( record.numVerts ) : 0;
		groups.count[group]++;
	}
	return groups;
}

// The key of a static BLAS of these records: their positions and what the BLAS holds opaque. Never 0, a skinned one's.
[[nodiscard]] inline uint64 GpuScene_BlasKey( std::span<const gpuSceneWrite_t> writes ) {
	uint64 key = 0xcbf29ce484222325ull;
	const auto hash = [&key]( uint32 value ) {
		for ( int i = 0; i < 4; i++ ) {
			key ^= ( value >> ( i * 8 ) ) & 0xff;
			key *= 0x100000001b3ull;
		}
	};
	for ( const gpuSceneWrite_t & write : writes ) {
		const gpuSceneGeometry_t & record = write.record;
		hash( record.vertexOffset );
		hash( record.indexOffset );
		hash( record.numIndexes );
		hash( record.numVerts );
		hash( record.flags & ( gpuSceneGeometry_t::GEO_OPAQUE | gpuSceneGeometry_t::GEO_CASTS_SHADOW ) );
	}
	return key | 1;
}

// The casters of another gather of the frame join the update under the aux masks. One the update holds (by
// firstGeometry: its own BLAS must not be built twice at once) takes the bits, any other joins undrawn. Returns how many changed.
[[nodiscard]] inline int GpuScene_MergeAux( idList<gpuSceneInstance_t> & instances, std::span<const gpuSceneInstance_t> other ) {
	idHashIndex byGeometry( 1024, Max( 1024, instances.Num() ) );
	for ( int i = 0; i < instances.Num(); i++ ) {
		byGeometry.Add( static_cast<int>( instances[i].firstGeometry ), i );
	}
	int changed = 0;
	for ( gpuSceneInstance_t instance : other ) {
		instance.mask = ( ( instance.mask & gpuSceneInstance_t::MASK_SHADOW ) != 0 ? gpuSceneInstance_t::MASK_AUX_SHADOW : 0 )
			| ( ( instance.mask & gpuSceneInstance_t::MASK_SHADOW_GLOBAL ) != 0 ? gpuSceneInstance_t::MASK_AUX_SHADOW_GLOBAL : 0 );
		if ( instance.mask == 0 ) {
			continue;
		}
		const int key = static_cast<int>( instance.firstGeometry );
		int held = byGeometry.First( key );
		while ( held != -1 && instances[held].firstGeometry != instance.firstGeometry ) {
			held = byGeometry.Next( held );
		}
		if ( held != -1 ) {
			changed += ( ( instances[held].mask | instance.mask ) != instances[held].mask ) ? 1 : 0;
			instances[held].mask |= instance.mask;
			continue;
		}
		instance.flags &= ~gpuSceneInstance_t::INST_DRAWN;
		byGeometry.Add( key, instances.Num() );
		instances.Append( instance );
		changed++;
	}
	return changed;
}

// A light whose own area the view cannot reach (a closed door) is left out: the scene holds none of that area's
// walls, and the faces toward a light are what stops its rays. lightArea -1: its centre lies in no area.
[[nodiscard]] inline bool GpuScene_LightReaches( int lightArea, const bool * connectedAreas ) {
	return lightArea < 0 || connectedAreas == nullptr || connectedAreas[lightArea];
}

// The radius of a light's emitter in units: its light_size, else 2 % of its reach kept within 2 .. 10; times
// r_rtLightSize.
[[nodiscard]] inline float GpuScene_EmitterRadius( float lightSize, float reach, float scale ) {
	return scale * ( ( lightSize > 0.0f ) ? lightSize : idMath::ClampFloat( 2.0f, 10.0f, 0.02f * reach ) );
}

// Which refused updates ask the front end for a full one: a scene's first and a refused full one. The deltas gathered
// before the front end saw the request are refused too; asking again would send a second full update.
struct gpuSceneRecovery_t {
	uint32 awaiting = 0; // the scene whose full update is asked for and not applied yet

	[[nodiscard]] bool Asks( uint32 sceneId, bool full, bool applied ) {
		if ( applied ) {
			awaiting = ( full && awaiting == sceneId ) ? 0 : awaiting;
			return false;
		}
		if ( !full && awaiting == sceneId ) {
			return false;
		}
		awaiting = sceneId;
		return true;
	}
};

// Whether a frame traces every caster: not while what its scene's full update could not build still waits, for at
// most LIMIT gathers. From then on those instances only lack their own shadows, as one that joins a delta does.
struct gpuSceneSettle_t {
	static constexpr uint32 LIMIT = 60; // gathers after the full update
	enum class state_t {
		TRACES,
		WAITS,
		GIVES_UP
	}; // GIVES_UP: the first update past the limit, which traces
	uint32 fullSequence = 0;
	bool gaveUp = false;

	// After an applied update; lacking its gpuSceneStats_t's.
	[[nodiscard]] state_t After( uint32 sequence, bool full, int lacking ) {
		if ( full ) {
			fullSequence = sequence;
			gaveUp = false;
		}
		if ( lacking == 0 ) {
			return state_t::TRACES;
		}
		if ( sequence - fullSequence < LIMIT ) {
			return state_t::WAITS;
		}
		const bool first = !gaveUp;
		gaveUp = true;
		return first ? state_t::GIVES_UP : state_t::TRACES;
	}
};

// First fit over [0, capacity), free ranges sorted and merged. A failed fit grows the capacity (at least double).
class idGpuSceneRanges {
public:
	[[nodiscard]] int Allocate( int count );
	void Free( int first, int count );
	void Clear() {
		free.Clear();
		capacity = 0;
		used = 0;
	}
	[[nodiscard]] int Capacity() const { return capacity; }
	[[nodiscard]] int Used() const { return used; }
	[[nodiscard]] int NumFreeRanges() const { return free.Num(); }

private:
	struct range_t {
		int first;
		int count;
	};
	idList<range_t> free; // sorted by first, never adjacent
	int capacity = 0;
	int used = 0;
};

inline int idGpuSceneRanges::Allocate( int count ) {
	assert( count > 0 );
	for ( int i = 0; i < free.Num(); i++ ) {
		range_t & range = free[i];
		if ( range.count >= count ) {
			const int first = range.first;
			range.first += count;
			range.count -= count;
			if ( range.count == 0 ) {
				free.RemoveIndex( i );
			}
			used += count;
			return first;
		}
	}
	// a free range at the end grows into the new capacity
	int first = capacity;
	if ( free.Num() > 0 && free[free.Num() - 1].first + free[free.Num() - 1].count == capacity ) {
		first = free[free.Num() - 1].first;
		free.RemoveIndex( free.Num() - 1 );
	}
	const int grown = Max( Max( capacity * 2, 1024 ), first + count );
	if ( first + count < grown ) {
		free.Append( { first + count, grown - first - count } );
	}
	capacity = grown;
	used += count;
	return first;
}

inline void idGpuSceneRanges::Free( int first, int count ) {
	if ( count <= 0 ) {
		return;
	}
	assert( first >= 0 && first + count <= capacity );
	int at = 0;
	while ( at < free.Num() && free[at].first < first ) {
		at++;
	}
	free.Insert( { first, count }, at );
	used -= count;
	if ( at + 1 < free.Num() && free[at].first + free[at].count == free[at + 1].first ) {
		free[at].count += free[at + 1].count;
		free.RemoveIndex( at + 1 );
	}
	if ( at > 0 && free[at - 1].first + free[at - 1].count == free[at].first ) {
		free[at - 1].count += free[at].count;
		free.RemoveIndex( at );
	}
}

// One per render world, on the front end's thread.
class idGpuScene {
public:
	idGpuScene();
	// A view after R_AddModels: its update into frame memory and view.gpuScene. A view of the same frame that
	// gathers the same (the second eye) gets the same update.
	void Gather( idRenderWorldLocal & world, viewDef_t & view );
	// The sorted draw surfaces of a view by the records (viewDef_t::sceneDraws, sceneSpaces): those of the opaque and
	// plainly perforated surfaces the frame's last gather, the view's, holds. Any other view gets none.
	void MapDraws( viewDef_t & view );
	// After the frame's last view: the main view's update takes the casters of the world's other gathers of the
	// frame under the aux masks, and every write of the frame (R15). No other update of the frame is sent.
	void FinishFrame();
	void FreeEntity( int index ); // FreeEntityDef
	void Reset();				  // the next Gather sends a full update
	[[nodiscard]] uint32 Id() const { return id; }

private:
	struct slot_t {
		const idRenderModel * model = nullptr; // what the records were built from; nullptr none
		int modified = 0;					   // the entity's lastModifiedFrameNum then
		int firstGeometry = 0;
		int numGeometries = 0;
		gpuSceneGroups_t groups; // its records by instance
		idBounds bounds[GPU_SCENE_GROUPS];
		uint64 blasKey[GPU_SCENE_GROUPS] = {};
		bool animated = false;	  // a material that is not constant: built again when the entity's or the view's parms change
		bool timeVarying = false; // of them one whose stages change on their own (StagesVaryInTime): refreshed every frame
		bool timeHidden = false;  // a surface that follows the time is left out by its conditions: built every frame
		bool skinned = false;
		bool frame = false;	 // R27: a record of the frame's buffers, or a surface left out for room: built again every frame
		uint32 gathered = 0; // the gather that took it last: a skipped entity keeps a slot of an older model
	};
	// A gather of this frame, by the view it was made for.
	struct gather_t {
		const viewDef_t * view;
		gpuSceneFrame_t * out;
	};

	void BuildSlot( slot_t & slot, const idRenderEntityLocal & def, const idRenderModel & model, bool skinned );
	[[nodiscard]] bool RefreshSlot( const slot_t & slot, const idRenderEntityLocal & def );
	void FreeSlot( slot_t & slot );
	void Emit( const gpuSceneWrite_t & write ); // a write only when it differs from the held record
	// The record equal to this one, counted once more; a new one is a write of the frame.
	[[nodiscard]] int AcquireMaterial( gpuSceneMaterialWrite_t & write );
	void ReleaseMaterial( int index );
	void ReleaseMaterials( int firstGeometry, int numGeometries );
	void GatherLights( idRenderWorldLocal & world, const viewDef_t & view );
	void WantGeometry( int geometry, float footprint );
	void Want( idImage & image, float span );

	struct sent_t {
		gpuSceneGeometry_t record;
		bool valid = false;
	};
	struct material_t {
		gpuSceneMaterialWrite_t held; // what the GPU holds at its index
		int refs = 0;				  // geometries of live slots that name it; 0 free
		int hash = 0;
	};
	struct refresh_t {
		int geometry;
		gpuSceneMaterialWrite_t write;
	};

	idList<slot_t> slots; // by entityDef index
	idList<sent_t> sent;  // by geometry index: what the GPU holds since the last full update
	idGpuSceneRanges geometries;
	idList<gpuSceneWrite_t> writes;	  // this frame's so far, before the copy into frame memory
	idList<gpuSceneWrite_t> building; // BuildSlot's records before the slot knows how many it holds
	idList<refresh_t> refreshing;	  // RefreshSlot's before it knows that the slot stays
	idList<material_t> materials;
	idHashIndex materialHash;
	idList<int> freeMaterials;
	idList<int> owned;								// by geometry index: the material a live slot's geometry counts, or -1
	idList<gpuSceneMaterialWrite_t> materialWrites; // this frame's so far
	int numMaterials = 0;
	idBounds slotBounds[GPU_SCENE_GROUPS]; // BuildSlot's, of each group
	idList<gpuSceneInstance_t> instances;
	idList<gpuSceneInstance_t> untraced; // the gather's instances of mask 0, which go after the others
	idList<gpuSceneSkin_t> skins;
	idList<gpuSceneLightWrite_t> lights;
	idList<int> seen;						 // by slot: the gather it was last taken in
	idList<float> densities;				 // by geometry index: its surface's R_TriTexDensity, 0 every level
	idList<idBounds> surfaceBounds;			 // by geometry index: its surface's in its model
	idList<gpuSceneWant_t> wants;			 // the gather's so far
	idList<const viewEntity_t *> drawSpaces; // MapDraws': the view entities its draws name
	idHashIndex drawSpaceHash;
	idList<int> lightSeen;	  // by lightDef
	idList<gather_t> gathers; // of gatherFrame
	uint32 id;
	uint32 sequence = 0;
	uint32 frameBase = 0; // the sequence before gatherFrame's first gather
	int staticGeneration = -1;
	bool full = true;			// the next frame's first gather drops every slot
	bool fastPath = false;		// the interaction fast path, likewise
	bool pbrMaps = true;		// r_pbrMaps the records were built with
	bool frameGeometry = false; // r_sceneFrameGeometry (R27), likewise
	bool traces = false;		// the last gather's view traced
	uint32 samplerEpoch = 0;	// R_GpuSceneSamplersChanged's count the records were written at
	bool frameFull = false;		// a gather of gatherFrame did: its updates are full
	int gatherFrame = -1;
	uint32 frameGatherMicroseconds = 0;				 // of gatherFrame's gathers so far
	gpuSceneBuilds_t frameBuilds;					 // of gatherFrame's gathers so far
	float globalParms[MAX_GLOBAL_SHADER_PARMS] = {}; // of the last gather: a material may read them
	bool globalParmsHeld = false;
	int gatherCount = 0;
	uint32 frameFirstGather = 1; // gatherCount of gatherFrame's first gather
};

// The back end's half, on the main thread: textures and joints, then the backend; a failure asks for a full one.
// True: the frame may trace the scene, and the casters of its last full update have their structures (or gave up
// waiting for them, gpuSceneSettle_t). A frame that does not trace (gpuSceneFrame_t::trace) only fills the tables.
// The images got new samplers (r_lodBias, the filter cvars): the next gather of every scene is a full one.
void R_GpuSceneSamplersChanged();
// A parsed material lost its stages (a reload parses it again in place): the same.
void R_GpuSceneMaterialFreed();

// applied: the tables hold the frame, whether or not it may trace.
[[nodiscard]] bool RB_UpdateGpuScene( gpuSceneFrame_t & frame, bool & applied );
// Plan D: the levels the frame's instances read, after its records are sent.
void RB_GpuSceneWants( const gpuSceneFrame_t & frame, float viewLodBias );
