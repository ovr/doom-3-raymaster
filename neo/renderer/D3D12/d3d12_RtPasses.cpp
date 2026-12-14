// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "../BlueNoise.h"
#include "d3d12_InternalPasses.h"
#include "d3d12_LightClusters.h"
#include "d3d12_Nrd.h"
#include "d3d12_Output.h"
#include "d3d12_RtHistory.h"
#include "d3d12_RtPasses.h"
#include "d3d12_Textures.h"

namespace {

// b1 of internal/rtDebug.hlsl.
struct rtDebugParms_t {
	float clipToWorld[4][4];
	float origin[4]; // w the radians per pixel
	float viewport[4];
	uint32 tlasSrv;
	uint32 recordsSrv;
	uint32 instancesSrv;
	uint32 verticesSrv;
	uint32 indexesSrv;
	uint32 skinnedSrv;
	uint32 depthSrv;
	uint32 mode;
	uint32 linearSampler;
	uint32 sceneMaterialsSrv;
	uint32 frameVerticesSrv; // R27
	uint32 frameIndexesSrv;
	float exposure;	  // preExposure
	uint32 cacheSrv;  // R31, for rtDebug_t::CACHE
	uint32 volumeSrv; // R32, for rtDebug_t::VOLUME
	uint32 unused;
};
static_assert( sizeof( rtDebugParms_t ) == 160 );

// b1 of internal/screenLight.hlsl.
struct screenLightParms_t {
	float clipToWorld[4][4];
	float origin[4]; // w the radians per pixel
	float viewport[4];
	float projection[2];
	float nearDepth;
	float preExposure;
	float penumbraScale;
	float leastLight;
	uint32 noiseSequence;
	uint32 numLights;
	uint32 tlasSrv;
	uint32 recordsSrv;
	uint32 instancesSrv;
	uint32 verticesSrv;
	uint32 indexesSrv;
	uint32 skinnedSrv;
	uint32 sceneMaterialsSrv;
	uint32 lightsSrv;
	uint32 clustersSrv;
	uint32 words;
	uint32 tiles[2];
	uint32 depthSrv;
	uint32 normalSrv;
	uint32 materialSrv;
	uint32 albedoSrv;
	uint32 idSrv;
	uint32 noiseSrv;
	uint32 linearSampler;
	uint32 clampSampler;
	uint32 frameVerticesSrv; // R27
	uint32 frameIndexesSrv;
};
static_assert( sizeof( screenLightParms_t ) == 216 );

// b0 of internal/rtReflect.hlsl.
struct rtReflectParms_t {
	float clipToWorld[4][4];
	float origin[4]; // w the radians per pixel
	float viewport[4];
	// distance, the roughness that reflects nothing, the fade below it, the roughness below which a pixel is a mirror
	float limits[4];
	uint32 tlasSrv;
	uint32 recordsSrv;
	uint32 instancesSrv;
	uint32 verticesSrv;
	uint32 indexesSrv;
	uint32 skinnedSrv;
	uint32 lightsSrv;
	uint32 numLights;
	uint32 depthSrv;
	uint32 normalSrv;
	uint32 materialSrv;
	uint32 outputUav;
	uint32 linearSampler;
	uint32 clampSampler;
	uint32 maxLights;
	uint32 shadows;
	int32 first[2];
	uint32 size[2]; // texels
	uint32 noiseSrv;
	uint32 noiseIndex;
	uint32 flags; // bit 0: the checkerboard
	uint32 phase; // the checkerboard's, for rows from the bottom
	uint32 sceneMaterialsSrv;
	uint32 idSrv;			 // the G-buffer's id
	uint32 frameVerticesSrv; // R27
	uint32 frameIndexesSrv;
	float lightGrid[4]; // R30: the corner
	uint32 lightGridSrv;
	uint32 lightGridWords;
	uint32 cacheSrv; // R31
	uint32 unused;
};
static_assert( sizeof( rtReflectParms_t ) == 256 );

// b1 of internal/rtComposite.hlsl.
struct rtCompositeParms_t {
	float clipToWorld[4][4];
	float origin[4];
	float viewport[4];
	float limits[4]; // the roughness that reflects nothing, the fade below it, the scale times preExposure
	int32 first[2];
	uint32 reflectionSrv;
	uint32 depthSrv;
	uint32 normalSrv;
	uint32 materialSrv;
	uint32 rows;  // NRD's output: the reflection's height
	uint32 flags; // NRD's output: bit 0 the frame's rays are there
	uint32 raysSrv;
	uint32 normalRoughnessSrv;
	uint32 idSrv; // the G-buffer's id
	uint32 unused;
};
static_assert( sizeof( rtCompositeParms_t ) == 160 );

// b1 of internal/rtShadowRatio.hlsl.
struct rtShadowRatioParms_t {
	int32 first[2];
	uint32 sceneSrv;
	uint32 lightsSrv;
};

// b1 of internal/rtShadowApply.hlsl.
struct rtShadowApplyParms_t {
	int32 first[2];
	uint32 ratioSrv;
	float show; // 0, or the scale of the picture that takes the scene's place
	uint32 reachSrv;
	uint32 rows; // NRD's output: the viewport's height
	uint32 unused[2];
};
static_assert( sizeof( rtShadowApplyParms_t ) == 32 );

// b0 of internal/rtGuides.hlsl.
struct rtGuidesParms_t {
	float clipToWorld[4][4];
	float viewport[4];
	float origin[4];
	int32 first[2];
	uint32 size[2]; // texels
	uint32 depthSrv;
	uint32 albedoSrv;
	uint32 guidesUav;
	uint32 slopeUav;
	uint32 stride; // pixels a side per texel
	uint32 unused[3];
};
static_assert( sizeof( rtGuidesParms_t ) == 144 );

// b0 of internal/rtAccumulate.hlsl.
struct rtAccumulateParms_t {
	uint32 size[2];
	uint32 signalSrv;
	uint32 meanSrv;
	uint32 meanUav;
	float weight; // 1 over the frames in the new mean
	uint32 flags; // bit 0: the mean before is there; 1: no rays this frame
	uint32 unused;
};
static_assert( sizeof( rtAccumulateParms_t ) == 32 );

// b0 of internal/rtDepth.hlsl.
struct rtDepthParms_t {
	uint32 size[2];
	uint32 depthSrv;
	uint32 outputUav;
};
static_assert( sizeof( rtDepthParms_t ) == 16 );

// b0 of internal/rtIndirect.hlsl.
struct rtIndirectParms_t {
	float clipToWorld[4][4];
	float origin[4];
	float viewport[4];
	float limits[4]; // distance, what a hit emits times this, the most a ray brings (0: any)
	uint32 tlasSrv;
	uint32 recordsSrv;
	uint32 instancesSrv;
	uint32 verticesSrv;
	uint32 indexesSrv;
	uint32 skinnedSrv;
	uint32 lightsSrv;
	uint32 numLights;
	uint32 depthSrv;
	uint32 albedoSrv;
	uint32 noiseSrv;
	uint32 noiseIndex;
	uint32 amountUav;
	uint32 chromaUav;
	uint32 linearSampler;
	uint32 clampSampler;
	int32 first[2];
	uint32 size[2]; // texels
	uint32 stride;
	uint32 sceneMaterialsSrv;
	uint32 frameVerticesSrv; // R27
	uint32 frameIndexesSrv;
	float lightGrid[4]; // R30: the corner
	uint32 lightGridSrv;
	uint32 lightGridWords;
	uint32 cacheSrv; // R31
	uint32 cacheAccumUav;
	uint32 cacheTouchedUav;
	uint32 cacheCapacity;
	uint32 cacheParity;
	uint32 cachePeriod;
	float exposure;
	uint32 bounces;
	uint32 unused[2];
};
static_assert( sizeof( rtIndirectParms_t ) == 272 );

// b1 of internal/rtUpsample.hlsl.
struct rtUpsampleParms_t {
	float clipToWorld[4][4];
	float origin[4];
	float viewport[4];
	int32 first[2];
	uint32 size[2]; // texels
	uint32 amountSrv;
	uint32 auxSrv;
	uint32 guidesSrv;
	uint32 slopeSrv;
	uint32 depthSrv;
	uint32 normalSrv;
	uint32 albedoSrv;
	uint32 stride;
	float scale;
	uint32 flags; // bit 0: without the albedo
	uint32 unused[2];
};
static_assert( sizeof( rtUpsampleParms_t ) == 160 );

constexpr DXGI_FORMAT GUIDES_FORMAT = DXGI_FORMAT_R32_UINT;
constexpr DXGI_FORMAT SLOPE_FORMAT = DXGI_FORMAT_R16G16_FLOAT;
// r_rtReference's means: a half float stops counting at 2048
constexpr DXGI_FORMAT MEAN_FORMAT = DXGI_FORMAT_R32G32B32A32_FLOAT;
// by rtHistorySlot_t; the graph keeps the names
constexpr std::array<const char *, static_cast<size_t>( rtHistorySlot_t::COUNT )> MEAN_NAMES = {
	"rt shadow mean", "rt indirect mean", "rt indirect chroma mean", "rt reflection mean"
};
constexpr std::array<const char *, static_cast<size_t>( rtHistorySlot_t::COUNT )> MEAN_BEFORE_NAMES = {
	"rt shadow mean before", "rt indirect mean before", "rt indirect chroma mean before", "rt reflection mean before"
};

[[nodiscard]] d3d12GraphResource_t ImportHistory( idD3D12RenderGraph & graph, const char * name, idD3D12RtHistory::surface_t & surface, uint32 width,
	uint32 height ) {
	return graph.Import( name, { surface.resource.Get(), &surface.state, surface.srv, surface.uav, {}, width, height } );
}

constexpr float REFLECTION_FADE = rtReflectionSettings_t::FADE;

// The reference's means start again when the eye moves: what the rays see depends on where it is.
[[nodiscard]] bool Moved( const rtView_t & view ) {
	return memcmp( view.worldToClip, view.prevWorldToClip, sizeof( view.worldToClip ) ) != 0;
}

// NRD's matrices are the viewport's: it all has to be in the scene.
[[nodiscard]] bool Whole( const renderRect_t & rect, const renderRect_t & viewport ) {
	return rect.x == viewport.x && rect.y == viewport.y && rect.width == viewport.width && rect.height == viewport.height;
}

// The STAGED static and frame geometry the records name, read in their read state.
[[nodiscard]] std::vector<d3d12GraphRead_t> GeometryReads( idD3D12BufferStore & buffers, idD3D12GpuScene & gpuScene ) {
	std::vector<d3d12GraphRead_t> reads;
	for ( const bufferHandle_t handle : { gpuScene.StaticVertexBuffer(), gpuScene.FrameVertexBuffer() } ) {
		if ( d3d12Buffer_t * buffer = buffers.Staged( handle ) ) {
			reads.push_back( { "staged vertices", { buffer->resource.Get(), &buffer->state }, d3d12GraphAccess_t::VERTEX } );
		}
	}
	for ( const bufferHandle_t handle : { gpuScene.StaticIndexBuffer(), gpuScene.FrameIndexBuffer() } ) {
		if ( d3d12Buffer_t * buffer = buffers.Staged( handle ) ) {
			reads.push_back( { "staged indexes", { buffer->resource.Get(), &buffer->state }, d3d12GraphAccess_t::INDEX } );
		}
	}
	return reads;
}

// What every trace reads, imported into one graph.
struct rtSceneImports_t {
	d3d12GraphResource_t tlas;
	d3d12GraphResource_t records;
	d3d12GraphResource_t materials;
	d3d12GraphResource_t table;
	d3d12GraphResource_t skinned;
};

[[nodiscard]] rtSceneImports_t ImportScene( idD3D12RenderGraph & graph, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene,
	idD3D12BufferStore & buffers, std::vector<d3d12GraphUse_t> & uses ) {
	rtSceneImports_t imports;
	imports.tlas = graph.Import( "rt tlas", { rt.Tlas(), &rt.TlasState(), rt.TlasSrv(), {}, {}, 0, 0 } );
	imports.records = graph.Import( "gpu scene records", { gpuScene.Buffer(), &gpuScene.BufferState(), gpuScene.BufferSrv(), {}, {}, 0, 0 } );
	idD3D12GpuScene::table_t & materials = gpuScene.MaterialTable();
	imports.materials = graph.Import( "gpu scene materials", { materials.buffer.Get(), &materials.state, materials.srv, {}, {}, 0, 0 } );
	uses.push_back( { imports.tlas, d3d12GraphAccess_t::AS_READ } );
	uses.push_back( { imports.records, d3d12GraphAccess_t::SRV } );
	uses.push_back( { imports.materials, d3d12GraphAccess_t::SRV } );
	if ( rt.InstanceTable() != nullptr ) {
		imports.table = graph.Import( "rt instances", { rt.InstanceTable(), &rt.InstanceTableState(), rt.InstanceTableSrv(), {}, {}, 0, 0 } );
		uses.push_back( { imports.table, d3d12GraphAccess_t::SRV } );
	}
	if ( rt.SkinnedVertices() != nullptr ) {
		imports.skinned = graph.Import( "rt skinned vertices", { rt.SkinnedVertices(), &rt.SkinnedVerticesState(), rt.SkinnedVerticesSrv(), {}, {}, 0, 0 } );
		uses.push_back( { imports.skinned, d3d12GraphAccess_t::SRV } );
	}
	for ( const d3d12GraphRead_t & read : GeometryReads( buffers, gpuScene ) ) {
		uses.push_back( { graph.Import( read.name, read.import ), read.access } );
	}
	return imports;
}

// viewport inside the scene, empty when nothing of it is.
[[nodiscard]] renderRect_t SceneRect( const idD3D12SceneTarget & scene, const renderRect_t & viewport ) {
	const int x0 = Max( viewport.x, 0 );
	const int y0 = Max( viewport.y, 0 );
	const int x1 = Min( viewport.x + viewport.width, scene.Width() );
	const int y1 = Min( viewport.y + viewport.height, scene.Height() );
	return { x0, y0, Max( x1 - x0, 0 ), Max( y1 - y0, 0 ) };
}

// The light target: the frame's transient (RG5), else the surface of a caller without one; invalid when neither is.
[[nodiscard]] d3d12GraphResource_t LightsUse( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, bool drawn ) {
	const d3d12GraphResource_t node = scene.LightsNode( graph.Generation() );
	idD3D12SceneTarget::surface_t & lights = scene.Lights();
	if ( node.IsValid() || !lights.resource ) {
		return node;
	}
	return graph.Import( "Lights", { lights.resource.Get(), &lights.state, lights.srv, {}, drawn ? scene.LightsRtvs()[1] : D3D12_CPU_DESCRIPTOR_HANDLE{}, static_cast<uint32>( scene.Width() ), static_cast<uint32>( scene.Height() ) } );
}

} // namespace

