// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../idlib/precompiled.h"

#include <algorithm>
#include <atomic>

#include "tr_local.h"
#include "Model_local.h"

idCVar r_rtStats( "r_rtStats", "0", CVAR_RENDERER | CVAR_BOOL, "prints the GPU scene of the ray traced passes once a second (and builds it)" );
idCVar r_sceneFrameGeometry( "r_sceneFrameGeometry", "1", CVAR_RENDERER | CVAR_BOOL,
	"the GPU scene holds geometry of the frame's vertex cache (R27): models skinned on the CPU, liquids, models without static buffers cast traced shadows and show in reflections" );

// The scene whose last update the back end could not apply: its next Gather sends a full one.
static std::atomic<uint32> gpuSceneLost = 0;
static std::atomic<uint32> gpuSceneSamplerEpoch = 0;

void R_GpuSceneSamplersChanged() {
	gpuSceneSamplerEpoch++;
}

bool R_StageNeedsForwardLight( const shaderStage_t & stage, bool bump, bool diffuse, bool specular ) {
	switch ( stage.lighting ) {
		case SL_BUMP:	  return bump;
		case SL_DIFFUSE:  return diffuse || stage.vertexColor != SVC_IGNORE;
		case SL_SPECULAR: return specular || stage.vertexColor != SVC_IGNORE;
		default:		  return false;
	}
}

void R_GpuSceneMaterialFreed() {
	gpuSceneSamplerEpoch++;
}

/*
================================================================================================

idGpuScene: the front end

================================================================================================
*/

static uint32 gpuSceneNextId = 1;

idGpuScene::idGpuScene() : id( gpuSceneNextId++ ) {
}

void idGpuScene::Reset() {
	full = true;
}

// FNV-1a over what makes two material records one.
static int R_GpuSceneMaterialKey( const gpuSceneMaterialWrite_t & write ) {
	uint32 key = 2166136261u;
	const auto hash = [&key]( const void * data, size_t bytes ) {
		for ( size_t i = 0; i < bytes; i++ ) {
			key = ( key ^ static_cast<const byte *>( data )[i] ) * 16777619u;
		}
	};
	hash( &write.record, sizeof( write.record ) );
	hash( write.images, sizeof( write.images ) );
	hash( &write.material, sizeof( write.material ) );
	return static_cast<int>( key & 0x7fffffff );
}

static bool R_GpuSceneSameMaterial( const gpuSceneMaterialWrite_t & a, const gpuSceneMaterialWrite_t & b ) {
	return a.material == b.material && memcmp( a.images, b.images, sizeof( a.images ) ) == 0 && memcmp( &a.record, &b.record, sizeof( a.record ) ) == 0;
}

int idGpuScene::AcquireMaterial( gpuSceneMaterialWrite_t & write ) {
	const int key = R_GpuSceneMaterialKey( write );
	for ( int i = materialHash.First( key ); i >= 0; i = materialHash.Next( i ) ) {
		material_t & held = materials[i];
		if ( held.refs > 0 && R_GpuSceneSameMaterial( held.held, write ) ) {
			held.refs++;
			return i;
		}
	}
	int index = materials.Num();
	if ( freeMaterials.Num() > 0 ) {
		index = freeMaterials[freeMaterials.Num() - 1];
		freeMaterials.SetNum( freeMaterials.Num() - 1 );
	} else {
		materials.Append( material_t() );
	}
	write.index = index;
	material_t & held = materials[index];
	held.held = write;
	held.refs = 1;
	held.hash = key;
	materialHash.Add( key, index );
	materialWrites.Append( write );
	numMaterials++;
	return index;
}

void idGpuScene::ReleaseMaterial( int index ) {
	material_t & held = materials[index];
	assert( held.refs > 0 );
	if ( --held.refs == 0 ) {
		materialHash.Remove( held.hash, index );
		freeMaterials.Append( index );
		numMaterials--;
	}
}

void idGpuScene::ReleaseMaterials( int firstGeometry, int numGeometries ) {
	for ( int i = firstGeometry; i < firstGeometry + numGeometries && i < owned.Num(); i++ ) {
		if ( owned[i] >= 0 ) {
			ReleaseMaterial( owned[i] );
			owned[i] = -1;
		}
	}
}

void idGpuScene::FreeSlot( slot_t & slot ) {
	ReleaseMaterials( slot.firstGeometry, slot.numGeometries );
	geometries.Free( slot.firstGeometry, slot.numGeometries );
	slot = slot_t();
}

void idGpuScene::FreeEntity( int index ) {
	if ( index >= 0 && index < slots.Num() ) {
		FreeSlot( slots[index] );
	}
}

// Static; with R27 also in this frame's vertex cache, or to be put there from the surface's own copy.
static bool R_GpuSceneCached( vertCacheHandle_t cache, const void * data, bool frame ) {
	return idVertexCache::CacheIsStatic( cache ) || ( frame && ( vertexCache.CacheIsCurrent( cache ) || data != nullptr ) );
}

// A surface the scene holds: vertex cache geometry, static or the frame's, of a drawn, not translucent and not
// deformed material, or of a hull: a material that draws nothing and casts (forceShadows without a stage).
static bool R_GpuSceneSurface( const modelSurface_t & surf, const idMaterial * shader, bool hull, bool frame ) {
	const srfTriangles_t * tri = surf.geometry;
	if ( shader == nullptr || tri == nullptr || tri->numIndexes <= 0 || tri->numVerts <= 0 ) {
		return false;
	}
	if ( !R_GpuSceneCached( tri->ambientCache, tri->verts, frame ) || !R_GpuSceneCached( tri->indexCache, tri->indexes, frame ) ) {
		return false;
	}
	if ( hull ) {
		return shader->SurfaceCastsShadow();
	}
	return shader->IsDrawn() && shader->Coverage() != MC_TRANSLUCENT && shader->Deform() == DFRM_NONE && !shader->IsPortalSky();
}

// A stage that samples one plain texture with the surface's own texture coordinates.
static bool R_GpuScenePlainStage( const shaderStage_t & stage, const float * regs ) {
	return regs[stage.conditionRegister] != 0.0f && stage.texture.image != nullptr && stage.texture.cinematic == nullptr
		&& stage.texture.dynamic == DI_STATIC && stage.texture.texgen == TG_EXPLICIT && stage.newStage == nullptr;
}

// The depth pass, like the front end, draws nothing of a surface whose stages are all conditioned off (the wings
// of a dead wraith).
static bool R_GpuSceneStagesOff( const idMaterial & shader, const float * regs ) {
	for ( int i = 0; i < shader.GetNumStages(); i++ ) {
		if ( regs[shader.GetStage( i )->conditionRegister] != 0.0f ) {
			return false;
		}
	}
	return true;
}

