// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Draw.h"
#include "d3d12_RenderGraph.h"
#include "d3d12_Skinning.h"

namespace {

// Small, so the GPU starts early in the frame; r_d3d12SubmitDraws takes over after it.
constexpr int FIRST_CHUNK_DRAWS = 64;

// A draw whose source colour the blend multiplies the target by (a blend light, a subview's mask) writes a
// factor, not light: PreExposure must not scale it.
[[nodiscard]] constexpr bool WritesRadiance( uint64 stateBits ) {
	const uint64 source = stateBits & GLS_SRCBLEND_BITS;
	const uint64 dest = stateBits & GLS_DSTBLEND_BITS;
	return source != GLS_SRCBLEND_DST_COLOR && source != GLS_SRCBLEND_ONE_MINUS_DST_COLOR && dest != GLS_DSTBLEND_SRC_COLOR
		&& dest != GLS_DSTBLEND_ONE_MINUS_SRC_COLOR;
}

// A root CBV reads its cbuffer whole: the parms a stage packs, in 256-byte steps of "constants".
[[nodiscard]] constexpr uint32 ParmBytes( const shaderStageInfo_t & info ) {
	const uint32 bytes = static_cast<uint32>( info.numParms ) * static_cast<uint32>( sizeof( idVec4 ) );
	return ( bytes + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1 ) & ~( D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1 );
}

} // namespace

idD3D12DrawRecorder::idD3D12DrawRecorder( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12Barriers & batch,
	idD3D12SceneTarget & target, idD3D12InternalPasses & internalPasses, idD3D12PipelineFactory & factory, idD3D12ShaderLibrary & library,
	idD3D12BufferStore & bufferStore, idD3D12TextureStore & textureStore, idD3D12UploadPages & constantPages, idD3D12SamplerHeap & samplerHeap ) : device( owner ),
																																				   submitter( submit ),
																																				   barriers( batch ),
																																				   scene( target ),
																																				   passes( internalPasses ),
																																				   pipelines( factory ),
																																				   shaders( library ),
																																				   buffers( bufferStore ),
																																				   textures( textureStore ),
																																				   constants( constantPages ),
																																				   samplers( samplerHeap ) {
}