idD3D12RtPasses::idD3D12RtPasses( const idD3D12Device & owner, const idD3D12ComputeRootSignature & root, idD3D12InternalPasses & internalPasses,
	idD3D12SamplerHeap & samplerHeap, idD3D12BufferStore & bufferStore, idD3D12TextureStore & textureStore, idD3D12Barriers & batch ) : device( owner ),
																																		computeRoot( root ),
																																		passes( internalPasses ),
																																		samplers( samplerHeap ),
																																		buffers( bufferStore ),
																																		textures( textureStore ),
																																		barriers( batch ) {
}

// The noise is two bytes a texel, which FMT_L8A8 shows as ( x, x, x, w ): rtNoise.hlsli loads .xw.
void idD3D12RtPasses::CreateDefaults() {
	linearSampler = samplers.Acquire( D3D12_PackSampler( { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::REPEAT, 1.0f, 0.0f } ) );
	clampSampler = samplers.Acquire( D3D12_PackSampler( { samplerFilter_t::LINEAR_MIP_LINEAR, samplerAddress_t::CLAMP, 1.0f, 0.0f } ) );
	idImageOpts opts;
	opts.textureType = TT_2D;
	opts.format = FMT_L8A8;
	opts.colorFormat = CFM_DEFAULT;
	opts.width = BLUE_NOISE_SIZE;
	opts.height = BLUE_NOISE_SIZE;
	opts.numLevels = 1;
	noise = textures.Create( opts, textureRole_t::SAMPLED, { samplerFilter_t::NEAREST, samplerAddress_t::REPEAT, 1.0f, 0.0f }, "_rtBlueNoise" );
	textures.Upload( noise, 0, 0, BLUE_NOISE_SIZE, BLUE_NOISE_SIZE, blueNoise, BLUE_NOISE_SIZE );
}

void idD3D12RtPasses::DestroyDefaults() {
	textures.Destroy( noise );
	noise = textureHandle_t::NONE;
}

ID3D12PipelineState * idD3D12RtPasses::DebugPipeline( bool floatOutput ) {
	idComPtr<ID3D12PipelineState> & pso = debug[floatOutput ? 1 : 0];
	if ( !pso ) {
		pso = passes.CreatePipeline( passes.Stage( "internal_rtDebug" ).code, d3d12TargetId_t::Output( false, floatOutput ).ColorView(),
			static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"doom3 ray tracing debug" );
	}
	return pso.Get();
}

ID3D12PipelineState * idD3D12RtPasses::CompositePipeline( bool add, bool nrdOutput ) {
	idComPtr<ID3D12PipelineState> & pso = composite[( nrdOutput ? 2 : 0 ) + ( add ? 1 : 0 )];
	if ( !pso ) {
		constexpr uint8 RGB = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
		pso = passes.CreatePipeline( passes.Stage( nrdOutput ? "internal_rtComposite_nrd" : "internal_rtComposite" ).code,
			d3d12TargetId_t::HDR_FORMAT, RGB, add ? L"doom3 rt reflection composite" : L"doom3 rt reflection alone",
			add ? d3d12PassBlend_t::ADD : d3d12PassBlend_t::REPLACE );
	}
	return pso.Get();
}

ID3D12PipelineState * idD3D12RtPasses::ShadowRatioPipeline() {
	if ( !shadowRatio ) {
		shadowRatio = passes.CreatePipeline( passes.Stage( "internal_rtShadowRatio" ).code, d3d12TargetId_t::HDR_FORMAT,
			static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"doom3 rt shadow ratio" );
	}
	return shadowRatio.Get();
}

ID3D12PipelineState * idD3D12RtPasses::ShadowApplyPipeline( bool show, bool nrdOutput ) {
	idComPtr<ID3D12PipelineState> & pso = shadowApply[( nrdOutput ? 2 : 0 ) + ( show ? 1 : 0 )];
	if ( !pso ) {
		constexpr uint8 RGB = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
		pso = passes.CreatePipeline( passes.Stage( nrdOutput ? "internal_rtShadowApply_nrd" : "internal_rtShadowApply" ).code, d3d12TargetId_t::HDR_FORMAT, RGB,
			show ? L"doom3 rt shadows alone" : L"doom3 rt shadow apply", show ? d3d12PassBlend_t::REPLACE : d3d12PassBlend_t::MULTIPLY );
	}
	return pso.Get();
}

ID3D12PipelineState * idD3D12RtPasses::UpsamplePipeline( bool add ) {
	idComPtr<ID3D12PipelineState> & pso = upsample[add ? 1 : 0];
	if ( !pso ) {
		constexpr uint8 RGB = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
		pso = passes.CreatePipeline( passes.Stage( "internal_rtUpsample" ).code,
			d3d12TargetId_t::HDR_FORMAT, RGB, add ? L"doom3 rt indirect upsample" : L"doom3 rt indirect alone",
			add ? d3d12PassBlend_t::ADD : d3d12PassBlend_t::REPLACE );
	}
	return pso.Get();
}

const d3d12ComputePipeline_t * idD3D12RtPasses::ComputePipeline( d3d12ComputePipeline_t & pipeline, const char * stageName, const wchar_t * name ) {
	if ( !pipeline ) {
		const d3d12HlslStage_t & stage = passes.Stage( stageName );
		pipeline = D3D12_CreateComputePipeline( device, computeRoot, stage.code, stage.reflection, name );
	}
	return pipeline ? &pipeline : nullptr;
}