// The record of one surface's material: the stages RB_RenderInteractions reads, an unlit stage that adds or replaces
// as the emissive and the alpha-tested one, with the depth pass's choice of the fast path. solid: a perforated one
// the depth pass draws whole.
static void R_GpuSceneMaterial( const idMaterial & shader, const float * regs, gpuSceneMaterialWrite_t & write, bool & solid ) {
	gpuSceneMaterial_t & record = write.record;
	const cullType_t cull = shader.GetCullType();
	record.flags = ( cull == CT_TWO_SIDED ? gpuSceneMaterial_t::MAT_TWO_SIDED : 0 ) | ( cull == CT_BACK_SIDED ? gpuSceneMaterial_t::MAT_BACK_SIDED : 0 )
		| ( shader.TestMaterialFlag( MF_POLYGONOFFSET ) ? gpuSceneMaterial_t::MAT_POLYGON_OFFSET : 0 );
	record.polygonOffset = shader.TestMaterialFlag( MF_POLYGONOFFSET ) ? shader.GetPolygonOffset() : 0.0f;
	record.spectrum = shader.Spectrum();
	const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	for ( int t = 0; t < GPU_SCENE_TEXTURES; t++ ) {
		record.matrices[t][0].Set( 1.0f, 0.0f, 0.0f, 0.0f );
		record.matrices[t][1].Set( 0.0f, 1.0f, 0.0f, 0.0f );
	}
	write.images[static_cast<int>( gpuSceneTexture_t::BUMP )] = globalImages->flatNormalMap;

	bool found[GPU_SCENE_TEXTURES] = {};
	// the fast path is one group without a vertex colour (idMaterial::SetFastPathImages)
	const bool fastPath = ( shader.GetFastPathBumpImage() != nullptr && !r_skipInteractionFastPath.GetBool() );
	if ( fastPath ) {
		write.images[static_cast<int>( gpuSceneTexture_t::BUMP )] = shader.GetFastPathBumpImage();
		write.images[static_cast<int>( gpuSceneTexture_t::DIFFUSE )] = shader.GetFastPathDiffuseImage();
		write.images[static_cast<int>( gpuSceneTexture_t::SPECULAR )] = shader.GetFastPathSpecularImage();
		record.colors[0].Set( 1.0f, 1.0f, 1.0f, 1.0f );
		record.colors[1] = ( shader.GetFastPathSpecularImage() != nullptr ) ? idVec4( 1.0f, 1.0f, 1.0f, 1.0f ) : vec4_zero;
		found[static_cast<int>( gpuSceneTexture_t::BUMP )] = true;
		found[static_cast<int>( gpuSceneTexture_t::DIFFUSE )] = true;
		found[static_cast<int>( gpuSceneTexture_t::SPECULAR )] = true;
	}

	const bool perforated = ( shader.Coverage() == MC_PERFORATED );
	int alphaStages = 0;
	bool alphaPlain = false;
	for ( int i = 0; i < shader.GetNumStages(); i++ ) {
		const shaderStage_t & stage = *shader.GetStage( i );
		if ( regs[stage.conditionRegister] == 0.0f || stage.texture.image == nullptr ) {
			continue;
		}
		if ( !fastPath && R_StageNeedsForwardLight( stage, found[static_cast<int>( gpuSceneTexture_t::BUMP )], found[static_cast<int>( gpuSceneTexture_t::DIFFUSE )], found[static_cast<int>( gpuSceneTexture_t::SPECULAR )] ) ) {
			record.flags |= gpuSceneMaterial_t::MAT_FORWARD;
		}
		gpuSceneTexture_t texture = gpuSceneTexture_t::COUNT;
		idVec4 * color = nullptr;
		switch ( stage.lighting ) {
			case SL_BUMP: texture = gpuSceneTexture_t::BUMP; break;
			case SL_DIFFUSE:
				texture = gpuSceneTexture_t::DIFFUSE;
				color = &record.colors[0];
				break;
			case SL_SPECULAR:
				texture = gpuSceneTexture_t::SPECULAR;
				color = &record.colors[1];
				break;
			case SL_AMBIENT: {
				const uint64 blend = stage.drawStateBits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS );
				if ( R_GpuScenePlainStage( stage, regs ) && ( blend == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO ) || blend == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE ) ) ) {
					texture = gpuSceneTexture_t::EMISSIVE;
					color = &record.colors[2];
				}
				break;
			}
			default:
				break;
		}
		const int t = static_cast<int>( texture );
		if ( texture != gpuSceneTexture_t::COUNT && !found[t] ) {
			found[t] = true;
			write.images[t] = stage.texture.image;
			RB_SetupInteractionStage( &stage, regs, white, record.matrices[t], color != nullptr ? color->ToFloatPtr() : nullptr );
		}
		// the depth pass draws every enabled alpha-tested stage: a later one of the same image, matrix and colour alpha
		// lowers the reference (a monster's two burn stages), another image is left out
		const int alpha = static_cast<int>( gpuSceneTexture_t::ALPHA );
		if ( perforated && stage.hasAlphaTest ) {
			idVec4 matrix[2];
			RB_SetupInteractionStage( &stage, regs, white, matrix, nullptr );
			const float reference = regs[stage.alphaTestRegister];
			const float scale = regs[stage.color.registers[3]];
			alphaStages++;
			alphaPlain = R_GpuScenePlainStage( stage, regs ) && scale > 0.0f && stage.privatePolygonOffset == 0.0f;
			if ( !found[alpha] ) {
				found[alpha] = true;
				write.images[alpha] = stage.texture.image;
				record.matrices[alpha][0] = matrix[0];
				record.matrices[alpha][1] = matrix[1];
				record.alphaTest.Set( reference, scale, 0.0f, 0.0f );
			} else if ( write.images[alpha] == stage.texture.image && matrix[0] == record.matrices[alpha][0]
				&& matrix[1] == record.matrices[alpha][1] && scale == record.alphaTest.y ) {
				record.alphaTest.x = Min( record.alphaTest.x, reference );
			}
		}
	}
	// its own maps, as the raster reads them (r_pbrMaps); r_parallax is asked at the draw
	if ( r_pbrMaps.GetBool() ) {
		const struct {
			materialExtraMap_t map;
			int image;
			uint32 flag;
		} maps[] = { { MXM_ROUGHNESS, GPU_SCENE_ROUGHNESS, gpuSceneMaterial_t::MAT_ROUGHNESS },
			{ MXM_METALNESS, GPU_SCENE_METALNESS, gpuSceneMaterial_t::MAT_METALNESS },
			{ MXM_OCCLUSION, GPU_SCENE_OCCLUSION, gpuSceneMaterial_t::MAT_OCCLUSION },
			{ MXM_HEIGHT, GPU_SCENE_HEIGHT, gpuSceneMaterial_t::MAT_HEIGHT } };
		for ( const auto & map : maps ) {
			if ( shader.GetExtraImage( map.map ) != nullptr ) {
				write.images[map.image] = shader.GetExtraImage( map.map );
				record.flags |= map.flag;
			}
		}
		record.parallaxScale = ( record.flags & gpuSceneMaterial_t::MAT_HEIGHT ) != 0 ? shader.GetParallaxScale() : 0.0f;
	}
	if ( alphaStages == 1 && alphaPlain ) {
		record.flags |= gpuSceneMaterial_t::MAT_ALPHA_TEST;
	}
	// without an enabled alpha-tested stage the depth pass draws the surface solid
	solid = perforated && !found[static_cast<int>( gpuSceneTexture_t::ALPHA )];
}

static int gpuSceneWantGather = 0; // of every scene: idImage::wantGather

// The fewest texture coordinates a unit of the vertex coordinates moves by through a stage matrix.
static float R_GpuSceneMatrixLeastScale( const idVec4 matrix[2] ) {
	const float a = matrix[0].x, b = matrix[0].y, c = matrix[1].x, d = matrix[1].y;
	const float sum = a * a + b * b + c * c + d * d;
	const float det = idMath::Fabs( a * d - b * c );
	const float larger = idMath::Sqrt( 0.5f * ( sum + idMath::Sqrt( Max( 0.0f, sum * sum - 4.0f * det * det ) ) ) );
	return ( larger > 0.0f ) ? det / larger : 0.0f;
}

// Plan D: what a geometry's material reads where a pixel spans footprint units of its model. A ray's alpha test
// of a perforated one takes the cone of its origin, which may be finer than the eye's there: every level.
void idGpuScene::WantGeometry( int geometry, float footprint ) {
	const int index = owned[geometry];
	if ( index < 0 ) {
		return;
	}
	const gpuSceneMaterialWrite_t & material = materials[index].held;
	const bool perforated = ( sent[geometry].record.flags & gpuSceneGeometry_t::GEO_OPAQUE ) == 0;
	for ( int t = 0; t < GPU_SCENE_IMAGES; t++ ) {
		idImage * image = material.images[t];
		if ( image == nullptr ) {
			continue;
		}
		const int row = ( t < GPU_SCENE_TEXTURES ) ? t : static_cast<int>( gpuSceneTexture_t::DIFFUSE );
		float span = densities[geometry] * footprint * R_GpuSceneMatrixLeastScale( material.record.matrices[row] );
		if ( perforated && t == static_cast<int>( gpuSceneTexture_t::ALPHA ) ) {
			span = 0.0f;
		}
		Want( *image, span );
	}
}