void idD3D12DrawRecorder::BeginPass( ID3D12GraphicsCommandList4 & list ) {
	const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::RECORDER );
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv = scene.Dsv();
	if ( GBuffer() ) {
		for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
			idD3D12SceneTarget::surface_t & target = scene.GBuffer( i );
			barriers.Transition( *target.resource.Get(), target.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		idD3D12SceneTarget::surface_t & color = scene.Color( true );
		barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		barriers.Flush();
		// R14: the scene last, for the black of the surfaces drawn from the tables (R21)
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, idD3D12SceneTarget::GBUFFER_TARGETS + 1> rtvs;
		const auto gbufferRtvs = scene.GBufferRtvs();
		std::ranges::copy( gbufferRtvs, rtvs.begin() );
		rtvs[idD3D12SceneTarget::GBUFFER_TARGETS] = scene.Rtv( false, true );
		list.OMSetRenderTargets( static_cast<UINT>( rtvs.size() ), rtvs.data(), FALSE, &dsv );
	} else if ( Lights() ) {
		for ( idD3D12SceneTarget::surface_t * target : { &scene.Color( true ), &scene.Lights() } ) {
			barriers.Transition( *target->resource.Get(), target->state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		}
		barriers.Flush();
		const auto rtvs = scene.LightsRtvs();
		list.OMSetRenderTargets( static_cast<UINT>( rtvs.size() ), rtvs.data(), FALSE, &dsv );
	} else {
		idD3D12SceneTarget::surface_t & color = scene.Color( hdr );
		barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		barriers.Flush();
		const D3D12_CPU_DESCRIPTOR_HANDLE rtv = scene.Rtv( srgb, hdr );
		list.OMSetRenderTargets( 1, &rtv, FALSE, &dsv );
	}
	bound.passOpen = true;
}

void idD3D12DrawRecorder::BeginScenePass( const char * name, d3d12PassTarget_t target ) {
	assert( !scenePass && ( target == d3d12PassTarget_t::COLOR || ( hdr && ( target == d3d12PassTarget_t::GBUFFER || !hdrGamma ) ) ) );
	EndPass();
	scenePass = { name, target };
}

void idD3D12DrawRecorder::EndScenePass() {
	EndPass();
	scenePass.reset();
}

// The target id in the key changes with the view, so the next draw binds a PSO of the other format.
void idD3D12DrawRecorder::SetSrgb( bool enable ) {
	if ( srgb != enable ) {
		srgb = enable;
		EndPass();
	}
}

// The G-buffer and the light target are the HDR scene's: their scene pass ends with it.
void idD3D12DrawRecorder::SetHdr( bool enable, float scenePreExposure ) {
	EndPass();
	if ( Target() != d3d12PassTarget_t::COLOR ) {
		scenePass.reset();
	}
	hdr = enable;
	hdrGamma = false;
	taaResponsive = false;
	preExposure = scenePreExposure;
}

void idD3D12DrawRecorder::SetHdrGamma( bool enable ) {
	EndPass();
	hdrGamma = enable;
}

// The scene is in GL row order, so the rectangle of shared code is used as it is. glClear obeys
// glDepthMask; the stencil write mask is never changed from 0xFF.
void idD3D12DrawRecorder::Clear( const renderLatch_t & latch, const clearDesc_t & clear ) {
	const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::RECORDER );
	if ( Target() != d3d12PassTarget_t::COLOR ) {
		assert( false ); // R14, R16: nothing clears between BeginGBuffer and EndGBuffer, BeginTracedLights and EndTracedLights
		return;
	}
	const int x0 = Max( clear.rect.x, 0 );
	const int y0 = Max( clear.rect.y, 0 );
	const int x1 = Min( clear.rect.x + clear.rect.width, scene.Width() );
	const int y1 = Min( clear.rect.y + clear.rect.height, scene.Height() );
	if ( x1 <= x0 || y1 <= y0 ) {
		return;
	}
	const uint8 mask = clear.color ? static_cast<uint8>( clear.colorWriteMask & 0xF ) : 0;
	std::array<float, 4> rgba = { clear.rgba[0], clear.rgba[1], clear.rgba[2], clear.rgba[3] };
	if ( hdr && ( !hdrGamma || preExposure != 1.0f ) ) {
		for ( int i = 0; i < 3; i++ ) { // a colour like any other draw's (colorspace.hlsli)
			const float exposed = R_SRGBToLinear( rgba[i] ) * preExposure;
			rgba[i] = hdrGamma ? R_LinearToSRGB( exposed ) : exposed;
		}
	}
	D3D12_CLEAR_FLAGS depthStencil = {};
	if ( clear.depth && ( latch.stateBits & GLS_DEPTHMASK ) == 0 ) {
		depthStencil |= D3D12_CLEAR_FLAG_DEPTH;
	}
	if ( clear.stencil ) {
		depthStencil |= D3D12_CLEAR_FLAG_STENCIL;
	}

	if ( mask == 0xF || depthStencil != 0 ) {
		command_t command;
		command.clearRect = D3D12_RECT{ x0, y0, x1, y1 };
		command.clearRtv = ( mask == 0xF ) ? scene.Rtv( srgb, hdr ) : D3D12_CPU_DESCRIPTOR_HANDLE{};
		command.rgba = rgba;
		command.depthStencil = depthStencil;
		command.stencilValue = clear.stencilValue;
		Emit( command );
	}
	if ( mask != 0 && mask != 0xF ) {
		EndPass(); // an internal pass: after what the open one holds
		idD3D12SceneTarget::surface_t & color = scene.Color( hdr );
		const auto record = [this, &color, rtv = scene.Rtv( srgb, hdr ), id = ColorTarget(), rect = renderRect_t{ x0, y0, x1 - x0, y1 - y0 }, rgba, mask] {
			barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
			passes.MaskedClear( rtv, id, rect, rgba.data(), mask );
		};
		if ( graph != nullptr ) {
			const d3d12GraphImport_t import = { color.resource.Get(), &color.state, color.srv, {}, {}, static_cast<uint32>( scene.Width() ), static_cast<uint32>( scene.Height() ) };
			D3D12_RecordPass( graph, groups, "masked clear", d3d12GraphPass_t::RASTER,
				{ { graph->Import( hdr ? "SceneColor" : "Output", import ), d3d12GraphAccess_t::RTV, 0, true } }, record );
		} else {
			record();
		}
		Invalidate();
	}
}

// The list is opened first: what Reserve finds bound must be what the draw is recorded after.
// A scissor outside the scene (the first frame after a resize still has the old size) writes nothing
// on GL either; D3D12 warns about it (#695).
bool idD3D12DrawRecorder::Drawable( const renderLatch_t & latch, const d3d12Program_t * program ) const {
	const std::array<int, 4> scissor = SceneScissor( latch );
	if ( program == nullptr || device.IsLost() || scissor[0] == scissor[2] || scissor[1] == scissor[3] ) {
		return false;
	}
	// R21: without the tables there is nothing to read the records from
	if ( program->sceneRecords && ( !sceneTables || !sceneUse || !GBuffer() ) ) {
		assert( false );
		return false;
	}
	return true;
}

void idD3D12DrawRecorder::NextDraw() {
	if ( drawsInList >= ChunkLimit() ) {
		firstChunk = false;
		stats.chunkSubmits++;
		if ( graph != nullptr ) {
			chunkDue = true; // RG3: a submit here would cut the frame's graph
			drawsInList = 0;
		} else {
			EndPass(); // the commands go into the list submitted here
			submitter.SubmitChunk();
			const auto kept = declaredParms; // a chunk waits for nothing: R7's parms stay in their page
			static_cast<void>( submitter.List() );
			declaredParms = kept;
		}
	}
	static_cast<void>( submitter.List() );
}

