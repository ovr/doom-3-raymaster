// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Draw.h"
#include "d3d12_Skinning.h"

idCVar r_d3d12SubmitDraws( "r_d3d12SubmitDraws", "256", CVAR_RENDERER | CVAR_INTEGER,
	"Direct3D 12 submits the open list after the first 64 draws of a frame, then after every N more; 0 = only at the end of a frame and on full rings",
	0, 65536 );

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

// A root CBV reads its cbuffer whole: the parms a stage packs, in 256-byte steps of the ring.
[[nodiscard]] constexpr uint32 ParmBytes( const shaderStageInfo_t & info ) {
	const uint32 bytes = static_cast<uint32>( info.numParms ) * static_cast<uint32>( sizeof( idVec4 ) );
	return ( bytes + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1 ) & ~( D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1 );
}

} // namespace

idD3D12DrawRecorder::idD3D12DrawRecorder( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12Barriers & batch,
	idD3D12SceneTarget & target, idD3D12InternalPasses & internalPasses, idD3D12PipelineFactory & factory, idD3D12ShaderLibrary & library,
	idD3D12BufferStore & bufferStore, idD3D12TextureStore & textureStore, idD3D12UploadRing & constantRing, idD3D12SamplerHeap & samplerHeap ) : device( owner ),
																																				 submitter( submit ),
																																				 barriers( batch ),
																																				 scene( target ),
																																				 passes( internalPasses ),
																																				 pipelines( factory ),
																																				 shaders( library ),
																																				 buffers( bufferStore ),
																																				 textures( textureStore ),
																																				 constants( constantRing ),
																																				 samplers( samplerHeap ) {
}