void idGpuScene::Want( idImage & image, float span ) {
	if ( image.wantGather != gpuSceneWantGather ) {
		image.wantGather = gpuSceneWantGather;
		image.wantIndex = wants.Num();
		wants.Append( { &image, span } );
	} else {
		wants[image.wantIndex].span = Min( wants[image.wantIndex].span, span );
	}
}

void idGpuScene::BuildSlot( slot_t & slot, const idRenderEntityLocal & def, const idRenderModel & model, bool skinned ) {
	slot.model = &model;
	slot.modified = def.lastModifiedFrameNum;
	slot.skinned = skinned;
	slot.animated = false;
	slot.timeVarying = false;
	slot.timeHidden = false;
	slot.frame = false;

	// the records first: the registers decide which surfaces are drawn, so how many the slot holds this frame
	building.SetNum( 0 );
	for ( idBounds & bounds : slotBounds ) {
		bounds.Clear();
	}
	float scratch[MAX_EXPRESSION_REGISTERS];
	float generated[MAX_ENTITY_SHADER_PARMS];
	const float * shaderParms = R_EntityShaderParms( def.parms, *tr.viewDef, generated );
	// a reference shader's colour becomes parms (R_EntityShaderParms), and may follow the time
	const bool referenceTime = ( def.parms.referenceShader != nullptr && def.parms.referenceShader->StagesVaryInTime() );
	for ( int i = 0; i < model.NumSurfaces(); i++ ) {
		const modelSurface_t & surf = *model.Surface( i );
		// what draws nothing is drawn under no skin either (R_AddSingleModel), and may still cast
		const bool hull = ( surf.shader != nullptr && !surf.shader->IsDrawn() );
		const idMaterial * shader = hull ? surf.shader : R_RemapShaderBySkin( surf.shader, def.parms.customSkin, def.parms.customShader );
		if ( !R_GpuSceneSurface( surf, shader, hull, frameGeometry ) ) {
			continue;
		}
		const float * regs = shader->ConstantRegisters();
		bool timed = false;
		if ( regs == nullptr ) {
			shader->EvaluateRegisters( scratch, shaderParms, tr.viewDef->renderView.shaderParms,
				tr.viewDef->renderView.time[def.parms.timeGroup] * 0.001f, def.parms.referenceSound );
			regs = scratch;
			slot.animated = true;
			timed = referenceTime || shader->StagesVaryInTime();
			slot.timeVarying = slot.timeVarying || timed;
		}
		if ( !hull && R_GpuSceneStagesOff( *shader, regs ) ) {
			slot.timeHidden = slot.timeHidden || timed;
			continue;
		}
		// R26 skins static vertices only
		srfTriangles_t & tri = *surf.geometry;
		if ( skinned && ( !idVertexCache::CacheIsStatic( tri.ambientCache ) || !idVertexCache::CacheIsStatic( tri.indexCache ) ) ) {
			continue;
		}
		// R27: what no view drew this frame goes into the frame's vertex cache now, as R_AddSingleModel puts it, while
		// half of the frame's memory stays for what comes after the gather (out of it is a fatal error)
		const int vertexBytes = ALIGN( tri.numVerts * static_cast<int>( sizeof( idDrawVert ) ), VERTEX_CACHE_ALIGN );
		const int indexBytes = ALIGN( tri.numIndexes * static_cast<int>( sizeof( triIndex_t ) ), INDEX_CACHE_ALIGN );
		const bool vertsHeld = vertexCache.CacheIsCurrent( tri.ambientCache );
		const bool indexesHeld = vertexCache.CacheIsCurrent( tri.indexCache );
		if ( ( !vertsHeld && vertexCache.FrameVertexRoom() - vertexBytes < VERTCACHE_VERTEX_MEMORY_PER_FRAME / 2 )
			|| ( !indexesHeld && vertexCache.FrameIndexRoom() - indexBytes < VERTCACHE_INDEX_MEMORY_PER_FRAME / 2 ) ) {
			slot.frame = true; // the next frame tries again
			continue;
		}
		if ( !vertsHeld ) {
			tri.ambientCache = vertexCache.AllocVertex( tri.verts, vertexBytes );
		}
		if ( !indexesHeld ) {
			tri.indexCache = vertexCache.AllocIndex( tri.indexes, indexBytes );
		}
		gpuSceneWrite_t & write = building.Alloc();
		memset( &write, 0, sizeof( write ) );

		gpuSceneGeometry_t & record = write.record;
		record.vertexOffset = static_cast<uint32>( idVertexCache::CacheOffset( tri.ambientCache ) );
		record.indexOffset = static_cast<uint32>( idVertexCache::CacheOffset( tri.indexCache ) );
		record.numIndexes = static_cast<uint32>( tri.numIndexes );
		record.numVerts = static_cast<uint32>( tri.numVerts );
		const bool subview = ( shader->GetSort() == static_cast<float>( SS_SUBVIEW ) );
		record.flags = ( shader->Coverage() != MC_PERFORATED ? gpuSceneGeometry_t::GEO_OPAQUE : 0 )
			| ( skinned ? gpuSceneGeometry_t::GEO_SKINNED : 0 )
			| ( shader->GetCullType() == CT_TWO_SIDED ? gpuSceneGeometry_t::GEO_TWO_SIDED : 0 )
			| ( ( shader->HasGui() || subview ) ? gpuSceneGeometry_t::GEO_NO_SHADING : 0 )
			| ( shader->SurfaceCastsShadow() ? gpuSceneGeometry_t::GEO_CASTS_SHADOW : 0 )
			| ( shader->TestMaterialFlag( MF_NOSELFSHADOW ) ? gpuSceneGeometry_t::GEO_NO_SELF_SHADOW : 0 )
			| ( hull ? gpuSceneGeometry_t::GEO_SHADOW_ONLY : 0 )
			| ( idVertexCache::CacheIsStatic( tri.ambientCache ) ? 0 : gpuSceneGeometry_t::GEO_FRAME_VERTS )
			| ( idVertexCache::CacheIsStatic( tri.indexCache ) ? 0 : gpuSceneGeometry_t::GEO_FRAME_INDEXES );
		slot.frame = slot.frame || ( record.flags & ( gpuSceneGeometry_t::GEO_FRAME_VERTS | gpuSceneGeometry_t::GEO_FRAME_INDEXES ) ) != 0;
		record.surface = static_cast<uint32>( i );
		gpuSceneMaterialWrite_t material;
		memset( &material, 0, sizeof( material ) );
		material.material = shader;
		bool solid = false;
		R_GpuSceneMaterial( *shader, regs, material, solid );
		record.flags |= solid ? gpuSceneGeometry_t::GEO_OPAQUE : 0;
		record.material = static_cast<uint32>( AcquireMaterial( material ) );
		slotBounds[GpuScene_Group( record.flags )].AddBounds( tri.bounds );
	}
	// the new records count their materials before the old ones let go: one that stays is not written again
	ReleaseMaterials( slot.firstGeometry, slot.numGeometries );
	for ( int group = 0; group < GPU_SCENE_GROUPS; group++ ) {
		slot.bounds[group] = slotBounds[group];
	}
	// an instance culls and casts as a whole: each group of the records is one
	const std::span<gpuSceneWrite_t> records( building.Ptr(), static_cast<size_t>( building.Num() ) );
	slot.groups = GpuScene_OrderByGroup( records );
	for ( size_t group = 0, first = 0; group < GPU_SCENE_GROUPS; group++ ) {
		const size_t count = static_cast<size_t>( slot.groups.count[group] );
		slot.blasKey[group] = ( skinned || slot.frame ) ? 0 : GpuScene_BlasKey( records.subspan( first, count ) );
		first += count;
	}
	if ( building.Num() != slot.numGeometries ) {
		geometries.Free( slot.firstGeometry, slot.numGeometries );
		slot.firstGeometry = ( building.Num() > 0 ) ? geometries.Allocate( building.Num() ) : 0;
		slot.numGeometries = building.Num();
	}
	while ( owned.Num() < geometries.Capacity() ) {
		owned.Append( -1 );
		densities.Append( 0.0f );
		surfaceBounds.Append( bounds_zero );
	}
	for ( int k = 0; k < building.Num(); k++ ) {
		building[k].index = slot.firstGeometry + k;
		owned[building[k].index] = static_cast<int>( building[k].record.material );
		// a skinned or frame surface moves its vertices: every level
		const srfTriangles_t & tri = *model.Surface( static_cast<int>( building[k].record.surface ) )->geometry;
		densities[building[k].index] = ( skinned || tri.staticModelWithJoints != nullptr ) ? 0.0f : tri.texDensity;
		surfaceBounds[building[k].index] = tri.bounds;
		Emit( building[k] );
	}
}