void idD3D12DrawRecorder::Draw( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & shared ) {
	d3d12Program_t * program = shaders.FindProgram( latch.program );
	if ( !Drawable( latch, program ) ) {
		stats.skipped++;
		return;
	}
	// R26: the geometry's first vertex among the skinned ones
	drawCall_t dc = shared;
	if ( dc.layout == LAYOUT_SKINNED_VERT ) {
		const std::optional<uint32> first = ( skinning != nullptr ) ? skinning->Find( dc.vertexBuffer, dc.baseVertex, dc.jointBuffer, dc.jointOffset ) : std::nullopt;
		if ( !first ) {
			stats.skipped++;
			stats.unskinned++;
			return;
		}
		dc.baseVertex = static_cast<int>( *first );
	}
	NextDraw();
	const std::optional<prepared_t> prepared = Prepare( latch, key, dc, *program );
	if ( !prepared ) {
		stats.skipped++;
		return;
	}
	command_t command = Command( *prepared, latch, dc, *program );
	Declare( command, *program );
	Emit( command );
	drawsInList++;
	stats.draws++;
	stats.sceneDraws += program->sceneRecords ? 1 : 0;
}

// One draw of the chunk however many commands it runs.
bool idD3D12DrawRecorder::DrawScene( const renderLatch_t & latch, const pipelineKey_t & key, const drawCall_t & dc, const d3d12SceneRun_t & run ) {
	d3d12Program_t * program = shaders.FindProgram( latch.program );
	// a run's base vertices are into its buffers: R26's skinned vertices would need Find for each
	if ( !Drawable( latch, program ) || !program->sceneRecords || run.signature == nullptr || run.count == 0 || dc.layout == LAYOUT_SKINNED_VERT ) {
		return false;
	}
	NextDraw();
	const std::optional<prepared_t> prepared = Prepare( latch, key, dc, *program );
	if ( !prepared ) {
		return false;
	}
	command_t command = Command( *prepared, latch, dc, *program );
	command.run = run;
	Declare( command, *program );
	Emit( command );
	drawsInList++;
	stats.draws++;
	stats.indirect++;
	stats.indirectCommands += static_cast<int>( run.count );
	stats.sceneDraws += static_cast<int>( run.count );
	return true;
}

void idD3D12DrawRecorder::BeginFrame( int submitDraws ) {
	firstChunk = true;
	chunkDraws = submitDraws;
}

int idD3D12DrawRecorder::ChunkLimit() const {
	if ( chunkDraws <= 0 ) {
		return INT_MAX;
	}
	return firstChunk ? Min( FIRST_CHUNK_DRAWS, chunkDraws ) : chunkDraws;
}

std::optional<idD3D12DrawRecorder::prepared_t> idD3D12DrawRecorder::Prepare( const renderLatch_t & latch, const pipelineKey_t & sharedKey,
	const drawCall_t & dc, d3d12Program_t & program ) {
	assert( dc.parms != nullptr );
	if ( dc.layout == LAYOUT_UNKNOWN || dc.layout >= NUM_VERTEX_LAYOUTS || buffers.Find( dc.vertexBuffer ) == nullptr
		|| buffers.Find( dc.indexBuffer ) == nullptr ) {
		return std::nullopt;
	}
	prepared_t prepared;
	pipelineKey_t key = sharedKey;
	key.program = program.dense;
	key.target = ( GBuffer() ? d3d12TargetId_t::GBuffer() : Lights() ? d3d12TargetId_t::Lights()
																	 : ColorTarget() )
					 .value;
	if ( ( latch.stateBits & GLS_POLYGON_OFFSET ) != 0 && dc.topology == primitive_t::TRIANGLES ) {
		key.depthBias = pipelines.Bias().Slot( latch.polyOfsScale, latch.polyOfsBias );
	}
	if ( !taaResponsive ) {
		key.stateBits &= ~GLS_TAA_RESPONSIVE;
	}
	prepared.key = D3D12_NormalizeKey( key );
	prepared.stencilRef = ( prepared.key.stateBits & GLS_TAA_RESPONSIVE ) != 0 ? D3D12_TAA_RESPONSIVE_STENCIL
																			   : static_cast<uint8>( ( latch.stateBits & GLS_STENCIL_FUNC_REF_BITS ) >> GLS_STENCIL_FUNC_REF_SHIFT );
	prepared.pso = pipelines.Get( program, prepared.key );
	if ( prepared.pso == nullptr ) {
		return std::nullopt;
	}
	prepared.defaultAttribs = ( program.info.attribMask & ~vertexLayouts[dc.layout].attribMask ) != 0;

	// R11: a sampled slot without a texture of its kind reads the black fallback, with sampler 0; so does an
	// incomplete copy (T6), with its own sampler
	bool unbound = false;
	bool incomplete = false;
	uint32 colorFlags = 0;
	if ( hdr ) {
		colorFlags = ( hdrGamma ? d3d12ColorFlags::GAMMA_PHASE : d3d12ColorFlags::HDR_PHASE )
			| ( WritesRadiance( latch.stateBits ) ? d3d12ColorFlags::RADIANCE : 0 );
	}
	for ( int slot = 0; slot < MAX_TEXTURE_SLOTS; slot++ ) {
		const int bit = 1 << slot;
		if ( ( program.info.samplerMask & bit ) == 0 ) {
			continue;
		}
		const bool cube = ( program.info.cubeMask & bit ) != 0;
		const textureKind_t kind = cube ? textureKind_t::TEX_CUBE : textureKind_t::TEX_2D;
		textureHandle_t handle = latch.textures[slot][static_cast<size_t>( kind )];
		const d3d12Texture_t * texture = textures.Find( handle );
		uint32 sampler = 0;
		if ( texture != nullptr && texture->kind == kind ) {
			sampler = ( latch.lodBias != 0.0f ) ? samplers.Biased( texture->samplerSlot, latch.lodBias ) : texture->samplerSlot;
			incomplete |= texture->IncompleteCopy();
			colorFlags |= texture->surface.Linear() ? static_cast<uint32>( bit ) : 0u;
			colorFlags |= texture->surface.RgbDiffuse() ? static_cast<uint32>( bit ) << d3d12ColorFlags::RGB_SLOTS_SHIFT : 0u;
		} else {
			handle = textureHandle_t::NONE;
			sampler = samplers.FallbackSlot();
			unbound = true;
		}
		prepared.textures[slot] = handle;
		prepared.resources.SetTexture( slot, cube, textures.SampledView( handle, kind ).index );
		prepared.resources.SetSampler( slot, sampler );
	}
	// the emissive scale exposes the light a draw adds; a float copy it samples keeps its value, as SceneColor
	// divides by the same constant that SceneOutput multiplies by
	const bool emissive = ( colorFlags & d3d12ColorFlags::RADIANCE ) != 0;
	prepared.resources.SetColor( colorFlags, emissive ? preExposure * latch.emissive : preExposure );
	stats.unboundSlots += unbound ? 1 : 0;
	stats.incompleteBinds += incomplete ? 1 : 0;
	prepared.vertexParmBytes = ParmBytes( program.vertexInfo );
	prepared.fragmentParmBytes = ParmBytes( program.fragmentInfo );
	return prepared;
}