bool idD3D12RtPasses::Traceable( idD3D12RenderGraph & graph, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene ) {
	if ( !rt.Valid() || !gpuScene.Valid() || rt.Tlas() == nullptr || gpuScene.Buffer() == nullptr || !gpuScene.MaterialTable().buffer ) {
		return false;
	}
	// the passes that trace read them as uses (GeometryReads)
	if ( buffers.Find( gpuScene.StaticVertexBuffer() ) == nullptr || buffers.Find( gpuScene.StaticIndexBuffer() ) == nullptr ) {
		return false;
	}
	// a texture leaves its read state only through the store, which counts it: no walk per draw
	const std::array<uint64, 3> now = { gpuScene.SceneId(), gpuScene.Sequence(), textures.StateChanges() };
	if ( readable != now ) {
		readable = now;
		std::vector<d3d12GraphRead_t> reads;
		gpuScene.TextureReads( reads );
		if ( const std::optional<d3d12GraphRead_t> read = textures.Read( noise ) ) {
			reads.push_back( *read );
		}
		std::vector<d3d12GraphUse_t> uses;
		for ( const d3d12GraphRead_t & read : reads ) {
			const d3d12GraphResource_t resource = graph.Import( read.name, read.import );
			if ( std::ranges::none_of( uses, [resource]( const d3d12GraphUse_t & use ) { return use.resource == resource; } ) ) {
				uses.push_back( { resource, read.access } );
			}
		}
		if ( !uses.empty() ) {
			// the transitions alone: the passes after trace them unnamed
			graph.AddPass( "rt textures readable", d3d12GraphPass_t::COPY, uses, []( idD3D12GraphContext & ) {}, true );
			graph.FlushPoint();
		}
	}
	return true;
}

// Uses of the draw's pass, the TLAS too: in the batch that builds it (a subview draws right after `rt tlas`),
// the build's UAV barrier must come before the draws' ray queries.
d3d12TraceResources_t idD3D12RtPasses::DrawResources( idD3D12RenderGraph & graph, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene,
	std::vector<d3d12GraphRead_t> & reads ) {
	d3d12TraceResources_t trace;
	if ( !Traceable( graph, rt, gpuScene ) ) {
		return trace;
	}
	reads.push_back( { "rt tlas", { rt.Tlas(), &rt.TlasState(), rt.TlasSrv() }, d3d12GraphAccess_t::AS_READ } );
	reads.push_back( { "gpu scene records", { gpuScene.Buffer(), &gpuScene.BufferState(), gpuScene.BufferSrv() } } );
	idD3D12GpuScene::table_t & materials = gpuScene.MaterialTable();
	reads.push_back( { "gpu scene materials", { materials.buffer.Get(), &materials.state, materials.srv } } );
	trace.indices[d3d12TraceResources_t::MATERIALS] = materials.srv.index;
	if ( rt.InstanceTable() != nullptr ) {
		reads.push_back( { "rt instances", { rt.InstanceTable(), &rt.InstanceTableState(), rt.InstanceTableSrv() } } );
		trace.indices[d3d12TraceResources_t::INSTANCES] = rt.InstanceTableSrv().index;
	}
	if ( rt.SkinnedVertices() != nullptr ) {
		// a skinned draw of a tracing program reads them as its vertices too (R26)
		reads.push_back( { "skinned vertices", { rt.SkinnedVertices(), &rt.SkinnedVerticesState(), rt.SkinnedVerticesSrv() }, d3d12GraphAccess_t::VERTEX } );
		trace.indices[d3d12TraceResources_t::SKINNED] = rt.SkinnedVerticesSrv().index;
	}
	const std::vector<d3d12GraphRead_t> geometry = GeometryReads( buffers, gpuScene );
	reads.insert( reads.end(), geometry.begin(), geometry.end() );
	trace.indices[d3d12TraceResources_t::TLAS] = rt.TlasSrv().index;
	trace.indices[d3d12TraceResources_t::RECORDS] = gpuScene.BufferSrv().index;
	trace.indices[d3d12TraceResources_t::VERTICES] = rt.StaticVerticesSrv().index;
	trace.indices[d3d12TraceResources_t::INDEXES] = rt.StaticIndexesSrv().index;
	trace.indices[d3d12TraceResources_t::FRAME_VERTICES] = rt.FrameVerticesSrv().index;
	trace.indices[d3d12TraceResources_t::FRAME_INDEXES] = rt.FrameIndexesSrv().index;
	trace.indices[d3d12TraceResources_t::NOISE] = textures.SampledView( noise, textureKind_t::TEX_2D ).index;
	trace.indices[d3d12TraceResources_t::SAMPLER] = linearSampler;
	trace.indices[d3d12TraceResources_t::FLAGS] = d3d12TraceResources_t::VALID;
	return trace;
}

void idD3D12RtPasses::Debug( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene,
	rtDebug_t mode, const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups ) {
	idD3D12SceneTarget::surface_t & output = scene.Color( false );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	const renderRect_t rect = SceneRect( scene, viewport );
	if ( mode == rtDebug_t::NONE || !output.resource || !depth.resource || rect.width <= 0 || rect.height <= 0 || viewport.width <= 0 || viewport.height <= 0 ) {
		return;
	}
	ID3D12PipelineState * pso = DebugPipeline( scene.OutputFloat() );
	if ( pso == nullptr || !Traceable( graph, rt, gpuScene ) ) {
		return;
	}

	const uint32 width = static_cast<uint32>( scene.Width() );
	const uint32 height = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t target = graph.Import( "Output", { output.resource.Get(), &output.state, output.srv, {}, scene.Rtv( false ), width, height } );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, width, height } );
	std::vector<d3d12GraphUse_t> uses = { { target, d3d12GraphAccess_t::RTV, 0 }, { depthUse, d3d12GraphAccess_t::DEPTH_READ } };
	const rtSceneImports_t imports = ImportScene( graph, rt, gpuScene, buffers, uses );

	rtDebugParms_t base = {};
	memcpy( base.clipToWorld, view.clipToWorld, sizeof( base.clipToWorld ) );
	base.origin[0] = view.origin[0];
	base.origin[1] = view.origin[1];
	base.origin[2] = view.origin[2];
	base.origin[3] = view.pixelSpread;
	base.viewport[0] = static_cast<float>( viewport.x );
	base.viewport[1] = static_cast<float>( viewport.y );
	base.viewport[2] = static_cast<float>( viewport.width );
	base.viewport[3] = static_cast<float>( viewport.height );
	base.verticesSrv = rt.StaticVerticesSrv().index;
	base.indexesSrv = rt.StaticIndexesSrv().index;
	base.frameVerticesSrv = rt.FrameVerticesSrv().index;
	base.frameIndexesSrv = rt.FrameIndexesSrv().index;
	base.mode = static_cast<uint32>( mode );
	base.linearSampler = linearSampler;
	base.exposure = preExposure;
	d3d12GraphResource_t cached;
	if ( mode == rtDebug_t::CACHE && cache != nullptr && cache->Held() ) {
		if ( const std::optional<d3d12IrradianceCacheUse_t> read = cache->Use( graph, false ) ) {
			cached = read->entries;
			uses.push_back( { cached, d3d12GraphAccess_t::SRV } );
		}
	}
	d3d12GraphResource_t probes;
	if ( mode == rtDebug_t::VOLUME && volume != nullptr && volume->Held() ) {
		probes = volume->Use( graph );
		if ( probes.IsValid() ) {
			uses.push_back( { probes, d3d12GraphAccess_t::SRV } );
		}
	}
	graph.AddPass( "rt debug", d3d12GraphPass_t::RASTER, uses, [pso, base, target, depthUse, imports, rect, cached, probes]( idD3D12GraphContext & context ) {
		rtDebugParms_t parms = base;
		parms.tlasSrv = context.Srv( imports.tlas );
		parms.recordsSrv = context.Srv( imports.records );
		parms.sceneMaterialsSrv = context.Srv( imports.materials );
		parms.instancesSrv = imports.table.IsValid() ? context.Srv( imports.table ) : 0;
		parms.skinnedSrv = imports.skinned.IsValid() ? context.Srv( imports.skinned ) : 0;
		parms.depthSrv = context.Srv( depthUse );
		parms.cacheSrv = cached.IsValid() ? context.Srv( cached ) : 0;
		parms.volumeSrv = probes.IsValid() ? context.Srv( probes ) : 0;
		const d3d12UploadSpan_t span = context.Parms( parms );
		context.Draw( *pso, target, 0, rect, span );
	} );
	graph.FlushPoint( groups );
}