// A slot whose surfaces stay: the material records of those that follow the time are made again, nothing else. false:
// the conditions of one or its depth pass's choice (GEO_OPAQUE, which the BLAS holds) changed, the slot is to be built.
bool idGpuScene::RefreshSlot( const slot_t & slot, const idRenderEntityLocal & def ) {
	float regs[MAX_EXPRESSION_REGISTERS];
	float generated[MAX_ENTITY_SHADER_PARMS];
	const float * shaderParms = R_EntityShaderParms( def.parms, *tr.viewDef, generated );
	const bool referenceTime = ( def.parms.referenceShader != nullptr && def.parms.referenceShader->StagesVaryInTime() );
	refreshing.SetNum( 0 );
	for ( int g = slot.firstGeometry; g < slot.firstGeometry + slot.numGeometries; g++ ) {
		const idMaterial * shader = materials[owned[g]].held.material;
		if ( shader->ConstantRegisters() != nullptr || !( referenceTime || shader->StagesVaryInTime() ) ) {
			continue;
		}
		shader->EvaluateRegisters( regs, shaderParms, tr.viewDef->renderView.shaderParms, tr.viewDef->renderView.time[def.parms.timeGroup] * 0.001f,
			def.parms.referenceSound );
		const uint32 flags = sent[g].record.flags;
		if ( ( flags & gpuSceneGeometry_t::GEO_SHADOW_ONLY ) == 0 && R_GpuSceneStagesOff( *shader, regs ) ) {
			return false;
		}
		refresh_t & refresh = refreshing.Alloc();
		refresh.geometry = g;
		memset( &refresh.write, 0, sizeof( refresh.write ) );
		refresh.write.material = shader;
		bool solid = false;
		R_GpuSceneMaterial( *shader, regs, refresh.write, solid );
		if ( shader->Coverage() == MC_PERFORATED && solid != ( ( flags & gpuSceneGeometry_t::GEO_OPAQUE ) != 0 ) ) {
			return false;
		}
	}
	for ( int r = 0; r < refreshing.Num(); r++ ) {
		refresh_t & refresh = refreshing[r];
		const int old = owned[refresh.geometry];
		if ( R_GpuSceneSameMaterial( materials[old].held, refresh.write ) ) {
			continue;
		}
		gpuSceneWrite_t write;
		write.index = refresh.geometry;
		write.record = sent[refresh.geometry].record;
		write.record.material = static_cast<uint32>( AcquireMaterial( refresh.write ) );
		ReleaseMaterial( old );
		owned[refresh.geometry] = static_cast<int>( write.record.material );
		Emit( write );
	}
	return true;
}

void idGpuScene::Emit( const gpuSceneWrite_t & write ) {
	if ( write.index >= sent.Num() ) {
		const int first = sent.Num();
		sent.SetNum( geometries.Capacity() );
		for ( int i = first; i < sent.Num(); i++ ) {
			sent[i].valid = false;
		}
	}
	sent_t & held = sent[write.index];
	if ( held.valid && memcmp( &held.record, &write.record, sizeof( held.record ) ) == 0 ) {
		return;
	}
	held.valid = true;
	memcpy( &held.record, &write.record, sizeof( held.record ) );
	writes.Append( write );
}

// The lights of the gathered areas: R_AddSingleLight's suppression and registers, not its culling against the view.
void idGpuScene::GatherLights( idRenderWorldLocal & world, const viewDef_t & view ) {
	lights.SetNum( 0 );
	while ( lightSeen.Num() < world.lightDefs.Num() ) {
		lightSeen.Append( -1 );
	}
	const float lightScale = r_lightScale.GetFloat();
	float scratch[MAX_EXPRESSION_REGISTERS];
	for ( int area = 0; area < world.numPortalAreas; area++ ) {
		if ( view.connectedAreas != nullptr && !view.connectedAreas[area] ) {
			continue;
		}
		const portalArea_t & portalArea = world.portalAreas[area];
		for ( const areaReference_t * ref = portalArea.lightRefs.areaNext; ref != &portalArea.lightRefs; ref = ref->areaNext ) {
			const idRenderLightLocal & light = *ref->light;
			if ( lightSeen[light.index] == gatherCount ) {
				continue;
			}
			lightSeen[light.index] = gatherCount;
			// as AddAreaViewLights culls: a view light the table lacks would lose the screen lights' surfaces
			if ( r_useLightAreaCulling.GetBool() && !GpuScene_LightReaches( light.areaNum, view.connectedAreas ) ) {
				continue;
			}
			const idMaterial * shader = light.lightShader;
			const renderLight_t & parms = light.parms;
			if ( shader == nullptr || shader->IsFogLight() || shader->IsBlendLight() || light.falloffImage == nullptr ) {
				continue;
			}
			if ( !r_skipSuppress.GetBool() && ( ( parms.suppressLightInViewID != 0 && parms.suppressLightInViewID == view.renderView.viewID ) || ( parms.allowLightInViewID != 0 && parms.allowLightInViewID != view.renderView.viewID ) ) ) {
				continue;
			}
			const float * regs = shader->ConstantRegisters();
			if ( regs == nullptr ) {
				shader->EvaluateRegisters( scratch, parms.shaderParms, view.renderView.shaderParms, view.renderView.time[0] * 0.001f,
					parms.referenceSound );
				regs = scratch;
			}
			const bool ambient = shader->IsAmbientLight();
			for ( int s = 0; s < shader->GetNumStages(); s++ ) {
				const shaderStage_t & stage = *shader->GetStage( s );
				if ( regs[stage.conditionRegister] == 0.0f || stage.texture.image == nullptr ) {
					continue;
				}
				// R_AddSingleLight snaps tiny values to zero
				idVec3 color;
				for ( int c = 0; c < 3; c++ ) {
					const float value = regs[stage.color.registers[c]];
					color[c] = ( value < 0.001f ) ? 0.0f : value;
				}
				if ( color == vec3_zero ) {
					continue;
				}
				gpuSceneLightWrite_t & write = lights.Alloc();
				memset( &write, 0, sizeof( write ) );
				gpuSceneLight_t & out = write.light;
				out.origin.Set( light.globalLightOrigin.x, light.globalLightOrigin.y, light.globalLightOrigin.z, 1.0f );
				idPlane project[4];
				for ( int i = 0; i < 4; i++ ) {
					project[i] = light.lightProject[i];
				}
				if ( stage.texture.hasMatrix ) {
					float matrix[16];
					RB_GetShaderTextureMatrix( regs, &stage.texture, matrix );
					RB_BakeTextureMatrixIntoTexgen( project, matrix );
				}
				for ( int i = 0; i < 4; i++ ) {
					out.project[i].Set( project[i][0], project[i][1], project[i][2], project[i][3] );
				}
				// as the main view draws it (R19)
				const float scale = lightScale * ( R_FillLight( ambient, parms.pointLight, light.LightCastsShadows() ) ? view.rayTracing.fillLightScale : 1.0f );
				out.color.Set( scale * color.x, scale * color.y, scale * color.z, regs[stage.color.registers[3]] );
				const idBounds & bounds = light.globalLightBounds;
				out.boundsMin.Set( bounds[0].x, bounds[0].y, bounds[0].z, static_cast<float>( light.index & 0xFFFF ) );
				out.boundsMax.Set( bounds[1].x, bounds[1].y, bounds[1].z, 0.0f );
				out.flags = ambient ? gpuSceneLight_t::LIGHT_AMBIENT : ( light.LightCastsShadows() ? gpuSceneLight_t::LIGHT_SHADOWS : 0 );
				out.flags |= ( shader->Spectrum() != 0 ) ? gpuSceneLight_t::LIGHT_SPECTRUM : 0;
				out.emitterRadius = R_LightEmitterRadius( light, view.rayTracing.lightSize );
				write.material = shader;
				write.images[0] = stage.texture.image;
				write.images[1] = light.falloffImage;
				// a light lights every pixel of its volume: its finest levels
				Want( *write.images[0], 0.0f );
				Want( *write.images[1], 0.0f );
			}
		}
	}
}