// "constants" add a page rather than wait, so the pass goes on.
std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> idD3D12DrawRecorder::Reserve( const prepared_t & prepared, const renderLatch_t & latch,
	const drawCall_t & dc, const d3d12Program_t & program ) {
	if ( dc.reuseParms && declaredParms && declaredParmsProgram == latch.program ) {
		return *declaredParms;
	}
	std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> parms = { buffers.ZeroParms(), buffers.ZeroParms() };
	const std::array<std::pair<uint32, const shaderStageInfo_t *>, 2> stages = { { { prepared.vertexParmBytes, &program.vertexInfo },
		{ prepared.fragmentParmBytes, &program.fragmentInfo } } };
	for ( size_t stage = 0; stage < stages.size(); stage++ ) {
		const auto [bytes, info] = stages[stage];
		if ( bytes == 0 ) {
			continue;
		}
		const std::optional<d3d12UploadSpan_t> span = constants.Allocate( bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT );
		if ( !span ) {
			common->FatalError( "d3d12: no constants for a draw: the device was lost" );
		}
		R_PackRenderParms( reinterpret_cast<idVec4 *>( span->cpu ), dc.parms, *info );
		parms[stage] = span->gpu;
		stats.parmBytes += bytes;
	}
	declaredParms = parms;
	declaredParmsProgram = latch.program;
	return parms;
}

idD3D12DrawRecorder::command_t idD3D12DrawRecorder::Command( const prepared_t & prepared, const renderLatch_t & latch, const drawCall_t & dc,
	const d3d12Program_t & program ) {
	command_t command;
	command.prepared = prepared;
	command.volumeLit = latch.volumeLit;
	command.parms = Reserve( prepared, latch, dc, program );
	command.dc = dc;
	command.dc.parms = nullptr;
	command.program = latch.program;
	// Prepare found both buffers; the skinned vertices are one buffer whatever the geometry names (R26)
	if ( dc.layout == LAYOUT_SKINNED_VERT ) {
		command.vertexView = skinning->VertexView();
	} else {
		const d3d12Buffer_t & vertex = buffers.Get( dc.vertexBuffer );
		command.vertexView = { vertex.gpu, static_cast<UINT>( vertex.size ), vertexLayouts[dc.layout].stride };
	}
	const d3d12Buffer_t & index = buffers.Get( dc.indexBuffer );
	command.indexView = { index.gpu, static_cast<UINT>( index.size ), DXGI_FORMAT_R32_UINT };
	// a program that neither samples nor reads the colour or the scene constants does not read b3
	if ( program.info.samplerMask != 0 || program.colorConstants || program.sceneRecords ) {
		command.resources = prepared.resources;
		if ( program.sceneRecords ) {
			command.resources->SetScene( sceneTables->spaces, sceneTables->materials, dc.sceneRecord );
		}
	}
	const renderRect_t & v = latch.viewport;
	command.viewport = { v.x, v.y, v.width, v.height };
	command.scissor = SceneScissor( latch );
	// every PSO has the test on, so GL's off, (0, 0), is (0, 1); clamped as glDepthBoundsEXT does: D3D12 rejects
	// bounds outside [0, 1]
	if ( latch.depthBoundsMin != 0.0f || latch.depthBoundsMax != 0.0f ) {
		command.depthBounds = { idMath::ClampFloat( 0.0f, 1.0f, latch.depthBoundsMin ), idMath::ClampFloat( 0.0f, 1.0f, latch.depthBoundsMax ) };
	}
	return command;
}