void idD3D12DrawRecorder::BeginPass( ID3D12GraphicsCommandList4 & list ) {
	idD3D12SceneTarget::surface_t & depth = scene.Depth();
	barriers.Transition( *depth.resource.Get(), depth.state, D3D12_RESOURCE_STATE_DEPTH_WRITE );
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv = scene.Dsv();
	if ( gbuffer ) {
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
	} else if ( lights ) {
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

void idD3D12DrawRecorder::SetGBuffer( bool enable ) {
	assert( !enable || ( hdr && !lights ) );
	EndPass();
	gbuffer = enable;
}

void idD3D12DrawRecorder::SetLights( bool enable ) {
	assert( !enable || ( hdr && !hdrGamma && !gbuffer ) );
	EndPass();
	lights = enable;
}

// The target id in the key changes with the view, so the next draw binds a PSO of the other format.
void idD3D12DrawRecorder::SetSrgb( bool enable ) {
	if ( srgb != enable ) {
		srgb = enable;
		EndPass();
	}
}

void idD3D12DrawRecorder::SetHdr( bool enable, float scenePreExposure ) {
	SetGBuffer( false );
	hdr = enable;
	hdrGamma = false;
	lights = false;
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
	if ( gbuffer || lights ) {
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
		ID3D12GraphicsCommandList4 & list = submitter.List();
		if ( !bound.passOpen ) {
			BeginPass( list );
		}
		const D3D12_RECT rect = { x0, y0, x1, y1 };
		if ( mask == 0xF ) {
			list.ClearRenderTargetView( scene.Rtv( srgb, hdr ), rgba.data(), 1, &rect );
		}
		if ( depthStencil != 0 ) {
			list.ClearDepthStencilView( scene.Dsv(), depthStencil, 1.0f, clear.stencilValue, 1, &rect );
		}
	}
	if ( mask != 0 && mask != 0xF ) {
		idD3D12SceneTarget::surface_t & color = scene.Color( hdr );
		barriers.Transition( *color.resource.Get(), color.state, D3D12_RESOURCE_STATE_RENDER_TARGET );
		passes.MaskedClear( scene.Rtv( srgb, hdr ), ColorTarget(), { x0, y0, x1 - x0, y1 - y0 }, rgba.data(), mask );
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
	if ( program->sceneRecords && ( !sceneTables || !sceneUse || !gbuffer ) ) {
		assert( false );
		return false;
	}
	return true;
}

void idD3D12DrawRecorder::NextDraw() {
	if ( drawsInList >= ChunkLimit() ) {
		submitter.SubmitChunk();
		firstChunk = false;
		stats.chunkSubmits++;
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
	const reserved_t reserved = Reserve( *prepared, latch, dc );
	Record( submitter.List(), *prepared, reserved, latch, dc, *program );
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
	const reserved_t reserved = Reserve( *prepared, latch, dc );
	Record( submitter.List(), *prepared, reserved, latch, dc, *program, &run );
	drawsInList++;
	stats.draws++;
	stats.indirect++;
	stats.indirectCommands += static_cast<int>( run.count );
	stats.sceneDraws += static_cast<int>( run.count );
	return true;
}

int idD3D12DrawRecorder::ChunkLimit() const {
	const int submitDraws = r_d3d12SubmitDraws.GetInteger();
	if ( submitDraws <= 0 ) {
		return INT_MAX;
	}
	return firstChunk ? FIRST_CHUNK_DRAWS : submitDraws;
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
	key.target = ( gbuffer ? d3d12TargetId_t::GBuffer() : lights ? d3d12TargetId_t::Lights()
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
		} else {
			handle = textureHandle_t::NONE;
			sampler = samplers.FallbackSlot();
			unbound = true;
		}
		prepared.textures[slot] = handle;
		prepared.resources.SetTexture( slot, cube, textures.SampledView( handle, kind ).index );
		prepared.resources.SetSampler( slot, sampler );
	}
	prepared.resources.SetColor( colorFlags, preExposure );
	stats.unboundSlots += unbound ? 1 : 0;
	stats.incompleteBinds += incomplete ? 1 : 0;
	prepared.vertexParmBytes = ParmBytes( program.vertexInfo );
	prepared.fragmentParmBytes = ParmBytes( program.fragmentInfo );
	return prepared;
}

std::optional<idD3D12DrawRecorder::reserved_t> idD3D12DrawRecorder::TryReserve( const prepared_t & prepared, const renderLatch_t & latch,
	const drawCall_t & dc ) {
	reserved_t reserved;
	reserved.parms = !dc.reuseParms || !bound.parms || bound.parmsProgram != latch.program;
	if ( reserved.parms ) {
		if ( prepared.vertexParmBytes > 0 ) {
			reserved.vertexParms = constants.TryAllocate( prepared.vertexParmBytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT );
			if ( !reserved.vertexParms ) {
				return std::nullopt;
			}
		}
		if ( prepared.fragmentParmBytes > 0 ) {
			reserved.fragmentParms = constants.TryAllocate( prepared.fragmentParmBytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT );
			if ( !reserved.fragmentParms ) {
				return std::nullopt; // what was taken stays unused in the chunk SubmitChunk closes
			}
		}
	}
	return reserved;
}

// A full ring: submit, wait for the oldest chunk, and take again in the new list, whose bound state is empty.
idD3D12DrawRecorder::reserved_t idD3D12DrawRecorder::Reserve( const prepared_t & prepared, const renderLatch_t & latch, const drawCall_t & dc ) {
	std::optional<reserved_t> reserved = TryReserve( prepared, latch, dc );
	while ( !reserved ) {
		submitter.SubmitChunk();
		const uint64 oldest = constants.OldestFence();
		if ( oldest == 0 ) {
			common->FatalError( "d3d12: a draw does not fit into an empty ring" );
		}
		submitter.WaitFor( oldest );
		stats.reserveWaits++;
		static_cast<void>( submitter.List() );
		reserved = TryReserve( prepared, latch, dc );
	}
	return *reserved;
}

// The draw's barriers go into the list with the pass's, in one batch, before anything is bound.
void idD3D12DrawRecorder::Record( ID3D12GraphicsCommandList4 & list, const prepared_t & prepared, const reserved_t & reserved,
	const renderLatch_t & latch, const drawCall_t & dc, const d3d12Program_t & program, const d3d12SceneRun_t * run ) {
	const used_t used = Use( prepared, dc, program );
	if ( run != nullptr ) {
		for ( const uint32 material : run->materials ) {
			sceneUse( material );
		}
		barriers.Transition( *run->commands, *run->state, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
	}
	if ( !bound.passOpen ) {
		BeginPass( list );
	}
	barriers.Flush();
	if ( bound.key != prepared.key ) {
		list.SetPipelineState( prepared.pso );
		bound.key = prepared.key;
		stats.psoBinds++;
	}
	BindDynamicState( list, latch, dc.topology, prepared.stencilRef );
	BindParms( list, reserved, latch, dc, program );
	BindJoints( list, used.joints );
	BindResources( list, prepared, dc, program );
	BindTrace( list, used.trace );
	BindGeometry( list, prepared, dc, used );
	if ( run != nullptr ) {
		list.ExecuteIndirect( run->signature, run->count, run->commands, run->offset, nullptr, 0 );
		// the commands set b3's records
		bound.resources.reset();
		return;
	}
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
void idD3D12DrawRecorder::BindDynamicState( ID3D12GraphicsCommandList4 & list, const renderLatch_t & latch, primitive_t topology, uint8 stencilRef ) {
	if ( bound.topology != topology ) {
		list.IASetPrimitiveTopology( ( topology == primitive_t::LINES ) ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
		bound.topology = topology;
	}
	const renderRect_t & v = latch.viewport;
	const std::array<int, 4> viewport = { v.x, v.y, v.width, v.height };
	if ( bound.viewport != viewport ) {
		const D3D12_VIEWPORT view = { static_cast<float>( v.x ), static_cast<float>( v.y ), static_cast<float>( v.width ), static_cast<float>( v.height ),
			0.0f, 1.0f };
		list.RSSetViewports( 1, &view );
		bound.viewport = viewport;
	}
	const std::array<int, 4> scissor = SceneScissor( latch );
	if ( bound.scissor != scissor ) {
		const D3D12_RECT rect = { scissor[0], scissor[1], scissor[2], scissor[3] };
		list.RSSetScissorRects( 1, &rect );
		bound.scissor = scissor;
	}
	if ( bound.stencilRef != stencilRef ) {
		list.OMSetStencilRef( stencilRef );
		bound.stencilRef = stencilRef;
	}
	if ( device.Features().depthBounds ) {
		// Every PSO has the test on, so GL's off, (0, 0), is (0, 1). Clamped as glDepthBoundsEXT does: D3D12 rejects bounds outside [0, 1].
		std::pair<float, float> depthBounds( 0.0f, 1.0f );
		if ( latch.depthBoundsMin != 0.0f || latch.depthBoundsMax != 0.0f ) {
			depthBounds = { idMath::ClampFloat( 0.0f, 1.0f, latch.depthBoundsMin ), idMath::ClampFloat( 0.0f, 1.0f, latch.depthBoundsMax ) };
		}
		if ( bound.depthBounds != depthBounds ) {
			list.OMSetDepthBounds( depthBounds.first, depthBounds.second );
			bound.depthBounds = depthBounds;
		}
	}
}

// R7: reuseParms keeps the spans of the draw before. A stage without parms reads the zero block.
void idD3D12DrawRecorder::BindParms( ID3D12GraphicsCommandList4 & list, const reserved_t & reserved, const renderLatch_t & latch,
	const drawCall_t & dc, const d3d12Program_t & program ) {
	if ( !reserved.parms ) {
		return;
	}
	std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> parms = { buffers.ZeroJoints(), buffers.ZeroJoints() };
	if ( reserved.vertexParms ) {
		R_PackRenderParms( reinterpret_cast<idVec4 *>( reserved.vertexParms->cpu ), dc.parms, program.vertexInfo );
		parms[0] = reserved.vertexParms->gpu;
	}
	if ( reserved.fragmentParms ) {
		R_PackRenderParms( reinterpret_cast<idVec4 *>( reserved.fragmentParms->cpu ), dc.parms, program.fragmentInfo );
		parms[1] = reserved.fragmentParms->gpu;
	}
	stats.parmBytes += ( reserved.vertexParms ? ParmBytes( program.vertexInfo ) : 0 ) + ( reserved.fragmentParms ? ParmBytes( program.fragmentInfo ) : 0 );
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::VERTEX_PARMS ), parms[0] );
	list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::FRAGMENT_PARMS ), parms[1] );
	bound.parms = parms;
	bound.parmsProgram = latch.program;
}

// A STAGED buffer decays to COMMON with every list, so it transitions in each list it is drawn from, also when it
// stays bound, and an upload may have put a texture back into COPY_DEST. A skinned program drawn without joints
// reads the zero block.
idD3D12DrawRecorder::used_t idD3D12DrawRecorder::Use( const prepared_t & prepared, const drawCall_t & dc, const d3d12Program_t & program ) {
	used_t used;
	if ( dc.layout == LAYOUT_SKINNED_VERT ) {
		barriers.Transition( *skinning->Buffer(), skinning->State(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE );
		used.vertexView = skinning->VertexView();
	} else {
		used.vertex = buffers.Use( dc.vertexBuffer );
		assert( used.vertex != nullptr );
		used.vertexView = { used.vertex->gpu, static_cast<UINT>( used.vertex->size ), vertexLayouts[dc.layout].stride };
	}
	used.index = buffers.Use( dc.indexBuffer );
	assert( used.index != nullptr );
	if ( program.info.usesJoints ) {
		used.joints = buffers.ZeroJoints();
		if ( const d3d12Buffer_t * joints = buffers.Use( dc.jointBuffer ) ) {
			assert( dc.jointOffset >= 0 && dc.jointOffset < joints->size && ( dc.jointOffset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT ) == 0 );
			used.joints = joints->gpu + static_cast<uint64>( dc.jointOffset );
		}
	}
	for ( const textureHandle_t texture : prepared.textures ) {
		if ( texture != textureHandle_t::NONE ) {
			textures.MakeReadable( texture );
		}
	}
	if ( program.sceneRecords ) {
		sceneUse( dc.sceneRecord[1] & ( ( 1u << gpuSceneDraw_t::MATERIAL_BITS ) - 1 ) );
	}
	// after the draw's own buffers: the rays read the static ones too, in the same state
	if ( program.traces ) {
		used.trace = traceSource ? traceSource() : d3d12TraceResources_t();
	}
	return used;
}

// Root CBV b2, which the JOINT buffer's zero tail (JOINT_TAIL) keeps readable for every row a program declares;
// nothing for other programs.
void idD3D12DrawRecorder::BindJoints( ID3D12GraphicsCommandList4 & list, std::optional<D3D12_GPU_VIRTUAL_ADDRESS> joints ) {
	if ( joints && bound.joints != joints ) {
		list.SetGraphicsRootConstantBufferView( D3D12_Root( d3d12RootSlot_t::JOINTS ), *joints );
		bound.joints = joints;
	}
}

// A program that neither samples nor reads the colour or the scene constants does not read b3, so it keeps what
// the last one set.
void idD3D12DrawRecorder::BindResources( ID3D12GraphicsCommandList4 & list, const prepared_t & prepared, const drawCall_t & dc,
	const d3d12Program_t & program ) {
	if ( program.info.samplerMask == 0 && !program.colorConstants && !program.sceneRecords ) {
		return;
	}
	d3d12DrawResources_t resources = prepared.resources;
	if ( program.sceneRecords ) {
		resources.SetScene( sceneTables->spaces, sceneTables->materials, dc.sceneRecord );
	}
	if ( bound.resources != resources ) {
		list.SetGraphicsRoot32BitConstants( D3D12_Root( d3d12RootSlot_t::DRAW_RESOURCES ), d3d12DrawResources_t::COUNT, resources.indices.data(), 0 );
		bound.resources = resources;
		stats.resourceBinds++;
	}
}

// Only a program that traces reads b4, so every other one keeps what the last one set.
void idD3D12DrawRecorder::BindTrace( ID3D12GraphicsCommandList4 & list, const std::optional<d3d12TraceResources_t> & trace ) {
	if ( trace && bound.trace != trace ) {
		list.SetGraphicsRoot32BitConstants( D3D12_Root( d3d12RootSlot_t::TRACE_RESOURCES ), d3d12TraceResources_t::COUNT, trace->indices.data(), 0 );
		bound.trace = trace;
	}
}

void idD3D12DrawRecorder::BindGeometry( ID3D12GraphicsCommandList4 & list, const prepared_t & prepared, const drawCall_t & dc, const used_t & used ) {
	// the skinned vertices are one buffer whatever the geometry names (R26)
	const bufferHandle_t named = ( dc.layout == LAYOUT_SKINNED_VERT ) ? bufferHandle_t::NONE : dc.vertexBuffer;
	const std::pair<bufferHandle_t, uint8> vertexBuffer( named, static_cast<uint8>( dc.layout ) );
	if ( bound.vertexBuffer != vertexBuffer ) {
		list.IASetVertexBuffers( 0, 1, &used.vertexView );
		bound.vertexBuffer = vertexBuffer;
	}
	if ( prepared.defaultAttribs && !bound.defaultAttribs ) {
		const D3D12_VERTEX_BUFFER_VIEW defaults = buffers.DefaultAttribs();
		list.IASetVertexBuffers( 1, 1, &defaults );
		bound.defaultAttribs = true;
	}
	if ( bound.indexBuffer != dc.indexBuffer ) {
		const D3D12_INDEX_BUFFER_VIEW view = { used.index->gpu, static_cast<UINT>( used.index->size ), DXGI_FORMAT_R32_UINT };
		list.IASetIndexBuffer( &view );
		bound.indexBuffer = dc.indexBuffer;
	}
}

void idD3D12DrawRecorder::ForgetBuffer( bufferHandle_t buffer ) {
	if ( bound.vertexBuffer && bound.vertexBuffer->first == buffer ) {
		bound.vertexBuffer.reset();
	}
	if ( bound.indexBuffer == buffer ) {
		bound.indexBuffer.reset();
	}
}

void idD3D12DrawRecorder::ForgetProgram( programHandle_t program ) {
	if ( bound.parmsProgram == program ) {
		bound.parms.reset();
		bound.parmsProgram = programHandle_t::NONE;
	}
	bound.key.reset();
}

d3d12DrawStats_t idD3D12DrawRecorder::TakeStats() {
	const d3d12DrawStats_t taken = stats;
	stats = {};
	return taken;
}