// What holds the joints of a skinned model's surfaces; nullptr: none are skinned.
static const idRenderModelStatic * R_GpuSceneJoints( const idRenderModel & model ) {
	for ( int i = 0; i < model.NumSurfaces(); i++ ) {
		const srfTriangles_t * tri = model.Surface( i )->geometry;
		if ( tri != nullptr && tri->staticModelWithJoints != nullptr ) {
			return tri->staticModelWithJoints;
		}
	}
	return nullptr;
}

// Whether two views of a frame gather the same update: everything Gather reads of a view.
static bool R_GpuSceneSameView( const viewDef_t & a, const viewDef_t & b, int numAreas ) {
	const renderView_t & viewA = a.renderView;
	const renderView_t & viewB = b.renderView;
	if ( viewA.viewID != viewB.viewID || memcmp( viewA.time, viewB.time, sizeof( viewA.time ) ) != 0
		|| memcmp( viewA.shaderParms, viewB.shaderParms, sizeof( viewA.shaderParms ) ) != 0 ) {
		return false;
	}
	if ( a.connectedAreas == nullptr || b.connectedAreas == nullptr ) {
		return a.connectedAreas == b.connectedAreas;
	}
	return memcmp( a.connectedAreas, b.connectedAreas, numAreas * sizeof( bool ) ) == 0;
}