// After Command, which may end the pass: the reads go into the one the command does.
void idD3D12DrawRecorder::Declare( command_t & command, const d3d12Program_t & program ) {
	const drawCall_t & dc = command.dc;
	if ( dc.layout == LAYOUT_SKINNED_VERT ) {
		Read( { "skinned vertices", { skinning->Buffer(), &skinning->State(), skinning->Srv() }, d3d12GraphAccess_t::VERTEX } );
	} else {
		ReadStaged( dc.vertexBuffer, d3d12GraphAccess_t::VERTEX );
	}
	ReadStaged( dc.indexBuffer, d3d12GraphAccess_t::INDEX );
	for ( const textureHandle_t texture : command.prepared.textures ) {
		if ( texture != textureHandle_t::NONE ) {
			if ( const std::optional<d3d12GraphRead_t> read = textures.Read( texture ) ) {
				Read( *read );
			}
		}
	}
	if ( program.sceneRecords ) {
		for ( const d3d12GraphRead_t & read : sceneTables->reads ) {
			Read( read );
		}
		traceReads.clear();
		sceneUse( gpuSceneDraw_t::MaterialOf( dc.sceneRecord[1] ), traceReads );
		if ( command.run ) {
			for ( const uint32 material : command.run->materials ) {
				sceneUse( material, traceReads );
			}
		}
		for ( const d3d12GraphRead_t & read : traceReads ) {
			Read( read );
		}
	}
	// after the draw's own buffers: the rays read the static ones too, in the same state
	if ( program.traces ) {
		traceReads.clear();
		command.trace = traceSource ? traceSource( traceReads ) : d3d12TraceResources_t();
		for ( const d3d12GraphRead_t & read : traceReads ) {
			Read( read );
		}
	}
	if ( program.volume ) {
		traceReads.clear();
		command.volume = ( volumeSource && command.volumeLit > 0.0f ) ? volumeSource( command.volumeLit, traceReads ) : d3d12VolumeResources_t();
		for ( const d3d12GraphRead_t & read : traceReads ) {
			Read( read );
		}
	}
	if ( command.run ) {
		Read( { "scene commands", { command.run->commands, command.run->state }, d3d12GraphAccess_t::INDIRECT } );
	}
}

void idD3D12DrawRecorder::Read( const d3d12GraphRead_t & read ) {
	assert( read.import.resource != nullptr && read.import.state != nullptr );
	const auto same = [&]( const d3d12GraphRead_t & held ) { return held.import.resource == read.import.resource; };
	const auto held = std::ranges::find_if( pendingReads, same );
	if ( held == pendingReads.end() ) {
		pendingReads.push_back( read );
	} else {
		assert( held->access == read.access ); // a pass reads a resource one way
	}
}

// A STAGED buffer decays to COMMON with every list; a pass that submits one transitions its uses again.
void idD3D12DrawRecorder::ReadStaged( bufferHandle_t handle, d3d12GraphAccess_t access ) {
	if ( d3d12Buffer_t * buffer = buffers.Staged( handle ) ) {
		Read( { ( access == d3d12GraphAccess_t::INDEX ) ? "staged indexes" : "staged vertices", { buffer->resource.Get(), &buffer->state }, access } );
	}
}

void idD3D12DrawRecorder::Emit( const command_t & command ) {
	if ( graph != nullptr ) {
		pending.push_back( command );
		pending.back().submitBefore = std::exchange( chunkDue, false );
		return;
	}
	const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::RECORDER );
	for ( const d3d12GraphRead_t & read : pendingReads ) {
		barriers.Transition( *read.import.resource, *read.import.state, D3D12_GraphState( read.access ) );
	}
	pendingReads.clear();
	ID3D12GraphicsCommandList4 & list = submitter.List();
	if ( command.clearRect ) {
		RecordClear( list, command );
	} else {
		Record( list, command );
	}
}

void idD3D12DrawRecorder::EndPass() {
	bound.passOpen = false;
	if ( graph != nullptr && !pending.empty() ) {
		AddGraphPass();
	}
}

void idD3D12DrawRecorder::Invalidate() {
	EndPass();
	bound = {};
	declaredParms.reset();
}

void idD3D12DrawRecorder::Abandon() {
	pending.clear();
	pendingReads.clear();
	bound = {};
	declaredParms.reset();
}