// A pixel pass that adds to the scene and the light target at once, as interaction_rt does: a compute pass would
// need two whole-screen outputs and two adds of them (the targets are no UAVs), most of the cost at 4K.
bool idD3D12RtPasses::ScreenLights( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RayTracing & rt, idD3D12GpuScene & gpuScene,
	idD3D12LightClusters & clusters, const screenLightSettings_t & settings, const rtView_t & view, const renderRect_t & viewport, float preExposure,
	idD3D12DebugGroups * groups ) {
	idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & normal = scene.GBuffer( 0 );
	idD3D12SceneTarget::surface_t & material = scene.GBuffer( 1 );
	idD3D12SceneTarget::surface_t & albedo = scene.GBuffer( 3 );
	idD3D12SceneTarget::surface_t & ids = scene.GBuffer( idD3D12SceneTarget::GBUFFER_ID );
	const renderRect_t rect = SceneRect( scene, viewport );
	const d3d12GraphResource_t lightsUse = LightsUse( graph, scene, true );
	if ( !sceneColor.resource || !lightsUse.IsValid() || !depth.resource || !normal.resource || !material.resource || !albedo.resource
		|| !ids.resource || rect.width <= 0 || rect.height <= 0 || !Traceable( graph, rt, gpuScene ) ) {
		return false;
	}
	if ( !screenLight ) {
		// the alphas as the interactions blend them: the scene's the larger, the light target's a sum of penumbrae
		const std::array<d3d12PassBlend_t, 2> blends = { d3d12PassBlend_t::ADD_MAX_ALPHA, d3d12PassBlend_t::ADD };
		screenLight = passes.CreatePipeline( passes.Stage( "internal_screenLight" ).code, d3d12TargetId_t::HDR_FORMAT,
			static_cast<uint8>( D3D12_COLOR_WRITE_ENABLE_ALL ), L"doom3 screen lights", blends );
	}
	if ( !screenLight || !clusters.Build( graph, gpuScene, view, viewport, groups ) ) {
		return false;
	}
	const lightClusterGrid_t grid = clusters.Grid();
	if ( grid.numLights == 0 ) {
		// the table holds none of the view's lights: their interactions draw them
		return false;
	}

	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t colorUse = graph.Import( "SceneColor", { sceneColor.resource.Get(), &sceneColor.state, sceneColor.srv, {}, scene.Rtv( false, true ), sceneWidth, sceneHeight } );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t normalUse = graph.Import( "GBuffer normal", { normal.resource.Get(), &normal.state, normal.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t materialUse = graph.Import( "GBuffer material", { material.resource.Get(), &material.state, material.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t albedoUse = graph.Import( "GBuffer albedo", { albedo.resource.Get(), &albedo.state, albedo.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t idUse = graph.Import( "GBuffer id", { ids.resource.Get(), &ids.state, ids.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t lights = graph.Import( "gpu scene lights", { gpuScene.LightBuffer(), &gpuScene.LightBufferState(), gpuScene.LightBufferSrv(), {}, {}, 0, 0 } );
	const d3d12GraphResource_t clusterUse = graph.Import( "light clusters", { clusters.Buffer(), &clusters.BufferState(), clusters.BufferSrv(), {}, {}, 0, 0 } );
	std::vector<d3d12GraphUse_t> uses = { { depthUse, d3d12GraphAccess_t::DEPTH_READ }, { normalUse, d3d12GraphAccess_t::SRV },
		{ materialUse, d3d12GraphAccess_t::SRV }, { albedoUse, d3d12GraphAccess_t::SRV }, { idUse, d3d12GraphAccess_t::SRV },
		{ lights, d3d12GraphAccess_t::SRV }, { clusterUse, d3d12GraphAccess_t::SRV }, { colorUse, d3d12GraphAccess_t::RTV, 0 },
		{ lightsUse, d3d12GraphAccess_t::RTV, 0 } };
	const rtSceneImports_t imports = ImportScene( graph, rt, gpuScene, buffers, uses );

	screenLightParms_t base = {};
	memcpy( base.clipToWorld, view.clipToWorld, sizeof( base.clipToWorld ) );
	base.origin[0] = view.origin[0];
	base.origin[1] = view.origin[1];
	base.origin[2] = view.origin[2];
	base.origin[3] = view.pixelSpread;
	base.viewport[0] = static_cast<float>( viewport.x );
	base.viewport[1] = static_cast<float>( viewport.y );
	base.viewport[2] = static_cast<float>( viewport.width );
	base.viewport[3] = static_cast<float>( viewport.height );
	base.projection[0] = view.viewToClip[10];
	base.projection[1] = view.viewToClip[14];
	base.nearDepth = grid.nearDepth;
	base.preExposure = preExposure;
	base.penumbraScale = settings.penumbraScale;
	base.leastLight = settings.leastLight;
	base.noiseSequence = settings.noiseSequence;
	base.numLights = static_cast<uint32>( grid.numLights );
	base.verticesSrv = rt.StaticVerticesSrv().index;
	base.indexesSrv = rt.StaticIndexesSrv().index;
	base.frameVerticesSrv = rt.FrameVerticesSrv().index;
	base.frameIndexesSrv = rt.FrameIndexesSrv().index;
	base.words = static_cast<uint32>( grid.words );
	base.tiles[0] = static_cast<uint32>( grid.tilesX );
	base.tiles[1] = static_cast<uint32>( grid.tilesY );
	base.noiseSrv = textures.SampledView( noise, textureKind_t::TEX_2D ).index;
	base.linearSampler = linearSampler;
	base.clampSampler = clampSampler;
	ID3D12PipelineState * pso = screenLight.Get();
	const std::array<d3d12GraphResource_t, 2> targets = { colorUse, lightsUse };
	graph.AddPass( "screen lights", d3d12GraphPass_t::RASTER, uses, [pso, rect, base, depthUse, normalUse, materialUse, albedoUse, idUse, lights, clusterUse, targets, imports]( idD3D12GraphContext & context ) {
		screenLightParms_t parms = base;
		parms.tlasSrv = context.Srv( imports.tlas );
		parms.recordsSrv = context.Srv( imports.records );
		parms.sceneMaterialsSrv = context.Srv( imports.materials );
		parms.instancesSrv = imports.table.IsValid() ? context.Srv( imports.table ) : 0;
		parms.skinnedSrv = imports.skinned.IsValid() ? context.Srv( imports.skinned ) : 0;
		parms.lightsSrv = context.Srv( lights );
		parms.clustersSrv = context.Srv( clusterUse );
		parms.depthSrv = context.Srv( depthUse );
		parms.normalSrv = context.Srv( normalUse );
		parms.materialSrv = context.Srv( materialUse );
		parms.albedoSrv = context.Srv( albedoUse );
		parms.idSrv = context.Srv( idUse );
		const d3d12UploadSpan_t span = context.Parms( parms );
		context.Draw( *pso, targets, 0, rect, span );
	} );
	graph.FlushPoint( groups );
	return true;
}

void idD3D12RtPasses::Reflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history, idD3D12RayTracing & rt,
	idD3D12GpuScene & gpuScene, const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport, float preExposure,
	idD3D12DebugGroups * groups ) {
	const idD3D12ParallelPasses parallel( graph ); // RG7
	TraceReflections( graph, scene, history, rt, gpuScene, settings, view, viewport, groups );
	CompositeReflections( graph, scene, settings, view, viewport, preExposure, groups );
}

// A mirror's image goes from the rays to the composite as it is, the same every frame. The glossy pixels' go through
// NRD, or into r_rtReference's plain mean.
void idD3D12RtPasses::TraceReflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history, idD3D12RayTracing & rt,
	idD3D12GpuScene & gpuScene, const rtReflectionSettings_t & settings, const rtView_t & view, const renderRect_t & viewport,
	idD3D12DebugGroups * groups ) {
	reflectionTrace.reset();
	idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & normal = scene.GBuffer( 0 );
	idD3D12SceneTarget::surface_t & material = scene.GBuffer( 1 );
	idD3D12SceneTarget::surface_t & ids = scene.GBuffer( idD3D12SceneTarget::GBUFFER_ID );
	const renderRect_t rect = SceneRect( scene, viewport );
	if ( !settings.enabled || !sceneColor.resource || !depth.resource || !normal.resource || !material.resource || !ids.resource
		|| rect.width <= 0 || rect.height <= 0 || viewport.width <= 0 || viewport.height <= 0 ) {
		return;
	}
	const bool glossy = settings.glossy;
	const bool reference = glossy && settings.reference;
	const bool useNrd = glossy && !reference && settings.denoiser == rtDenoiser_t::NRD && nrd != nullptr && Whole( rect, viewport );
	const bool checkerboard = useNrd && settings.checkerboard;
	const d3d12ComputePipeline_t * tracePipeline = gpuScene.HasPbr() ? ComputePipeline( reflectPbr, "internal_rtReflect_pbr", L"doom3 rt reflect pbr" )
																	 : ComputePipeline( reflect, "internal_rtReflect", L"doom3 rt reflect" );
	if ( tracePipeline == nullptr ) {
		return;
	}

	const uint32 width = static_cast<uint32>( rect.width );
	const uint32 height = static_cast<uint32>( rect.height );
	// a frame that cannot be traced shows what NRD or the mean hold, and without them adds nothing
	const bool trace = Traceable( graph, rt, gpuScene );
	if ( !trace && !useNrd && !reference ) {
		return;
	}

	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t normalUse = graph.Import( "GBuffer normal", { normal.resource.Get(), &normal.state, normal.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t materialUse = graph.Import( "GBuffer material", { material.resource.Get(), &material.state, material.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t idUse = graph.Import( "GBuffer id", { ids.resource.Get(), &ids.state, ids.srv, {}, {}, sceneWidth, sceneHeight } );
	d3d12PoolDesc_t desc;
	desc.format = d3d12TargetId_t::HDR_FORMAT;
	desc.width = width;
	desc.height = height;
	desc.unorderedAccess = true;
	const float mirrorRoughness = glossy ? settings.mirrorRoughness : 2.0f;

	// the frame's rays
	d3d12GraphResource_t ray;
	if ( trace ) {
		ray = graph.Create( "rt reflection", desc );
		const traceDepth_t depthRead = TraceDepth( graph, depthUse, sceneWidth, sceneHeight );
		std::vector<d3d12GraphUse_t> uses = { { depthRead.resource, depthRead.access }, { normalUse, d3d12GraphAccess_t::SRV },
			{ materialUse, d3d12GraphAccess_t::SRV }, { idUse, d3d12GraphAccess_t::SRV }, { ray, d3d12GraphAccess_t::UAV, 0 } };
		const rtSceneImports_t imports = ImportScene( graph, rt, gpuScene, buffers, uses );
		d3d12GraphResource_t lights;
		if ( gpuScene.NumLights() > 0 ) {
			lights = graph.Import( "gpu scene lights", { gpuScene.LightBuffer(), &gpuScene.LightBufferState(), gpuScene.LightBufferSrv(), {}, {}, 0, 0 } );
			uses.push_back( { lights, d3d12GraphAccess_t::SRV } );
		}

		d3d12LightGridUse_t grid;
		if ( settings.lightGrid && lightGrid != nullptr ) {
			grid = lightGrid->Use( graph, gpuScene, view );
			if ( grid.grid.IsValid() ) {
				uses.push_back( { grid.grid, d3d12GraphAccess_t::SRV } );
			}
		}
		// only what the indirect light's trace has left: the reflections add no sample
		d3d12GraphResource_t cached;
		if ( settings.cache && cache != nullptr && cache->Held() ) {
			if ( const std::optional<d3d12IrradianceCacheUse_t> read = cache->Use( graph, false ) ) {
				cached = read->entries;
				uses.push_back( { cached, d3d12GraphAccess_t::SRV } );
			}
		}

		rtReflectParms_t base = {};
		memcpy( base.clipToWorld, view.clipToWorld, sizeof( base.clipToWorld ) );
		base.lightGrid[0] = grid.origin[0];
		base.lightGrid[1] = grid.origin[1];
		base.lightGrid[2] = grid.origin[2];
		base.lightGridWords = grid.words;
		base.origin[0] = view.origin[0];
		base.origin[1] = view.origin[1];
		base.origin[2] = view.origin[2];
		base.origin[3] = view.pixelSpread;
		base.viewport[0] = static_cast<float>( viewport.x );
		base.viewport[1] = static_cast<float>( viewport.y );
		base.viewport[2] = static_cast<float>( viewport.width );
		base.viewport[3] = static_cast<float>( viewport.height );
		base.limits[0] = Max( settings.distance, 1.0f );
		base.limits[1] = settings.maxRoughness;
		base.limits[2] = REFLECTION_FADE;
		base.limits[3] = mirrorRoughness;
		base.verticesSrv = rt.StaticVerticesSrv().index;
		base.indexesSrv = rt.StaticIndexesSrv().index;
		base.frameVerticesSrv = rt.FrameVerticesSrv().index;
		base.frameIndexesSrv = rt.FrameIndexesSrv().index;
		base.numLights = static_cast<uint32>( gpuScene.NumLights() );
		base.linearSampler = linearSampler;
		base.clampSampler = clampSampler;
		base.maxLights = static_cast<uint32>( Max( settings.maxLights, 0 ) );
		base.shadows = settings.shadows ? 1u : 0u;
		base.first[0] = rect.x;
		base.first[1] = rect.y;
		base.size[0] = width;
		base.size[1] = height;
		base.noiseSrv = textures.SampledView( noise, textureKind_t::TEX_2D ).index;
		// without a history every frame draws the same rays
		base.noiseIndex = settings.history ? view.sequence : 0;
		// NRD's WHITE cells: x + the row from the top + its frame index (the sequence) even
		base.flags = checkerboard ? 1u : 0u;
		base.phase = ( height - 1 + view.sequence ) & 1u;
		const uint32 threadsX = checkerboard ? ( width + 1 ) / 2 : width;
		graph.AddPass( "rt reflect", d3d12GraphPass_t::ASYNC_COMPUTE, uses, [tracePipeline, base, depth = depthRead.resource, normalUse, materialUse, idUse, ray, imports, lights, threadsX, grid = grid.grid, cached]( idD3D12GraphContext & context ) {
			rtReflectParms_t parms = base;
			parms.lightGridSrv = grid.IsValid() ? context.Srv( grid ) : 0;
			parms.cacheSrv = cached.IsValid() ? context.Srv( cached ) : 0;
			parms.tlasSrv = context.Srv( imports.tlas );
			parms.recordsSrv = context.Srv( imports.records );
			parms.sceneMaterialsSrv = context.Srv( imports.materials );
			parms.instancesSrv = imports.table.IsValid() ? context.Srv( imports.table ) : 0;
			parms.skinnedSrv = imports.skinned.IsValid() ? context.Srv( imports.skinned ) : 0;
			parms.lightsSrv = lights.IsValid() ? context.Srv( lights ) : 0;
			parms.depthSrv = context.Srv( depth );
			parms.normalSrv = context.Srv( normalUse );
			parms.materialSrv = context.Srv( materialUse );
			parms.idSrv = context.Srv( idUse );
			parms.outputUav = context.Uav( ray );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( *tracePipeline, &span, threadsX, parms.size[1] );
		} );
	}

	// NRD's output goes to rt composite as it is: its NRD stage unpacks it
	d3d12GraphResource_t filtered = ray;
	std::optional<idD3D12Nrd::reflectionOutput_t> denoised;
	if ( useNrd ) {
		denoised = nrd->Reflections( graph, scene, settings, view, rect, ray );
		filtered = denoised ? denoised->denoised : ray;
	} else if ( reference ) {
		filtered = Accumulate( graph, history, view, rtHistorySlot_t::REFLECTION, width, height, ray, Moved( view ) );
	}
	if ( !filtered.IsValid() ) {
		graph.FlushPoint( groups );
		return;
	}
	const d3d12GraphResource_t rays = denoised ? denoised->rays : d3d12GraphResource_t();
	const d3d12GraphResource_t normalRoughness = denoised ? denoised->normalRoughness : d3d12GraphResource_t();
	const uint64 generation = graph.Generation();
	graph.FlushPoint( groups );
	if ( graph.Generation() == generation ) {
		reflectionTrace = reflectionTrace_t{ generation, viewport, rect, filtered, rays, normalRoughness, denoised.has_value() };
	}
}

void idD3D12RtPasses::CompositeReflections( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const rtReflectionSettings_t & settings,
	const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups ) {
	const std::optional<reflectionTrace_t> traced = std::exchange( reflectionTrace, std::nullopt );
	idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & normal = scene.GBuffer( 0 );
	idD3D12SceneTarget::surface_t & material = scene.GBuffer( 1 );
	idD3D12SceneTarget::surface_t & ids = scene.GBuffer( idD3D12SceneTarget::GBUFFER_ID );
	if ( !traced || traced->generation != graph.Generation() || traced->viewport != viewport || !sceneColor.resource || !ids.resource ) {
		return;
	}
	ID3D12PipelineState * pso = CompositePipeline( !settings.alone, traced->nrdOutput );
	if ( pso == nullptr ) {
		return;
	}
	const renderRect_t rect = traced->rect;
	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t colorUse = graph.Import( "SceneColor", { sceneColor.resource.Get(), &sceneColor.state, sceneColor.srv, {}, scene.Rtv( false, true ), sceneWidth, sceneHeight } );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t normalUse = graph.Import( "GBuffer normal", { normal.resource.Get(), &normal.state, normal.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t materialUse = graph.Import( "GBuffer material", { material.resource.Get(), &material.state, material.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t idUse = graph.Import( "GBuffer id", { ids.resource.Get(), &ids.state, ids.srv, {}, {}, sceneWidth, sceneHeight } );

	rtCompositeParms_t compositeBase = {};
	memcpy( compositeBase.clipToWorld, view.clipToWorld, sizeof( compositeBase.clipToWorld ) );
	compositeBase.origin[0] = view.origin[0];
	compositeBase.origin[1] = view.origin[1];
	compositeBase.origin[2] = view.origin[2];
	compositeBase.viewport[0] = static_cast<float>( viewport.x );
	compositeBase.viewport[1] = static_cast<float>( viewport.y );
	compositeBase.viewport[2] = static_cast<float>( viewport.width );
	compositeBase.viewport[3] = static_cast<float>( viewport.height );
	compositeBase.limits[0] = settings.maxRoughness;
	compositeBase.limits[1] = REFLECTION_FADE;
	compositeBase.limits[2] = settings.scale * preExposure;
	compositeBase.first[0] = rect.x;
	compositeBase.first[1] = rect.y;
	compositeBase.rows = static_cast<uint32>( rect.height );
	const d3d12GraphResource_t filtered = traced->filtered;
	const d3d12GraphResource_t rays = traced->rays;
	const d3d12GraphResource_t normalRoughness = traced->normalRoughness;
	compositeBase.flags = rays.IsValid() ? 1u : 0u;
	std::vector<d3d12GraphUse_t> compositeUses = { { filtered, d3d12GraphAccess_t::SRV }, { depthUse, d3d12GraphAccess_t::DEPTH_READ },
		{ normalUse, d3d12GraphAccess_t::SRV }, { materialUse, d3d12GraphAccess_t::SRV }, { idUse, d3d12GraphAccess_t::SRV },
		{ colorUse, d3d12GraphAccess_t::RTV, 0 } };
	for ( const d3d12GraphResource_t read : { rays, normalRoughness } ) {
		if ( read.IsValid() ) {
			compositeUses.push_back( { read, d3d12GraphAccess_t::SRV } );
		}
	}
	graph.AddPass( "rt composite", d3d12GraphPass_t::RASTER, compositeUses,
		[pso, compositeBase, filtered, depthUse, normalUse, materialUse, idUse, colorUse, rays, normalRoughness, rect]( idD3D12GraphContext & context ) {
			rtCompositeParms_t parms = compositeBase;
			parms.reflectionSrv = context.Srv( filtered );
			parms.depthSrv = context.Srv( depthUse );
			parms.normalSrv = context.Srv( normalUse );
			parms.materialSrv = context.Srv( materialUse );
			parms.idSrv = context.Srv( idUse );
			parms.raysSrv = rays.IsValid() ? context.Srv( rays ) : 0;
			parms.normalRoughnessSrv = normalRoughness.IsValid() ? context.Srv( normalRoughness ) : 0;
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Draw( *pso, colorUse, 0, rect, span );
		} );
	graph.FlushPoint( groups );
}

// The guides are a texel per stride pixels of rect, for this graph only.
std::optional<idD3D12RtPasses::guideUses_t> idD3D12RtPasses::AddGuides( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene,
	const rtView_t & view, const renderRect_t & viewport, const renderRect_t & rect, uint32 stride ) {
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & albedo = scene.GBuffer( 3 );
	if ( !depth.resource || !albedo.resource ) {
		return std::nullopt;
	}
	const d3d12ComputePipeline_t * pipeline = ComputePipeline( guides, "internal_rtGuides", L"doom3 rt guides" );
	if ( pipeline == nullptr ) {
		return std::nullopt;
	}

	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const uint32 width = ( static_cast<uint32>( rect.width ) + stride - 1 ) / stride;
	const uint32 height = ( static_cast<uint32>( rect.height ) + stride - 1 ) / stride;
	d3d12PoolDesc_t desc;
	desc.format = GUIDES_FORMAT;
	desc.width = width;
	desc.height = height;
	desc.unorderedAccess = true;
	guideUses_t made;
	made.guides = graph.Create( "rt guides", desc );
	desc.format = SLOPE_FORMAT;
	made.slope = graph.Create( "rt slope", desc );

	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t albedoUse = graph.Import( "GBuffer albedo", { albedo.resource.Get(), &albedo.state, albedo.srv, {}, {}, sceneWidth, sceneHeight } );
	rtGuidesParms_t base = {};
	memcpy( base.clipToWorld, view.clipToWorld, sizeof( base.clipToWorld ) );
	base.viewport[0] = static_cast<float>( viewport.x );
	base.viewport[1] = static_cast<float>( viewport.y );
	base.viewport[2] = static_cast<float>( viewport.width );
	base.viewport[3] = static_cast<float>( viewport.height );
	base.origin[0] = view.origin[0];
	base.origin[1] = view.origin[1];
	base.origin[2] = view.origin[2];
	base.first[0] = rect.x;
	base.first[1] = rect.y;
	base.size[0] = width;
	base.size[1] = height;
	base.stride = stride;
	graph.AddPass( "rt guides", d3d12GraphPass_t::COMPUTE, { { depthUse, d3d12GraphAccess_t::DEPTH_READ }, { albedoUse, d3d12GraphAccess_t::SRV }, { made.guides, d3d12GraphAccess_t::UAV, 0 }, { made.slope, d3d12GraphAccess_t::UAV, 0 } },
		[pipeline, base, depthUse, albedoUse, made]( idD3D12GraphContext & context ) {
			rtGuidesParms_t parms = base;
			parms.depthSrv = context.Srv( depthUse );
			parms.albedoSrv = context.Srv( albedoUse );
			parms.guidesUav = context.Uav( made.guides );
			parms.slopeUav = context.Uav( made.slope );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( *pipeline, &span, parms.size[0], parms.size[1] );
		} );
	return made;
}

idD3D12RtPasses::traceDepth_t idD3D12RtPasses::TraceDepth( idD3D12RenderGraph & graph, d3d12GraphResource_t depth, uint32 width, uint32 height ) {
	if ( !graph.AsyncCompute() ) {
		return { depth, d3d12GraphAccess_t::DEPTH_READ };
	}
	// a batch spans the views up to a sync point: the next view's depth pass writes the depth again
	const depthCopied_t key = { graph.Generation(), graph.Batch(), depth, graph.LastWrite( depth ), width, height, {} };
	if ( depthCopied && depthCopied->Same( key ) ) {
		return { depthCopied->copy, d3d12GraphAccess_t::SRV };
	}
	const d3d12ComputePipeline_t * pipeline = ComputePipeline( depthCopy, "internal_rtDepth", L"doom3 rt depth" );
	if ( pipeline == nullptr ) {
		return { depth, d3d12GraphAccess_t::DEPTH_READ };
	}
	d3d12PoolDesc_t desc;
	desc.format = DXGI_FORMAT_R32_FLOAT;
	desc.width = width;
	desc.height = height;
	desc.unorderedAccess = true;
	const d3d12GraphResource_t copy = graph.Create( "rt depth", desc );
	rtDepthParms_t base = {};
	base.size[0] = width;
	base.size[1] = height;
	graph.AddPass( "rt depth", d3d12GraphPass_t::COMPUTE, { { depth, d3d12GraphAccess_t::DEPTH_READ }, { copy, d3d12GraphAccess_t::UAV, 0 } },
		[pipeline, base, depth, copy]( idD3D12GraphContext & context ) {
			rtDepthParms_t parms = base;
			parms.depthSrv = context.Srv( depth );
			parms.outputUav = context.Uav( copy );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( *pipeline, &span, parms.size[0], parms.size[1] );
		} );
	depthCopied = key;
	depthCopied->copy = copy;
	return { copy, d3d12GraphAccess_t::SRV };
}

// The mean is read from the frame before and written for the next one; a screenshot's (view.store false) lives for
// the graph only, and the eye's mean stays as it was.
d3d12GraphResource_t idD3D12RtPasses::Accumulate( idD3D12RenderGraph & graph, idD3D12RtHistory & history, const rtView_t & view,
	rtHistorySlot_t slot, uint32 width, uint32 height, d3d12GraphResource_t signal, bool restart ) {
	const d3d12ComputePipeline_t * pipeline = ComputePipeline( accumulate, "internal_rtAccumulate", L"doom3 rt accumulate" );
	const idD3D12RtHistory::use_t held = history.Use( slot, MEAN_FORMAT, width, height, view );
	const bool read = !restart && held.previous != nullptr;
	if ( pipeline == nullptr || ( !signal.IsValid() && !read ) ) {
		return {};
	}
	const size_t index = static_cast<size_t>( slot );
	const uint32 frames = ( read ? held.frames : 0 ) + ( signal.IsValid() ? 1 : 0 );
	d3d12GraphResource_t mean;
	if ( view.store && held.next != nullptr ) {
		mean = ImportHistory( graph, MEAN_NAMES[index], *held.next, width, height );
		history.Written( slot, view, frames );
	} else {
		d3d12PoolDesc_t desc;
		desc.format = MEAN_FORMAT;
		desc.width = width;
		desc.height = height;
		desc.unorderedAccess = true;
		mean = graph.Create( MEAN_NAMES[index], desc );
	}
	std::vector<d3d12GraphUse_t> uses = { { mean, d3d12GraphAccess_t::UAV, 0 } };
	d3d12GraphResource_t before;
	if ( read ) {
		before = ImportHistory( graph, MEAN_BEFORE_NAMES[index], *held.previous, width, height );
		uses.push_back( { before, d3d12GraphAccess_t::SRV } );
	}
	if ( signal.IsValid() ) {
		uses.push_back( { signal, d3d12GraphAccess_t::SRV } );
	}
	rtAccumulateParms_t base = {};
	base.size[0] = width;
	base.size[1] = height;
	base.weight = 1.0f / static_cast<float>( Max( frames, 1u ) );
	base.flags = ( read ? 1u : 0u ) | ( signal.IsValid() ? 0u : 2u );
	const d3d12GraphPass_t type = ( slot == rtHistorySlot_t::SHADOW ) ? d3d12GraphPass_t::COMPUTE : d3d12GraphPass_t::ASYNC_COMPUTE;
	graph.AddPass( MEAN_NAMES[index], type, uses, [pipeline, base, signal, before, mean]( idD3D12GraphContext & context ) {
		rtAccumulateParms_t parms = base;
		parms.signalSrv = signal.IsValid() ? context.Srv( signal ) : 0;
		parms.meanSrv = before.IsValid() ? context.Srv( before ) : 0;
		parms.meanUav = context.Uav( mean );
		const d3d12UploadSpan_t span = context.Parms( parms );
		context.Dispatch( *pipeline, &span, parms.size[0], parms.size[1] );
	} );
	return mean;
}

// The ratio is a signal of its own so that a filter can work on it and leave the scene's detail.
void idD3D12RtPasses::Shadows( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history,
	const rtShadowSettings_t & settings, const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups ) {
	const idD3D12ParallelPasses parallel( graph ); // RG7
	idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
	const renderRect_t rect = SceneRect( scene, viewport );
	const d3d12GraphResource_t lightsUse = LightsUse( graph, scene, false );
	if ( !settings.enabled || !sceneColor.resource || !lightsUse.IsValid() || rect.width <= 0 || rect.height <= 0 ) {
		return;
	}
	ID3D12PipelineState * ratioPso = ShadowRatioPipeline();
	if ( ratioPso == nullptr ) {
		return;
	}

	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t colorUse = graph.Import( "SceneColor", { sceneColor.resource.Get(), &sceneColor.state, sceneColor.srv, {}, scene.Rtv( false, true ), sceneWidth, sceneHeight } );
	// R18: NRD packs what is left itself and rt shadow apply unpacks SIGMA's output; the ratio is drawn for the other
	// ways, r_rtReference's plain mean (which a frame without rays leaves as it is) or none, and for r_rtDebug 6's reach
	std::optional<d3d12GraphResource_t> denoised;
	if ( !settings.reference && settings.denoiser == rtDenoiser_t::NRD && nrd != nullptr && Whole( rect, viewport ) ) {
		denoised = nrd->Shadows( graph, scene, settings, view, rect, colorUse, lightsUse );
	}
	ID3D12PipelineState * applyPso = ShadowApplyPipeline( settings.show, denoised.has_value() );
	if ( applyPso == nullptr ) {
		graph.FlushPoint( groups );
		return;
	}
	const uint32 width = static_cast<uint32>( rect.width );
	const uint32 height = static_cast<uint32>( rect.height );
	d3d12GraphResource_t ratio;
	if ( !denoised || settings.show ) {
		d3d12PoolDesc_t desc;
		desc.format = d3d12TargetId_t::HDR_FORMAT;
		desc.width = width;
		desc.height = height;
		desc.renderTarget = true;
		ratio = graph.Create( "rt shadow ratio", desc );
		const rtShadowRatioParms_t ratioBase = { { rect.x, rect.y }, 0, 0 };
		const renderRect_t ratioRect = { 0, 0, rect.width, rect.height };
		graph.AddPass( "rt shadow ratio", d3d12GraphPass_t::RASTER, { { colorUse, d3d12GraphAccess_t::SRV }, { lightsUse, d3d12GraphAccess_t::SRV }, { ratio, d3d12GraphAccess_t::RTV, 0 } }, [ratioPso, ratioBase, colorUse, lightsUse, ratio, ratioRect]( idD3D12GraphContext & context ) {
			rtShadowRatioParms_t parms = ratioBase;
			parms.sceneSrv = context.Srv( colorUse );
			parms.lightsSrv = context.Srv( lightsUse );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Draw( *ratioPso, ratio, 0, ratioRect, span );
		} );
	}
	d3d12GraphResource_t left = denoised.value_or( ratio );
	if ( settings.reference ) {
		const d3d12GraphResource_t mean = Accumulate( graph, history, view, rtHistorySlot_t::SHADOW, width, height,
			view.held ? d3d12GraphResource_t() : ratio, Moved( view ) );
		left = mean.IsValid() ? mean : ratio;
	}

	rtShadowApplyParms_t applyBase = {};
	applyBase.first[0] = rect.x;
	applyBase.first[1] = rect.y;
	applyBase.show = settings.show ? preExposure : 0.0f;
	applyBase.rows = height;
	const d3d12GraphResource_t reach = settings.show ? ratio : d3d12GraphResource_t();
	std::vector<d3d12GraphUse_t> applyUses = { { left, d3d12GraphAccess_t::SRV }, { colorUse, d3d12GraphAccess_t::RTV, 0 } };
	if ( reach.IsValid() && reach != left ) {
		applyUses.push_back( { reach, d3d12GraphAccess_t::SRV } );
	}
	graph.AddPass( "rt shadow apply", d3d12GraphPass_t::RASTER, applyUses, [applyPso, applyBase, reach, left, colorUse, rect]( idD3D12GraphContext & context ) {
		rtShadowApplyParms_t parms = applyBase;
		parms.ratioSrv = context.Srv( left );
		parms.reachSrv = reach.IsValid() ? context.Srv( reach ) : 0;
		const d3d12UploadSpan_t span = context.Parms( parms );
		context.Draw( *applyPso, colorUse, 0, rect, span );
	} );
	graph.FlushPoint( groups );
}

void idD3D12RtPasses::Indirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history, idD3D12RayTracing & rt,
	idD3D12GpuScene & gpuScene, const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport, float preExposure,
	idD3D12DebugGroups * groups ) {
	const idD3D12ParallelPasses parallel( graph ); // RG7
	TraceIndirect( graph, scene, history, rt, gpuScene, settings, view, viewport, preExposure, groups );
	CompositeIndirect( graph, scene, settings, view, viewport, preExposure, groups );
}

// The grid is a texel per stride pixels of rect, its block's first pixel. Its rays go through NRD, into
// r_rtReference's plain means, or as they are: the chroma is the upsample's aux as rt indirect writes it.
void idD3D12RtPasses::TraceIndirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, idD3D12RtHistory & history, idD3D12RayTracing & rt,
	idD3D12GpuScene & gpuScene, const rtIndirectSettings_t & settings, const rtView_t & view, const renderRect_t & viewport, float preExposure,
	idD3D12DebugGroups * groups ) {
	indirectTrace.reset();
	idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & normal = scene.GBuffer( 0 );
	idD3D12SceneTarget::surface_t & albedo = scene.GBuffer( 3 );
	const renderRect_t rect = SceneRect( scene, viewport );
	if ( !settings.enabled || !sceneColor.resource || !depth.resource || !normal.resource || !albedo.resource
		|| rect.width <= 0 || rect.height <= 0 || viewport.width <= 0 || viewport.height <= 0 ) {
		return;
	}
	const bool reference = settings.reference;
	const bool useNrd = !reference && settings.denoiser == rtDenoiser_t::NRD && nrd != nullptr && Whole( rect, viewport );
	const bool pbr = gpuScene.HasPbr();
	const d3d12ComputePipeline_t * tracePipeline = nullptr;
	if ( settings.bounces > 0 ) {
		tracePipeline = pbr ? ComputePipeline( indirectBouncesPbr, "internal_rtIndirect_bounces_pbr", L"doom3 rt indirect bounces pbr" )
							: ComputePipeline( indirectBounces, "internal_rtIndirect_bounces", L"doom3 rt indirect bounces" );
	} else {
		tracePipeline = pbr ? ComputePipeline( indirectPbr, "internal_rtIndirect_pbr", L"doom3 rt indirect pbr" )
							: ComputePipeline( indirect, "internal_rtIndirect", L"doom3 rt indirect" );
	}
	if ( tracePipeline == nullptr ) {
		return;
	}

	const uint32 stride = static_cast<uint32>( Min( Max( settings.stride, 1 ), 4 ) );
	const uint32 width = ( static_cast<uint32>( rect.width ) + stride - 1 ) / stride;
	const uint32 height = ( static_cast<uint32>( rect.height ) + stride - 1 ) / stride;
	// a frame that cannot be traced takes what NRD or the means hold
	const bool trace = Traceable( graph, rt, gpuScene );
	if ( !trace && !useNrd && !reference ) {
		return;
	}
	const std::optional<guideUses_t> guide = AddGuides( graph, scene, view, viewport, rect, stride );
	if ( !guide ) {
		return;
	}
	const guideUses_t frame = *guide;

	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t albedoUse = graph.Import( "GBuffer albedo", { albedo.resource.Get(), &albedo.state, albedo.srv, {}, {}, sceneWidth, sceneHeight } );
	d3d12PoolDesc_t desc;
	desc.width = width;
	desc.height = height;
	desc.unorderedAccess = true;
	desc.format = d3d12TargetId_t::HDR_FORMAT;

	// the frame's ray
	d3d12GraphResource_t ray, rayChroma;
	std::optional<d3d12IrradianceCacheUse_t> cacheUse;
	if ( trace ) {
		ray = graph.Create( "rt indirect ray", desc );
		rayChroma = graph.Create( "rt indirect ray chroma", desc );
		const traceDepth_t depthRead = TraceDepth( graph, depthUse, sceneWidth, sceneHeight );
		std::vector<d3d12GraphUse_t> uses = { { depthRead.resource, depthRead.access }, { albedoUse, d3d12GraphAccess_t::SRV },
			{ ray, d3d12GraphAccess_t::UAV, 0 }, { rayChroma, d3d12GraphAccess_t::UAV, 0 } };
		// what any trace of the scene reads: R32's probes take them too
		std::vector<d3d12GraphUse_t> sceneUses;
		const rtSceneImports_t imports = ImportScene( graph, rt, gpuScene, buffers, sceneUses );
		d3d12GraphResource_t lights;
		if ( gpuScene.NumLights() > 0 ) {
			lights = graph.Import( "gpu scene lights", { gpuScene.LightBuffer(), &gpuScene.LightBufferState(), gpuScene.LightBufferSrv(), {}, {}, 0, 0 } );
			sceneUses.push_back( { lights, d3d12GraphAccess_t::SRV } );
		}

		d3d12LightGridUse_t grid;
		if ( settings.lightGrid && lightGrid != nullptr ) {
			grid = lightGrid->Use( graph, gpuScene, view );
			if ( grid.grid.IsValid() ) {
				sceneUses.push_back( { grid.grid, d3d12GraphAccess_t::SRV } );
			}
		}
		uses.insert( uses.end(), sceneUses.begin(), sceneUses.end() );
		// a screenshot reads the cache and adds nothing to it, as it stores no history
		if ( settings.cache && cache != nullptr ) {
			cacheUse = cache->Use( graph, view.store );
			if ( cacheUse ) {
				uses.push_back( { cacheUse->entries, d3d12GraphAccess_t::SRV } );
				if ( cacheUse->accum.IsValid() ) {
					uses.push_back( { cacheUse->accum, d3d12GraphAccess_t::UAV } );
					uses.push_back( { cacheUse->touched, d3d12GraphAccess_t::UAV } );
				}
			}
		}

		rtIndirectParms_t base = {};
		memcpy( base.clipToWorld, view.clipToWorld, sizeof( base.clipToWorld ) );
		base.lightGrid[0] = grid.origin[0];
		base.lightGrid[1] = grid.origin[1];
		base.lightGrid[2] = grid.origin[2];
		base.lightGridWords = grid.words;
		base.exposure = preExposure;
		base.bounces = static_cast<uint32>( Max( settings.bounces, 0 ) );
		if ( cacheUse && cacheUse->accum.IsValid() ) {
			base.cacheCapacity = cacheUse->capacity;
			base.cacheParity = cacheUse->parity;
			base.cachePeriod = idD3D12IrradianceCache::SamplePeriod( width, height );
		}
		base.origin[0] = view.origin[0];
		base.origin[1] = view.origin[1];
		base.origin[2] = view.origin[2];
		base.origin[3] = view.pixelSpread;
		base.viewport[0] = static_cast<float>( viewport.x );
		base.viewport[1] = static_cast<float>( viewport.y );
		base.viewport[2] = static_cast<float>( viewport.width );
		base.viewport[3] = static_cast<float>( viewport.height );
		base.limits[0] = Max( settings.distance, 1.0f );
		base.limits[1] = Max( settings.emissiveScale, 0.0f );
		// the limit is of what the eye sees: the exposed value
		base.limits[2] = ( settings.maxRadiance > 0.0f ) ? settings.maxRadiance / Max( preExposure, 1e-6f ) : 0.0f;
		base.verticesSrv = rt.StaticVerticesSrv().index;
		base.indexesSrv = rt.StaticIndexesSrv().index;
		base.frameVerticesSrv = rt.FrameVerticesSrv().index;
		base.frameIndexesSrv = rt.FrameIndexesSrv().index;
		base.numLights = static_cast<uint32>( gpuScene.NumLights() );
		base.noiseSrv = textures.SampledView( noise, textureKind_t::TEX_2D ).index;
		// without a history every frame draws the same rays
		base.noiseIndex = settings.history ? view.sequence : 0;
		base.linearSampler = linearSampler;
		base.clampSampler = clampSampler;
		base.first[0] = rect.x;
		base.first[1] = rect.y;
		base.size[0] = width;
		base.size[1] = height;
		base.stride = stride;
		const d3d12IrradianceCacheUse_t cached = cacheUse.value_or( d3d12IrradianceCacheUse_t() );
		graph.AddPass( "rt indirect", d3d12GraphPass_t::ASYNC_COMPUTE, uses, [tracePipeline, base, depth = depthRead.resource, albedoUse, ray, rayChroma, imports, lights, grid = grid.grid, cached]( idD3D12GraphContext & context ) {
			rtIndirectParms_t parms = base;
			parms.lightGridSrv = grid.IsValid() ? context.Srv( grid ) : 0;
			parms.cacheSrv = cached.entries.IsValid() ? context.Srv( cached.entries ) : 0;
			parms.cacheAccumUav = cached.accum.IsValid() ? context.Uav( cached.accum ) : 0;
			parms.cacheTouchedUav = cached.touched.IsValid() ? context.Uav( cached.touched ) : 0;
			parms.tlasSrv = context.Srv( imports.tlas );
			parms.recordsSrv = context.Srv( imports.records );
			parms.sceneMaterialsSrv = context.Srv( imports.materials );
			parms.instancesSrv = imports.table.IsValid() ? context.Srv( imports.table ) : 0;
			parms.skinnedSrv = imports.skinned.IsValid() ? context.Srv( imports.skinned ) : 0;
			parms.lightsSrv = lights.IsValid() ? context.Srv( lights ) : 0;
			parms.depthSrv = context.Srv( depth );
			parms.albedoSrv = context.Srv( albedoUse );
			parms.amountUav = context.Uav( ray );
			parms.chromaUav = context.Uav( rayChroma );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Dispatch( *tracePipeline, &span, parms.size[0], parms.size[1] );
		} );
		if ( cacheUse && cacheUse->accum.IsValid() ) {
			cache->Resolve( graph, *cacheUse, view, preExposure, settings.cacheHistory );
		}

		// R32: the probes after the cache, which their hits read; a screenshot leaves them as they are
		const d3d12ComputePipeline_t * volumePipeline = nullptr;
		if ( settings.volume && volume != nullptr && view.store ) {
			volumePipeline = pbr ? ComputePipeline( volumeTracePbr, "internal_rtVolume_pbr", L"doom3 rt volume pbr" )
								 : ComputePipeline( volumeTrace, "internal_rtVolume", L"doom3 rt volume" );
		}
		const d3d12GraphResource_t probes = ( volumePipeline != nullptr ) ? volume->Use( graph ) : d3d12GraphResource_t();
		if ( probes.IsValid() ) {
			std::vector<d3d12GraphUse_t> volumeUses = sceneUses;
			volumeUses.push_back( { probes, d3d12GraphAccess_t::UAV } );
			const d3d12GraphResource_t cacheEntries = cacheUse ? cacheUse->entries : d3d12GraphResource_t();
			if ( cacheEntries.IsValid() ) {
				volumeUses.push_back( { cacheEntries, d3d12GraphAccess_t::SRV } );
			}
			rtVolumeParms_t volumeBase = {};
			volumeBase.eye[0] = view.origin[0];
			volumeBase.eye[1] = view.origin[1];
			volumeBase.eye[2] = view.origin[2];
			volumeBase.limits[0] = base.limits[0];
			volumeBase.limits[1] = base.limits[1];
			volumeBase.lightGrid[0] = grid.origin[0];
			volumeBase.lightGrid[1] = grid.origin[1];
			volumeBase.lightGrid[2] = grid.origin[2];
			volumeBase.lightGridWords = grid.words;
			volumeBase.verticesSrv = base.verticesSrv;
			volumeBase.indexesSrv = base.indexesSrv;
			volumeBase.frameVerticesSrv = base.frameVerticesSrv;
			volumeBase.frameIndexesSrv = base.frameIndexesSrv;
			volumeBase.numLights = base.numLights;
			volumeBase.linearSampler = linearSampler;
			volumeBase.clampSampler = clampSampler;
			volumeBase.frame = view.sequence;
			volume->Updated( idVec3( view.origin[0], view.origin[1], view.origin[2] ) );
			graph.AddPass( "rt volume", d3d12GraphPass_t::ASYNC_COMPUTE, volumeUses, [volumePipeline, volumeBase, imports, lights, grid = grid.grid, cacheEntries, probes]( idD3D12GraphContext & context ) {
				rtVolumeParms_t parms = volumeBase;
				parms.tlasSrv = context.Srv( imports.tlas );
				parms.recordsSrv = context.Srv( imports.records );
				parms.sceneMaterialsSrv = context.Srv( imports.materials );
				parms.instancesSrv = imports.table.IsValid() ? context.Srv( imports.table ) : 0;
				parms.skinnedSrv = imports.skinned.IsValid() ? context.Srv( imports.skinned ) : 0;
				parms.lightsSrv = lights.IsValid() ? context.Srv( lights ) : 0;
				parms.lightGridSrv = grid.IsValid() ? context.Srv( grid ) : 0;
				parms.cacheSrv = cacheEntries.IsValid() ? context.Srv( cacheEntries ) : 0;
				parms.probesUav = context.Uav( probes );
				const d3d12UploadSpan_t span = context.Parms( parms );
				context.Dispatch( *volumePipeline, &span, idD3D12IrradianceVolume::PROBES / 4 * idD3D12IrradianceVolume::RAYS, 1 );
			} );
		}
	}

	d3d12GraphResource_t filtered = ray;
	d3d12GraphResource_t spread = rayChroma;
	if ( useNrd ) {
		const std::optional<idD3D12Nrd::indirectOutput_t> denoised = nrd->Indirect( graph, scene, settings, view, rect, stride, ray, rayChroma );
		if ( denoised ) {
			filtered = denoised->amount;
			spread = denoised->aux;
		}
	} else if ( reference ) {
		const bool moved = Moved( view );
		filtered = Accumulate( graph, history, view, rtHistorySlot_t::INDIRECT_AMOUNT, width, height, ray, moved );
		spread = Accumulate( graph, history, view, rtHistorySlot_t::INDIRECT_AUX, width, height, rayChroma, moved );
	}
	if ( !filtered.IsValid() || !spread.IsValid() ) {
		graph.FlushPoint( groups );
		return;
	}
	const uint64 generation = graph.Generation();
	graph.FlushPoint( groups );
	if ( graph.Generation() == generation ) {
		indirectTrace = indirectTrace_t{ generation, viewport, rect, stride, width, height, filtered, spread, frame };
	}
}

void idD3D12RtPasses::CompositeIndirect( idD3D12RenderGraph & graph, idD3D12SceneTarget & scene, const rtIndirectSettings_t & settings,
	const rtView_t & view, const renderRect_t & viewport, float preExposure, idD3D12DebugGroups * groups ) {
	const std::optional<indirectTrace_t> traced = std::exchange( indirectTrace, std::nullopt );
	idD3D12SceneTarget::surface_t & sceneColor = scene.Color( true );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	idD3D12SceneTarget::surface_t & normal = scene.GBuffer( 0 );
	idD3D12SceneTarget::surface_t & albedo = scene.GBuffer( 3 );
	if ( !traced || traced->generation != graph.Generation() || traced->viewport != viewport || !sceneColor.resource ) {
		return;
	}
	ID3D12PipelineState * pso = UpsamplePipeline( !settings.alone );
	if ( pso == nullptr ) {
		return;
	}
	const renderRect_t rect = traced->rect;
	const uint32 stride = traced->stride;
	const uint32 width = traced->width;
	const uint32 height = traced->height;
	const d3d12GraphResource_t filtered = traced->filtered;
	const d3d12GraphResource_t spread = traced->spread;
	const guideUses_t frame = traced->guides;
	const uint32 sceneWidth = static_cast<uint32>( scene.Width() );
	const uint32 sceneHeight = static_cast<uint32>( scene.Height() );
	const d3d12GraphResource_t colorUse = graph.Import( "SceneColor", { sceneColor.resource.Get(), &sceneColor.state, sceneColor.srv, {}, scene.Rtv( false, true ), sceneWidth, sceneHeight } );
	const d3d12GraphResource_t depthUse = graph.Import( "Depth", { depth.resource.Get(), &depth.state, depth.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t normalUse = graph.Import( "GBuffer normal", { normal.resource.Get(), &normal.state, normal.srv, {}, {}, sceneWidth, sceneHeight } );
	const d3d12GraphResource_t albedoUse = graph.Import( "GBuffer albedo", { albedo.resource.Get(), &albedo.state, albedo.srv, {}, {}, sceneWidth, sceneHeight } );

	rtUpsampleParms_t upsampleBase = {};
	memcpy( upsampleBase.clipToWorld, view.clipToWorld, sizeof( upsampleBase.clipToWorld ) );
	upsampleBase.origin[0] = view.origin[0];
	upsampleBase.origin[1] = view.origin[1];
	upsampleBase.origin[2] = view.origin[2];
	upsampleBase.viewport[0] = static_cast<float>( viewport.x );
	upsampleBase.viewport[1] = static_cast<float>( viewport.y );
	upsampleBase.viewport[2] = static_cast<float>( viewport.width );
	upsampleBase.viewport[3] = static_cast<float>( viewport.height );
	upsampleBase.first[0] = rect.x;
	upsampleBase.first[1] = rect.y;
	upsampleBase.size[0] = width;
	upsampleBase.size[1] = height;
	upsampleBase.stride = stride;
	upsampleBase.scale = Max( settings.scale, 0.0f ) * preExposure;
	upsampleBase.flags = settings.alone ? 1u : 0u;
	graph.AddPass( "rt indirect upsample", d3d12GraphPass_t::RASTER, { { filtered, d3d12GraphAccess_t::SRV }, { spread, d3d12GraphAccess_t::SRV }, { frame.guides, d3d12GraphAccess_t::SRV }, { frame.slope, d3d12GraphAccess_t::SRV }, { depthUse, d3d12GraphAccess_t::DEPTH_READ }, { normalUse, d3d12GraphAccess_t::SRV }, { albedoUse, d3d12GraphAccess_t::SRV }, { colorUse, d3d12GraphAccess_t::RTV, 0 } },
		[pso, upsampleBase, filtered, spread, frame, depthUse, normalUse, albedoUse, colorUse, rect]( idD3D12GraphContext & context ) {
			rtUpsampleParms_t parms = upsampleBase;
			parms.amountSrv = context.Srv( filtered );
			parms.auxSrv = context.Srv( spread );
			parms.guidesSrv = context.Srv( frame.guides );
			parms.slopeSrv = context.Srv( frame.slope );
			parms.depthSrv = context.Srv( depthUse );
			parms.normalSrv = context.Srv( normalUse );
			parms.albedoSrv = context.Srv( albedoUse );
			const d3d12UploadSpan_t span = context.Parms( parms );
			context.Draw( *pso, colorUse, 0, rect, span );
		} );
	graph.FlushPoint( groups );
}