void idGpuScene::Gather( idRenderWorldLocal & world, viewDef_t & view ) {
	const bool firstGather = ( gatherFrame != tr.frameCount );
	if ( firstGather ) {
		gatherFrame = tr.frameCount;
		gathers.SetNum( 0 );
		writes.SetNum( 0 );
		materialWrites.SetNum( 0 );
		frameBase = sequence;
		frameFull = false;
		frameGatherMicroseconds = 0;
		frameBuilds = {};
		frameFirstGather = static_cast<uint32>( gatherCount + 1 );
	}
	for ( int i = 0; i < gathers.Num(); i++ ) {
		if ( R_GpuSceneSameView( *gathers[i].view, view, world.numPortalAreas ) ) {
			view.gpuScene = gathers[i].out;
			return;
		}
	}
	const uint64 gatherStart = Sys_Microseconds();
	uint32 lost = id;
	if ( gpuSceneLost.compare_exchange_strong( lost, 0 ) || staticGeneration != vertexCache.StaticGeneration() ) {
		full = true;
	}
	// the first update that traces is a full one: its frame builds the structures of every caster
	if ( view.rayTracing.trace && !traces ) {
		full = true;
	}
	traces = view.rayTracing.trace;
	// a material record holds its stages and its textures' samplers as they were when it was written
	if ( samplerEpoch != gpuSceneSamplerEpoch.load() ) {
		samplerEpoch = gpuSceneSamplerEpoch.load();
		full = true;
	}
	// a record keeps the masks it was built with
	if ( pbrMaps != r_pbrMaps.GetBool() || fastPath != !r_skipInteractionFastPath.GetBool() || frameGeometry != r_sceneFrameGeometry.GetBool() ) {
		pbrMaps = r_pbrMaps.GetBool();
		frameGeometry = r_sceneFrameGeometry.GetBool();
		fastPath = !r_skipInteractionFastPath.GetBool();
		full = true;
	}
	staticGeneration = vertexCache.StaticGeneration();
	// only the frame's first gather resets: the instances and draws of an earlier one name the records it kept
	if ( full && firstGather ) {
		slots.Clear();
		seen.Clear();
		geometries.Clear();
		sent.Clear();
		writes.SetNum( 0 );
		materials.Clear();
		materialHash.Clear();
		freeMaterials.Clear();
		owned.Clear();
		densities.Clear();
		surfaceBounds.Clear();
		materialWrites.SetNum( 0 );
		numMaterials = 0;
		frameFull = true;
		full = false;
	}
	// another view of the frame (a portal sky's before the player's) keeps the frame's writes and adds its own
	gatherCount++;
	gpuSceneWantGather++;
	wants.SetNum( 0 );
	const texViewSpread_t texView = R_TexViewSpread( view );
	instances.SetNum( 0 );
	untraced.SetNum( 0 );
	skins.SetNum( 0 );
	const int numDefs = world.entityDefs.Num();
	while ( slots.Num() < numDefs ) {
		slots.Append( slot_t() );
		seen.Append( -1 );
	}

	// a slot of a material that reads parms is built again when they change, the view's global ones included
	const bool globalsChanged = !globalParmsHeld || memcmp( globalParms, view.renderView.shaderParms, sizeof( globalParms ) ) != 0;
	memcpy( globalParms, view.renderView.shaderParms, sizeof( globalParms ) );
	globalParmsHeld = true;

	const bool gpuSkinning = r_useGPUSkinning.GetBool();
	int numGeometries = 0;
	for ( int area = 0; area < world.numPortalAreas; area++ ) {
		if ( view.connectedAreas != nullptr && !view.connectedAreas[area] ) {
			continue;
		}
		const portalArea_t & portalArea = world.portalAreas[area];
		for ( const areaReference_t * ref = portalArea.entityRefs.areaNext; ref != &portalArea.entityRefs; ref = ref->areaNext ) {
			const idRenderEntityLocal & def = *ref->entity;
			const int index = def.index;
			if ( seen[index] == gatherCount ) {
				continue;
			}
			seen[index] = gatherCount;

			// as the view would draw it: nothing only another view sees, no xray
			const renderEntity_t & parms = def.parms;
			const int viewID = view.renderView.viewID;
			if ( parms.hModel == nullptr || parms.xrayIndex == 2 || ( parms.allowSurfaceInViewID != 0 && parms.allowSurfaceInViewID != viewID ) ) {
				continue;
			}
			// the weapon is drawn into a depth range of its own: no ray may meet it
			const bool weapon = parms.weaponDepthHack;
			// the view's suppressions as id's stencil shadows took them: what it does not draw of itself (the player's
			// body) still casts, and what it suppresses the shadow of casts nothing, drawn or not
			const bool visible = ( parms.suppressSurfaceInViewID == 0 || parms.suppressSurfaceInViewID != viewID );
			const bool casts = !parms.noShadow && ( parms.suppressShadowInViewID == 0 || parms.suppressShadowInViewID != viewID );
			if ( !visible && ( !casts || weapon ) ) {
				continue;
			}
			const idRenderModel * model = nullptr;
			const idRenderModelStatic * joints = nullptr;
			const idRenderModelStatic * withJoints = ( gpuSkinning && def.dynamicModel != nullptr ) ? R_GpuSceneJoints( *def.dynamicModel ) : nullptr;
			if ( parms.hModel->IsDynamicModel() == DM_STATIC ) {
				model = parms.hModel;
			} else if ( withJoints != nullptr ) {
				// a skinned model drawn this frame: its bind pose is static, its joints uploaded. A cached one counts too
				// (a monster at rest is not instantiated again), one not drawn has no current joints
				joints = vertexCache.CacheIsCurrent( withJoints->jointsInvertedBuffer ) ? withJoints : nullptr;
				model = ( joints != nullptr ) ? def.dynamicModel : nullptr;
			} else if ( frameGeometry && def.dynamicModel != nullptr
				&& ( parms.hModel->IsDynamicModel() != DM_CONTINUOUS || def.dynamicModelFrameCount == tr.frameCount ) ) {
				// R27: made on the CPU, as it is now; a continuous one is made again by every frame that views it
				model = def.dynamicModel;
			}
			if ( model == nullptr ) {
				continue;
			}
			slot_t & slot = slots[index];
			const bool skinned = ( joints != nullptr );
			// a slot an earlier gather of the frame took stays as it is, for the same reason; of another model it is left out
			const bool takenThisFrame = slot.gathered >= frameFirstGather;
			if ( takenThisFrame && ( slot.model != model || slot.skinned != skinned ) ) {
				continue;
			}
			if ( !takenThisFrame ) {
				const bool changed = slot.model != model || slot.modified != def.lastModifiedFrameNum || slot.frame || slot.skinned != skinned;
				const bool globals = slot.animated && globalsChanged;
				if ( changed || globals || slot.timeVarying ) {
					const uint64 buildStart = Sys_Microseconds();
					if ( !changed && !globals && !slot.timeHidden && RefreshSlot( slot, def ) ) {
						frameBuilds.refreshed++;
					} else {
						BuildSlot( slot, def, *model, skinned );
						frameBuilds.built++;
					}
					frameBuilds.microseconds += static_cast<uint32>( Sys_Microseconds() - buildStart );
				} else if ( slot.animated ) {
					frameBuilds.kept++;
				}
			}
			if ( slot.numGeometries == 0 ) {
				continue;
			}
			slot.gathered = static_cast<uint32>( gatherCount );
			numGeometries += slot.numGeometries;

			// an instance per group of the slot's records
			const int * counts = slot.groups.count;
			for ( int group = 0, first = slot.firstGeometry; group < GPU_SCENE_GROUPS; first += counts[group], group++ ) {
				const uint32 mask = weapon ? 0 : GpuScene_InstanceMask( group, casts, visible );
				const bool drawn = visible && ( group & 4 ) == 0;
				if ( counts[group] == 0 || ( mask == 0 && !( weapon && drawn ) ) ) {
					continue;
				}
				gpuSceneInstance_t & instance = ( mask != 0 ) ? instances.Alloc() : untraced.Alloc();
				memset( &instance, 0, sizeof( instance ) );
				// the matrix the raster's motion has: of the frame before only when the view drew the entity then
				const float * previous = ( def.motionFrame == tr.frameCount ) ? def.motionPrevMatrix : def.modelMatrix;
				for ( int r = 0; r < 3; r++ ) {
					for ( int c = 0; c < 4; c++ ) {
						instance.transform[r][c] = def.modelMatrix[c * 4 + r];
						instance.previous[r][c] = previous[c * 4 + r];
					}
				}
				const idBounds & bounds = skinned ? def.localReferenceBounds : slot.bounds[group];
				for ( int a = 0; a < 3; a++ ) {
					instance.boundsMin[a] = bounds[0][a];
					instance.boundsMax[a] = bounds[1][a];
				}
				instance.flags = ( drawn ? gpuSceneInstance_t::INST_DRAWN : 0 ) | ( skinned ? gpuSceneInstance_t::INST_SKINNED : 0 )
					| ( ( group & 2 ) != 0 ? gpuSceneInstance_t::INST_TWO_SIDED : 0 ) | ( ( group & 1 ) != 0 ? gpuSceneInstance_t::INST_LOCAL : 0 )
					| ( weapon ? gpuSceneInstance_t::INST_WEAPON : 0 ) | ( parms.modelDepthHack != 0.0f ? gpuSceneInstance_t::INST_DEPTH_HACK : 0 )
					| ( parms.noSelfShadow ? gpuSceneInstance_t::INST_NO_SELF_SHADOW : 0 ) | ( casts ? 0 : gpuSceneInstance_t::INST_NO_SHADOW )
					| ( parms.noDynamicInteractions ? gpuSceneInstance_t::INST_NO_DYNAMIC_INTERACTIONS : 0 ) | ( slot.frame ? gpuSceneInstance_t::INST_FRAME : 0 );
				instance.depthHack = parms.modelDepthHack;
				instance.firstGeometry = static_cast<uint32>( first );
				instance.numGeometries = static_cast<uint32>( counts[group] );
				instance.mask = mask;
				instance.skinnedVerts = static_cast<uint32>( slot.groups.skinnedVerts[group] );
				instance.blasKey = slot.blasKey[group];
				// each surface by its own bounds; a unit of the model is this many of the world at most
				const float scale = Max( parms.axis[0].Length(), Max( parms.axis[1].Length(), parms.axis[2].Length() ) );
				for ( int g = first; g < first + counts[group]; g++ ) {
					idBounds world;
					world.FromTransformedBounds( surfaceBounds[g], parms.origin, parms.axis );
					WantGeometry( g, R_TexFootprint( texView, world ) / Max( scale, 1e-6f ) );
				}
				if ( skinned ) {
					instance.jointCache = joints->jointsInvertedBuffer;
					instance.numJoints = joints->numInvertedJoints;
					for ( int g = first; mask != 0 && g < first + counts[group]; g++ ) {
						const gpuSceneGeometry_t & record = sent[g].record;
						skins.Append( { record.vertexOffset, record.numVerts, joints->jointsInvertedBuffer, joints->jointsMotionRow } );
					}
				}
			}
		}
	}

	for ( int i = 0; i < untraced.Num(); i++ ) {
		instances.Append( untraced[i] );
	}

	GatherLights( world, view );

	// in index order; of a record two gathers of the frame wrote, the later write stands
	std::stable_sort( writes.Ptr(), writes.Ptr() + writes.Num(), []( const gpuSceneWrite_t & a, const gpuSceneWrite_t & b ) { return a.index < b.index; } );
	int kept = 0;
	for ( int i = 0; i < writes.Num(); i++ ) {
		if ( i + 1 == writes.Num() || writes[i + 1].index != writes[i].index ) {
			writes[kept++] = writes[i];
		}
	}
	writes.SetNum( kept );
	std::stable_sort( materialWrites.Ptr(), materialWrites.Ptr() + materialWrites.Num(),
		[]( const gpuSceneMaterialWrite_t & a, const gpuSceneMaterialWrite_t & b ) { return a.index < b.index; } );
	kept = 0;
	for ( int i = 0; i < materialWrites.Num(); i++ ) {
		if ( i + 1 == materialWrites.Num() || materialWrites[i + 1].index != materialWrites[i].index ) {
			materialWrites[kept++] = materialWrites[i];
		}
	}
	materialWrites.SetNum( kept );
	gpuSceneFrame_t * out = static_cast<gpuSceneFrame_t *>( R_ClearedFrameAlloc( sizeof( *out ), FRAME_ALLOC_GPU_SCENE ) );
	out->sceneId = id;
	out->sequence = ++sequence;
	out->base = frameBase;
	out->full = frameFull;
	out->trace = view.rayTracing.trace;
	out->staticGeneration = staticGeneration;
	out->geometryCapacity = geometries.Capacity();
	out->numWrites = writes.Num();
	out->writes = static_cast<gpuSceneWrite_t *>( R_FrameAlloc( Max( 1, writes.Num() ) * sizeof( gpuSceneWrite_t ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( out->writes, writes.Ptr(), writes.Num() * sizeof( gpuSceneWrite_t ) );
	out->materialCapacity = materials.Num();
	out->numMaterialWrites = materialWrites.Num();
	out->materialWrites = static_cast<gpuSceneMaterialWrite_t *>(
		R_FrameAlloc( Max( 1, materialWrites.Num() ) * sizeof( gpuSceneMaterialWrite_t ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( out->materialWrites, materialWrites.Ptr(), materialWrites.Num() * sizeof( gpuSceneMaterialWrite_t ) );
	out->numMaterials = numMaterials;
	out->numInstances = instances.Num();
	out->instances = static_cast<gpuSceneInstance_t *>( R_FrameAlloc( Max( 1, instances.Num() ) * sizeof( gpuSceneInstance_t ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( out->instances, instances.Ptr(), instances.Num() * sizeof( gpuSceneInstance_t ) );
	out->numSkins = skins.Num();
	out->skins = static_cast<gpuSceneSkin_t *>( R_FrameAlloc( Max( 1, skins.Num() ) * sizeof( gpuSceneSkin_t ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( out->skins, skins.Ptr(), skins.Num() * sizeof( gpuSceneSkin_t ) );
	out->numGeometries = numGeometries;
	out->numLights = lights.Num();
	out->lights = static_cast<gpuSceneLightWrite_t *>( R_FrameAlloc( Max( 1, lights.Num() ) * sizeof( gpuSceneLightWrite_t ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( out->lights, lights.Ptr(), lights.Num() * sizeof( gpuSceneLightWrite_t ) );
	out->numWants = wants.Num();
	out->wants = static_cast<gpuSceneWant_t *>( R_FrameAlloc( Max( 1, wants.Num() ) * sizeof( gpuSceneWant_t ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( out->wants, wants.Ptr(), wants.Num() * sizeof( gpuSceneWant_t ) );
	frameGatherMicroseconds += static_cast<uint32>( Sys_Microseconds() - gatherStart );
	out->gatherMicroseconds = frameGatherMicroseconds;
	out->builds = frameBuilds;

	gathers.Append( { &view, out } );
	view.gpuScene = out;
}

void idGpuScene::MapDraws( viewDef_t & view ) {
	view.sceneDraws = nullptr;
	view.sceneSpaces = nullptr;
	view.numSceneSpaces = 0;
	const gpuSceneFrame_t * frame = view.gpuScene;
	if ( frame == nullptr || frame->sceneId != id || frame->sequence != sequence || gatherFrame != tr.frameCount
		|| view.numDrawSurfs == 0 || !r_sceneDraw.GetBool() ) {
		return;
	}
	gpuSceneDraw_t * draws = static_cast<gpuSceneDraw_t *>( R_ClearedFrameAlloc( view.numDrawSurfs * sizeof( gpuSceneDraw_t ), FRAME_ALLOC_GPU_SCENE ) );
	drawSpaces.SetNum( 0 );
	drawSpaceHash.Clear();
	for ( int i = 0; i < view.numDrawSurfs; i++ ) {
		const drawSurf_t & surf = *view.drawSurfs[i];
		const viewEntity_t * space = surf.space;
		const idMaterial * shader = surf.material;
		if ( shader == nullptr || space == nullptr || space->entityDef == nullptr || space->isGuiSurface
			|| shader->Coverage() == MC_TRANSLUCENT || shader->GetSort() == static_cast<float>( SS_SUBVIEW ) ) {
			continue;
		}
		const int entity = space->entityDef->index;
		if ( entity < 0 || entity >= slots.Num() || seen[entity] != gatherCount ) {
			continue;
		}
		const slot_t & slot = slots[entity];
		if ( slot.model == nullptr || slot.gathered != static_cast<uint32>( gatherCount ) || slot.skinned != ( surf.jointCache != 0 ) ) {
			continue;
		}
		int material = -1;
		int geometry = -1;
		const int numSurfaces = slot.model->NumSurfaces();
		for ( int g = slot.firstGeometry; g < slot.firstGeometry + slot.numGeometries; g++ ) {
			const gpuSceneGeometry_t & record = sent[g].record;
			// a model rebuilt in place may have fewer surfaces than the slot was built from
			if ( ( record.flags & gpuSceneGeometry_t::GEO_SHADOW_ONLY ) == 0 && static_cast<int>( record.surface ) < numSurfaces
				&& slot.model->Surface( static_cast<int>( record.surface ) )->geometry == surf.frontEndGeo ) {
				material = owned[g];
				geometry = g;
				break;
			}
		}
		if ( material < 0 || material >= ( 1 << gpuSceneDraw_t::MATERIAL_BITS ) - 1 || geometry >= ( 1 << gpuSceneDraw_t::ID_RECORD_BITS ) - 1
			|| materials[material].held.material != shader ) {
			continue;
		}
		// a perforated surface only when the record says all of its depth
		if ( shader->Coverage() == MC_PERFORATED && ( materials[material].held.record.flags & gpuSceneMaterial_t::MAT_ALPHA_TEST ) == 0 ) {
			continue;
		}
		const int key = static_cast<int>( reinterpret_cast<uintptr_t>( space ) >> 6 ) & 0x7FFFFFFF;
		int index = drawSpaceHash.First( key );
		while ( index >= 0 && drawSpaces[index] != space ) {
			index = drawSpaceHash.Next( index );
		}
		if ( index < 0 ) {
			index = drawSpaces.Append( space );
			drawSpaceHash.Add( key, index );
		}
		draws[i].space = static_cast<uint32>( index );
		draws[i].material = static_cast<uint32>( material + 1 );
		// the interactions light it, not the screen (R23): a spectrum, a squeezed depth, an entity no light reaches, a
		// material that takes none
		const bool forward = ( materials[material].held.record.flags & gpuSceneMaterial_t::MAT_FORWARD ) != 0 || shader->Spectrum() != 0
			|| space->modelDepthHack != 0.0f || space->entityDef->parms.noDynamicInteractions || !shader->ReceivesLighting();
		// no fog or blend light from the screen (R24) where RB_FogAllLights draws none, or not at the depth's point
		const bool noFog = !shader->ReceivesLighting() || shader->Spectrum() != 0 || space->weaponDepthHack || space->modelDepthHack != 0.0f
			|| space->entityDef->parms.noDynamicInteractions;
		draws[i].id = static_cast<uint32>( geometry + 1 ) | ( forward ? gpuSceneDraw_t::ID_FORWARD : 0 ) | ( noFog ? gpuSceneDraw_t::ID_NO_FOG : 0 );
		// a skinned surface's bounds are its bind pose's
		const idBounds bounds = ( surf.jointCache != 0 ) ? idBounds( idVec3( 1.0f, 1.0f, 1.0f ), vec3_zero ) : surf.frontEndGeo->bounds;
		memcpy( draws[i].bounds, bounds.ToFloatPtr(), sizeof( draws[i].bounds ) );
	}
	if ( drawSpaces.Num() == 0 ) {
		return;
	}
	view.sceneDraws = draws;
	view.numSceneSpaces = drawSpaces.Num();
	view.sceneSpaces = static_cast<const viewEntity_t **>( R_FrameAlloc( drawSpaces.Num() * sizeof( const viewEntity_t * ), FRAME_ALLOC_GPU_SCENE ) );
	memcpy( view.sceneSpaces, drawSpaces.Ptr(), drawSpaces.Num() * sizeof( const viewEntity_t * ) );
}

void idGpuScene::FinishFrame() {
	if ( gatherFrame != tr.frameCount || gathers.Num() < 2 ) {
		return;
	}
	gpuSceneFrame_t * main = nullptr;
	for ( int g = 0; g < gathers.Num() && main == nullptr; g++ ) {
		if ( !gathers[g].view->notMainView && !gathers[g].view->isSubview ) {
			main = gathers[g].out;
		}
	}
	if ( main == nullptr ) {
		return;
	}
	idList<gpuSceneInstance_t> merged;
	idList<gpuSceneSkin_t> mergedSkins;
	for ( int i = 0; i < main->numInstances; i++ ) {
		merged.Append( main->instances[i] );
	}
	for ( int i = 0; i < main->numSkins; i++ ) {
		mergedSkins.Append( main->skins[i] );
	}
	int changed = 0;
	for ( int g = 0; g < gathers.Num(); g++ ) {
		if ( gathers[g].out == main ) {
			continue;
		}
		const gpuSceneFrame_t & other = *gathers[g].out;
		changed += GpuScene_MergeAux( merged, std::span<const gpuSceneInstance_t>( other.instances, other.numInstances ) );
		for ( int i = 0; i < other.numSkins; i++ ) {
			const gpuSceneSkin_t & skin = other.skins[i];
			bool held = false;
			for ( int k = 0; k < mergedSkins.Num() && !held; k++ ) {
				held = mergedSkins[k].vertexOffset == skin.vertexOffset && mergedSkins[k].jointCache == skin.jointCache;
			}
			if ( !held ) {
				mergedSkins.Append( skin );
			}
		}
	}
	if ( changed > 0 ) {
		main->instances = static_cast<gpuSceneInstance_t *>( R_FrameAlloc( merged.Num() * sizeof( gpuSceneInstance_t ), FRAME_ALLOC_GPU_SCENE ) );
		memcpy( main->instances, merged.Ptr(), merged.Num() * sizeof( gpuSceneInstance_t ) );
		main->numInstances = merged.Num();
		for ( const gpuSceneInstance_t & instance : std::span<const gpuSceneInstance_t>( main->instances, main->numInstances ) ) {
			main->numAuxInstances += ( instance.mask & ( gpuSceneInstance_t::MASK_AUX_SHADOW | gpuSceneInstance_t::MASK_AUX_SHADOW_GLOBAL ) ) != 0 ? 1 : 0;
		}
	}
	if ( mergedSkins.Num() > main->numSkins ) {
		main->skins = static_cast<gpuSceneSkin_t *>( R_FrameAlloc( mergedSkins.Num() * sizeof( gpuSceneSkin_t ), FRAME_ALLOC_GPU_SCENE ) );
		memcpy( main->skins, mergedSkins.Ptr(), mergedSkins.Num() * sizeof( gpuSceneSkin_t ) );
		main->numSkins = mergedSkins.Num();
	}
	// a gather after the main view's (a far camera's) wrote more: the update follows the frame's last
	if ( main->sequence != sequence ) {
		main->sequence = sequence;
		main->full = frameFull;
		main->geometryCapacity = geometries.Capacity();
		main->numWrites = writes.Num();
		main->writes = static_cast<gpuSceneWrite_t *>( R_FrameAlloc( Max( 1, writes.Num() ) * sizeof( gpuSceneWrite_t ), FRAME_ALLOC_GPU_SCENE ) );
		memcpy( main->writes, writes.Ptr(), writes.Num() * sizeof( gpuSceneWrite_t ) );
		main->materialCapacity = materials.Num();
		main->numMaterialWrites = materialWrites.Num();
		main->materialWrites = static_cast<gpuSceneMaterialWrite_t *>(
			R_FrameAlloc( Max( 1, materialWrites.Num() ) * sizeof( gpuSceneMaterialWrite_t ), FRAME_ALLOC_GPU_SCENE ) );
		memcpy( main->materialWrites, materialWrites.Ptr(), materialWrites.Num() * sizeof( gpuSceneMaterialWrite_t ) );
		main->numMaterials = numMaterials;
		main->gatherMicroseconds = frameGatherMicroseconds;
		main->builds = frameBuilds;
	}
}

/*
================================================================================================

The back end

================================================================================================
*/

// An image's texture. It may be purged although its material is not, and a record may name one no draw has bound
// yet: Bind loads on demand, so must this. Its levels come by the frame's wants.
static textureHandle_t RB_GpuSceneTexture( idImage * image ) {
	if ( image == nullptr ) {
		return textureHandle_t::NONE;
	}
	if ( !image->IsLoaded() ) {
		image->ActuallyLoadImage();
	}
	return image->Handle();
}

void RB_GpuSceneWants( const gpuSceneFrame_t & frame, float viewLodBias ) {
	for ( int i = 0; i < frame.numWants; i++ ) {
		idImage & image = *frame.wants[i].image;
		image.Touch( false, image.NeededLevel( frame.wants[i].span, viewLodBias ) );
	}
}

bool RB_UpdateGpuScene( gpuSceneFrame_t & frame, bool & applied ) {
	const uint64 updateStart = Sys_Microseconds();
	for ( int i = 0; i < frame.numMaterialWrites; i++ ) {
		gpuSceneMaterialWrite_t & write = frame.materialWrites[i];
		const_cast<idMaterial *>( write.material )->EnsureNotPurged();
		for ( int t = 0; t < GPU_SCENE_IMAGES; t++ ) {
			write.textures[t] = RB_GpuSceneTexture( write.images[t] );
		}
	}
	for ( int i = 0; i < frame.numLights; i++ ) {
		gpuSceneLightWrite_t & write = frame.lights[i];
		const_cast<idMaterial *>( write.material )->EnsureNotPurged();
		for ( int t = 0; t < 2; t++ ) {
			write.textures[t] = RB_GpuSceneTexture( write.images[t] );
		}
	}
	for ( int i = 0; i < frame.numInstances; i++ ) {
		gpuSceneInstance_t & instance = frame.instances[i];
		if ( instance.jointCache != 0 ) {
			int numJoints = 0;
			vertexCache.ResolveJoint( instance.jointCache, instance.jointBuffer, instance.jointOffset, numJoints );
		}
	}
	const gpuSceneUpdate_t update = { &frame, vertexCache.StaticVertexBuffer(), vertexCache.StaticIndexBuffer(), vertexCache.DrawnVertexBuffer(),
		vertexCache.DrawnIndexBuffer() };
	gpuSceneStats_t stats;
	applied = renderBackend->UpdateGpuScene( update, stats );
	const uint64 updateMicroseconds = Sys_Microseconds() - updateStart;
	static int refused = 0;
	static gpuSceneRecovery_t recovery;
	if ( recovery.Asks( frame.sceneId, frame.full, applied ) ) {
		gpuSceneLost.store( frame.sceneId );
	}
	refused += applied ? 0 : 1;
	if ( !applied && r_rtStats.GetBool() ) {
		common->Printf( "rt scene %u.%u%s: refused, %s (base %u)\n", frame.sceneId, frame.sequence, frame.full ? " full" : "", GpuScene_RefusalName( stats.refusal ), frame.base );
	}

	static int lastPrint = 0;
	if ( r_rtStats.GetBool() && Sys_Milliseconds() - lastPrint >= 1000 ) {
		lastPrint = Sys_Milliseconds();
		common->Printf( "rt scene %u.%u: %d instances (%d aux), %d geometries, %d written%s, capacity %d, %d materials, %d written, %d lights, %d refused; tlas %d (%d waiting, %d lacking), "
						"blas %d (%d built, %d compacted, %.1f MB), skinned %d (%d refitted, %d verts), frame %d (%d verts), %.1f MB per frame; CPU of this frame: gather %.3f ms, update %.3f ms; "
						"slots built %d, refreshed %d, kept %d (%.3f ms)\n",
			frame.sceneId, frame.sequence,
			frame.numInstances, frame.numAuxInstances, frame.numGeometries, frame.numWrites, frame.full ? " (full)" : "", frame.geometryCapacity, frame.numMaterials,
			frame.numMaterialWrites, frame.numLights, refused,
			stats.tlasInstances, stats.waiting, stats.lacking, stats.blas, stats.built, stats.compacted, stats.blasBytes / ( 1024.0 * 1024.0 ), stats.skinned,
			stats.refitted, stats.skinnedVerts, stats.frame, stats.frameVerts, stats.frameBytes / ( 1024.0 * 1024.0 ), frame.gatherMicroseconds * 1.0e-3, updateMicroseconds * 1.0e-3,
			frame.builds.built, frame.builds.refreshed, frame.builds.kept, frame.builds.microseconds * 1.0e-3 );
		refused = 0;
	}
	// what the full update could not build keeps the frame from tracing every caster, for a while (gpuSceneSettle_t)
	static gpuSceneSettle_t settle;
	const gpuSceneSettle_t::state_t settled = applied ? settle.After( frame.sequence, frame.full, stats.lacking ) : gpuSceneSettle_t::state_t::TRACES;
	if ( settled == gpuSceneSettle_t::state_t::GIVES_UP ) {
		common->Warning( "rt scene %u.%u: %d instances still lack the structures of the full update %u; traced without their shadows",
			frame.sceneId, frame.sequence, stats.lacking, settle.fullSequence );
	}
	return applied && stats.traceable && settled != gpuSceneSettle_t::state_t::WAITS;
}