void idD3D12DrawRecorder::NewList() {
	bound = {};
	if ( graph != nullptr && graph->Recording() ) {
		return; // a pass submitted its list: what is declared counts on
	}
	assert( pending.empty() && pendingReads.empty() ); // what writes the list ends the pass first
	declaredParms.reset();
	drawsInList = 0;
}

// The pass takes the open commands at its place among the graph's passes, so what came before EndPass stays before it.
void idD3D12DrawRecorder::AddGraphPass() {
	std::vector<command_t> commands;
	commands.swap( pending );
	std::vector<d3d12GraphUse_t> uses;
	uses.reserve( pendingReads.size() );
	for ( const d3d12GraphRead_t & read : pendingReads ) {
		uses.push_back( { graph->Import( read.name, read.import ), read.access } );
	}
	pendingReads.clear();
	const uint32 width = static_cast<uint32>( scene.Width() );
	const uint32 height = static_cast<uint32>( scene.Height() );
	const auto import = [&]( const char * name, idD3D12SceneTarget::surface_t & surface, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
							D3D12_CPU_DESCRIPTOR_HANDLE rtvSrgb ) {
		d3d12GraphImport_t made = { surface.resource.Get(), &surface.state, surface.srv, {}, rtv, width, height };
		made.rtvSrgb = rtvSrgb;
		return graph->Import( name, made );
	};
	d3d12GraphTargets_t targets;
	if ( GBuffer() ) {
		// R14: the scene last, for the black of the surfaces drawn from the tables (R21)
		const auto gbufferRtvs = scene.GBufferRtvs();
		for ( size_t i = 0; i < idD3D12SceneTarget::GBUFFER_TARGETS; i++ ) {
			targets.color[i].resource = import( "GBuffer", scene.GBuffer( i ), gbufferRtvs[i], {} );
		}
		targets.color[idD3D12SceneTarget::GBUFFER_TARGETS].resource = import( "SceneColor", scene.Color( true ), scene.Rtv( false, true ), scene.Rtv( true, true ) );
		targets.numColor = idD3D12SceneTarget::GBUFFER_TARGETS + 1;
	} else if ( Lights() ) {
		targets.color[0].resource = import( "SceneColor", scene.Color( true ), scene.Rtv( false, true ), scene.Rtv( true, true ) );
		const d3d12GraphResource_t lights = scene.LightsNode( graph->Generation() );
		targets.color[1].resource = lights.IsValid() ? lights : import( "Light target", scene.Lights(), scene.LightsRtvs()[1], {} );
		targets.numColor = 2;
	} else {
		targets.color[0].resource = hdr ? import( "SceneColor", scene.Color( true ), scene.Rtv( false, true ), scene.Rtv( true, true ) )
										: import( "Output", scene.Color( false ), scene.Rtv( false ), scene.Rtv( true ) );
		targets.color[0].srgb = srgb;
		targets.numColor = 1;
	}
	const char * name = scenePass ? scenePass->name : ( hdr ? "scene draws" : "output draws" );
	if ( !scenePass ) {
		// R29: shared code brackets every draw and clear; one that it missed shows here once
		stats.unnamedPasses++;
		if ( !unnamedReported ) {
			unnamedReported = true;
			common->Printf( "d3d12: draws outside a scene pass (R29), the pass after \"%s\"\n", lastPassName );
		}
		assert( false );
	}
	lastPassName = name;
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	d3d12GraphImport_t depthImport = { depth.resource.Get(), &depth.state, depth.srv, {}, {}, width, height };
	depthImport.dsv = scene.Dsv();
	targets.depth.resource = graph->Import( "Depth", depthImport );
	graph->AddPass( name, targets, uses, [this, commands = std::move( commands )]( idD3D12GraphContext & context ) {
		if ( RecordParallel( context, commands ) ) {
			return;
		}
		ID3D12GraphicsCommandList4 * list = &submitter.List();
		bound = {}; // the graph bound the targets, what came before is not known
		bound.passOpen = true;
		for ( const command_t & command : commands ) {
			if ( command.submitBefore ) {
				context.SubmitList();
				list = &submitter.List();
				bound = {};
				bound.passOpen = true;
			}
			if ( command.clearRect ) {
				RecordClear( *list, command );
			} else {
				Record( *list, command );
			}
		}
		bound.passOpen = false; }, true );
	graph->FlushPoint( groups );
}

void D3D12_RecordChunk( void * data ) {
	idD3D12DrawRecorder::chunk_t & chunk = *static_cast<idD3D12DrawRecorder::chunk_t *>( data );
	d3d12BoundState_t cache;
	cache.passOpen = true;
	for ( const idD3D12DrawRecorder::command_t & command : chunk.commands ) {
		if ( command.clearRect ) {
			chunk.recorder->ClearInPass( *chunk.list, command );
		} else {
			chunk.recorder->RecordBound( *chunk.list, command, cache, chunk.stats );
		}
	}
}
REGISTER_PARALLEL_JOB( D3D12_RecordChunk, "D3D12_RecordChunk" );

bool idD3D12DrawRecorder::RecordParallel( idD3D12GraphContext & context, std::span<const command_t> commands ) {
	const size_t count = Min( static_cast<size_t>( Max( parallelLists, 1 ) ), commands.size() / PARALLEL_COMMANDS );
	if ( count < 2 || !runJobs ) {
		return false;
	}
	const std::span<ID3D12GraphicsCommandList4 * const> beside = context.ParallelLists( static_cast<int>( count - 1 ) );
	if ( beside.empty() ) {
		return false;
	}
	const size_t lists = 1 + beside.size();
	std::array<chunk_t, 1 + idD3D12ParallelLists::MAX_LISTS> chunks;
	std::array<d3d12Job_t, 1 + idD3D12ParallelLists::MAX_LISTS> jobs;
	for ( size_t c = 0; c < lists; c++ ) {
		const size_t first = commands.size() * c / lists;
		const size_t end = commands.size() * ( c + 1 ) / lists;
		chunks[c] = { this, ( c == 0 ) ? &submitter.List() : beside[c - 1], commands.subspan( first, end - first ) };
		jobs[c] = { D3D12_RecordChunk, &chunks[c] };
	}
	runJobs( std::span<const d3d12Job_t>( jobs.data(), lists ) );
	for ( size_t c = 0; c < lists; c++ ) {
		stats.psoBinds += chunks[c].stats.psoBinds;
		stats.resourceBinds += chunks[c].stats.resourceBinds;
	}
	stats.parallelLists += static_cast<int>( beside.size() );
	context.SubmitList(); // the pass's list, then those beside it
	bound = {};
	return true;
}

void idD3D12DrawRecorder::RecordClear( ID3D12GraphicsCommandList4 & list, const command_t & command ) {
	if ( !bound.passOpen ) {
		BeginPass( list );
	}
	ClearInPass( list, command );
}

void idD3D12DrawRecorder::ClearInPass( ID3D12GraphicsCommandList4 & list, const command_t & command ) const {
	const D3D12_RECT & rect = *command.clearRect;
	if ( command.clearRtv.ptr != 0 ) {
		list.ClearRenderTargetView( command.clearRtv, command.rgba.data(), 1, &rect );
	}
	if ( command.depthStencil != 0 ) {
		list.ClearDepthStencilView( scene.Dsv(), command.depthStencil, 1.0f, command.stencilValue, 1, &rect );
	}
}

// The draw's reads were transitioned before anything is bound: the layer takes the state of a root CBV's buffer when
// SetGraphicsRootConstantBufferView is recorded, so a barrier after it mismatches (#527).
void idD3D12DrawRecorder::Record( ID3D12GraphicsCommandList4 & list, const command_t & command ) {
	if ( !bound.passOpen ) {
		BeginPass( list );
	}
	barriers.Flush();
	RecordBound( list, command, bound, stats );
}

void idD3D12DrawRecorder::RecordBound( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache, d3d12DrawStats_t & counted ) const {
	const prepared_t & prepared = command.prepared;
	if ( cache.key != prepared.key ) {
		list.SetPipelineState( prepared.pso );
		cache.key = prepared.key;
		counted.psoBinds++;
	}
	BindDynamicState( list, command, cache );
	BindParms( list, command, cache );
	BindResources( list, command, cache, counted );
	BindTrace( list, command.trace, cache );
	BindVolume( list, command.volume, cache );
	BindGeometry( list, command, cache );
	if ( command.run ) {
		const d3d12SceneRun_t & run = *command.run;
		list.ExecuteIndirect( run.signature, run.count, run.commands, run.offset, nullptr, 0 );
		// the commands set b3's records
		cache.resources.reset();
		return;
	}
	const drawCall_t & dc = command.dc;
	list.DrawIndexedInstanced( static_cast<UINT>( dc.numIndexes ), 1, static_cast<UINT>( dc.indexOffset / static_cast<int>( sizeof( triIndex_t ) ) ),
		dc.baseVertex, 0 );
}

std::array<int, 4> idD3D12DrawRecorder::SceneScissor( const renderLatch_t & latch ) const {
	const renderRect_t & s = latch.scissor;
	const int left = idMath::ClampInt( 0, scene.Width(), s.x );
	const int top = idMath::ClampInt( 0, scene.Height(), s.y );
	return { left, top, idMath::ClampInt( left, scene.Width(), s.x + s.width ), idMath::ClampInt( top, scene.Height(), s.y + s.height ) };
}

// GL's rectangles in GL row order are the scene's; the scissor is cut to the scene, as D3D12 asks.
void idD3D12DrawRecorder::BindDynamicState( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache ) const {
	const primitive_t topology = command.dc.topology;
	if ( cache.topology != topology ) {
		list.IASetPrimitiveTopology( ( topology == primitive_t::LINES ) ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
		cache.topology = topology;
	}
	const std::array<int, 4> & v = command.viewport;
	if ( cache.viewport != v ) {
		const D3D12_VIEWPORT view = { static_cast<float>( v[0] ), static_cast<float>( v[1] ), static_cast<float>( v[2] ), static_cast<float>( v[3] ), 0.0f, 1.0f };
		list.RSSetViewports( 1, &view );
		cache.viewport = v;
	}
	const std::array<int, 4> & scissor = command.scissor;
	if ( cache.scissor != scissor ) {
		const D3D12_RECT rect = { scissor[0], scissor[1], scissor[2], scissor[3] };
		list.RSSetScissorRects( 1, &rect );
		cache.scissor = scissor;
	}
	const uint8 stencilRef = command.prepared.stencilRef;
	if ( cache.stencilRef != stencilRef ) {
		list.OMSetStencilRef( stencilRef );
		cache.stencilRef = stencilRef;
	}
	if ( device.Features().depthBounds && cache.depthBounds != command.depthBounds ) {
		list.OMSetDepthBounds( command.depthBounds.first, command.depthBounds.second );
		cache.depthBounds = command.depthBounds;
	}
}

// R7: reuseParms keeps the spans of the draw before. A stage without parms reads the zero block.
void idD3D12DrawRecorder::BindParms( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache ) const {
	if ( cache.parms == command.parms ) {
		return;
	}
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::VERTEX_PARMS ), command.parms[0] );
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::FRAGMENT_PARMS ), command.parms[1] );
	cache.parms = command.parms;
}

// A program that does not read b3 keeps what the last one set.
void idD3D12DrawRecorder::BindResources( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache, d3d12DrawStats_t & counted ) const {
	if ( command.resources && cache.resources != command.resources ) {
		list.SetGraphicsRoot32BitConstants( D3D12_Root( d3d12RootSlot_t::DRAW_RESOURCES ), d3d12DrawResources_t::COUNT, command.resources->indices.data(), 0 );
		cache.resources = command.resources;
		counted.resourceBinds++;
	}
}

// Only a program that traces reads b4, so every other one keeps what the last one set.
void idD3D12DrawRecorder::BindTrace( ID3D12GraphicsCommandList4 & list, const std::optional<d3d12TraceResources_t> & trace, d3d12BoundState_t & cache ) const {
	if ( trace && cache.trace != trace ) {
		list.SetGraphicsRoot32BitConstants( D3D12_Root( d3d12RootSlot_t::TRACE_RESOURCES ), d3d12TraceResources_t::COUNT, trace->indices.data(), 0 );
		cache.trace = trace;
	}
}

// Only a program that reads the volume reads b5.
void idD3D12DrawRecorder::BindVolume( ID3D12GraphicsCommandList4 & list, const std::optional<d3d12VolumeResources_t> & volume, d3d12BoundState_t & cache ) const {
	if ( volume && cache.volume != volume ) {
		list.SetGraphicsRoot32BitConstants( D3D12_Root( d3d12RootSlot_t::VOLUME ), d3d12VolumeResources_t::COUNT, volume->words.data(), 0 );
		cache.volume = volume;
	}
}

void idD3D12DrawRecorder::BindGeometry( ID3D12GraphicsCommandList4 & list, const command_t & command, d3d12BoundState_t & cache ) const {
	const D3D12_VERTEX_BUFFER_VIEW & vertex = command.vertexView;
	const std::array<uint64, 2> vertexBuffer = { vertex.BufferLocation, ( static_cast<uint64>( vertex.SizeInBytes ) << 32 ) | vertex.StrideInBytes };
	if ( cache.vertexBuffer != vertexBuffer ) {
		list.IASetVertexBuffers( 0, 1, &vertex );
		cache.vertexBuffer = vertexBuffer;
	}
	if ( command.prepared.defaultAttribs && !cache.defaultAttribs ) {
		const D3D12_VERTEX_BUFFER_VIEW defaults = buffers.DefaultAttribs();
		list.IASetVertexBuffers( 1, 1, &defaults );
		cache.defaultAttribs = true;
	}
	const D3D12_INDEX_BUFFER_VIEW & index = command.indexView;
	const std::array<uint64, 2> indexBuffer = { index.BufferLocation, index.SizeInBytes };
	if ( cache.indexBuffer != indexBuffer ) {
		list.IASetIndexBuffer( &index );
		cache.indexBuffer = indexBuffer;
	}
}

// Before the buffer dies: the open pass's commands still name it, and a new one may take its address.
void idD3D12DrawRecorder::ForgetBuffer( bufferHandle_t ) {
	EndPass();
	bound.vertexBuffer.reset();
	bound.indexBuffer.reset();
}

void idD3D12DrawRecorder::ForgetProgram( programHandle_t program ) {
	EndPass();
	if ( declaredParmsProgram == program ) {
		declaredParms.reset();
		declaredParmsProgram = programHandle_t::NONE;
	}
	bound.key.reset();
}

d3d12DrawStats_t idD3D12DrawRecorder::TakeStats() {
	const d3d12DrawStats_t taken = stats;
	stats = {};
	return taken;
}
