// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "../tr_local.h"
#include "d3d12_Backend.h"

idCVar r_d3d12Stats( "r_d3d12Stats", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = print the draws, PSOs, depth biases, buffer memory, uploads, submits, waits, barriers and GPU time per frame of Direct3D 12 once a second, and show them under com_showFPS" );
idCVar r_d3d12ShowImage( "r_d3d12ShowImage", "", CVAR_RENDERER,
	"the name of a texture (case-insensitive) Direct3D 12 draws over every frame: RGB and alpha panels, a cube as a cross of its faces" );
idCVar r_d3d12CheckImages( "r_d3d12CheckImages", "0", CVAR_RENDERER | CVAR_BOOL,
	"1 = Direct3D 12 hashes every texture upload and runs d3d12_checkImages after each level load" );

namespace {

constexpr int REPORT_MSEC = 1000;

// The commands reach the backend through this; Init sets it, Shutdown clears it.
idD3D12Context * activeContext = nullptr;

[[nodiscard]] constexpr double Megabytes( uint64 bytes ) {
	return static_cast<double>( bytes ) / ( 1024.0 * 1024.0 );
}

[[nodiscard]] constexpr double Kilobytes( uint64 bytes ) {
	return static_cast<double>( bytes ) / 1024.0;
}

[[nodiscard]] constexpr double Milliseconds( uint64 microseconds ) {
	return static_cast<double>( microseconds ) / 1000.0;
}

} // namespace

void D3D12_SetActiveContext( idD3D12Context * context ) {
	activeContext = context;
}

CONSOLE_COMMAND( d3d12_checkImages, "reads every texture upload recorded under r_d3d12CheckImages 1 back from the GPU and compares it", nullptr ) {
	if ( activeContext == nullptr ) {
		common->Printf( "d3d12_checkImages: Direct3D 12 is not running\n" );
		return;
	}
	if ( !r_d3d12CheckImages.GetBool() ) {
		common->Printf( "d3d12_checkImages: uploads are hashed only with r_d3d12CheckImages 1; reload the map after setting it\n" );
	}
	static_cast<void>( activeContext->CheckTextures() );
}

CONSOLE_COMMAND( d3d12_compileAll, "compiles every stage of shaders/*.hlsl for Direct3D 12 and prints the errors; 'd3d12_compileAll v' lists each stage", nullptr ) {
	if ( activeContext == nullptr ) {
		common->Printf( "d3d12_compileAll: Direct3D 12 is not running\n" );
		return;
	}
	const bool verbose = ( args.Argc() > 1 && idStr::Icmp( args.Argv( 1 ), "v" ) == 0 );
	static_cast<void>( activeContext->shaders.CompileAll( verbose ) );
}

#ifdef _DEBUG
// Tests the loss path: the next Present fails, and shared code ends the game with "The graphics device was lost".
// The runtime completes every list of a device the application removes, so DRED shows no unfinished one.
CONSOLE_COMMAND( d3d12_removeDevice, "Debug: removes the Direct3D 12 device, as a driver reset would; r_debugContext 3 adds the DRED report", nullptr ) {
	if ( activeContext == nullptr ) {
		common->Printf( "d3d12_removeDevice: Direct3D 12 is not running\n" );
		return;
	}
	common->Printf( "d3d12_removeDevice: removing the device\n" );
	activeContext->device.RemoveDevice();
}
#endif

void idD3D12ImageViewer::Reset() {
	name.Clear();
	texture = textureHandle_t::NONE;
	reported = false;
}

// A texture recreated under the same name (a reload, vid_restart, a resize) is found again.
void idD3D12ImageViewer::Frame( idD3D12Context & context ) {
	const char * wanted = r_d3d12ShowImage.GetString();
	if ( wanted[0] == '\0' || idStr::Cmp( wanted, "0" ) == 0 ) {
		if ( !name.IsEmpty() ) {
			Reset();
		}
		return;
	}
	if ( name.Icmp( wanted ) != 0 ) {
		name = wanted;
		texture = textureHandle_t::NONE;
		reported = false;
	}
	if ( context.textures.Find( texture ) == nullptr ) {
		texture = context.textures.FindByName( name.c_str() );
		if ( texture == textureHandle_t::NONE ) {
			if ( !reported ) {
				common->Printf( "r_d3d12ShowImage: no texture named '%s'\n", name.c_str() );
				reported = true;
			}
			return;
		}
	}
	context.ShowImage( texture );
}

void idD3D12StatsReport::Reset() {
	sum = {};
	maxUploadBytes = 0;
	maxConstantsPeak = 0;
	maxStagingPeak = 0;
	maxGpuMicroseconds = 0;
	frames = 0;
	overlay[0] = '\0';
}

// Called on the main thread while the game thread is idle, so the overlay line never changes under DrawFPS.
void idD3D12StatsReport::Frame( const idD3D12Context & context ) {
	if ( !r_d3d12Stats.GetBool() ) {
		if ( frames > 0 || overlay[0] != '\0' ) {
			Reset();
		}
		return;
	}
	const int now = Sys_Milliseconds();
	if ( frames == 0 ) {
		startMsec = now;
	}
	const d3d12FrameStats_t & last = context.LastFrameStats();
	sum.draw.draws += last.draw.draws;
	sum.draw.skipped += last.draw.skipped;
	sum.draw.sceneDraws += last.draw.sceneDraws;
	sum.draw.indirect += last.draw.indirect;
	sum.draw.indirectCommands += last.draw.indirectCommands;
	sum.draw.psoBinds += last.draw.psoBinds;
	sum.draw.resourceBinds += last.draw.resourceBinds;
	sum.draw.unboundSlots += last.draw.unboundSlots;
	sum.draw.incompleteBinds += last.draw.incompleteBinds;
	sum.draw.chunkSubmits += last.draw.chunkSubmits;
	sum.draw.parallelLists += last.draw.parallelLists;
	sum.draw.unnamedPasses += last.draw.unnamedPasses;
	sum.draw.parmBytes += last.draw.parmBytes;
	sum.psoCreated += last.psoCreated;
	sum.nearestBiases += last.nearestBiases;
	sum.debugGroups += last.debugGroups;
	sum.timestamps += last.timestamps;
	sum.gpuMicroseconds += last.gpuMicroseconds;
	sum.submits += last.submits;
	sum.waits += last.waits;
	sum.barriers += last.barriers;
	for ( size_t s = 0; s < sum.transitions.size(); s++ ) {
		sum.transitions[s] += last.transitions[s];
	}
	sum.uploadBytes += last.uploadBytes;
	sum.inPlaceBytes += last.inPlaceBytes;
	sum.samplersMade += last.samplersMade;
	sum.colorCopies += last.colorCopies;
	sum.depthCopies += last.depthCopies;
	sum.copySurfaces += last.copySurfaces;
	sum.graphExecutes += last.graphExecutes;
	sum.graphPasses += last.graphPasses;
	sum.graphCulled += last.graphCulled;
	sum.graphTransients += last.graphTransients;
	sum.graphMerged += last.graphMerged;
	sum.graphSplits += last.graphSplits;
	sum.graphActivations += last.graphActivations;
	sum.graphForks += last.graphForks;
	sum.graphAsyncPasses += last.graphAsyncPasses;
	sum.graphRuns += last.graphRuns;
	sum.graphRunPasses += last.graphRunPasses;
	sum.graphRecordMicroseconds += last.graphRecordMicroseconds;
	maxUploadBytes = Max( maxUploadBytes, last.uploadBytes );
	maxConstantsPeak = Max( maxConstantsPeak, last.constantsPeak );
	maxStagingPeak = Max( maxStagingPeak, last.stagingPeak );
	sum.pagesAdded += last.pagesAdded;
	maxGpuMicroseconds = Max( maxGpuMicroseconds, last.gpuMicroseconds );
	frames++;
	if ( now - startMsec < REPORT_MSEC ) {
		return;
	}

	const double perFrame = 1.0 / frames;
	const idD3D12BufferStore & buffers = context.buffers;
	const d3d12DrawStats_t & draw = sum.draw;
	common->Printf( "d3d12 stats: %d frames; per frame: %.1f draws (%.1f skipped, %.1f unbound, %.1f incomplete, %.1f from the tables, %.1f indirect for %.1f of them), "
					"%.1f PSO binds, %.1f PSOs created, "
					"%d depth biases (%.1f draws with the nearest one), "
					"%.1f resource binds, %.1f KB parms, %.1f debug groups; uploads %.1f KB staged (max %.1f KB) + %.1f KB in place, "
					"%.1f submits (%.1f after their draws), %.1f waits, "
					"%.1f barriers (transitions queued by the graph %.1f, the recorder %.1f, copies %.1f, the context %.1f), %.1f samplers made; copies %.1f colour + %.1f depth, %d new surfaces; "
					"buffers %d: FRAME %.1f MB, STATIC %.1f MB + %.1f MB mirror; textures %d: %.1f MB; "
					"staging peak %.1f of %.0f MB in %d pages, constants peak %.1f of %.0f MB in %d pages, %d pages added; graph %.1f executes, %.1f passes (%.1f culled, %.1f merged, %.1f unnamed), %.1f transients, %.1f split barriers%s, %.1f aliased in, %.1f async passes in %.1f forks, %.1f lists beside, %.1f passes in %.1f runs, record %.3f ms, "
					"pool %d: %.1f MB; GPU %.2f ms (max %.2f ms), %.1f timestamps; "
					"%d PSOs created by draws in these frames, %d warmed since Init\n",
		frames, draw.draws * perFrame, draw.skipped * perFrame, draw.unboundSlots * perFrame, draw.incompleteBinds * perFrame, draw.sceneDraws * perFrame,
		draw.indirect * perFrame, draw.indirectCommands * perFrame, draw.psoBinds * perFrame,
		sum.psoCreated * perFrame, context.pipelines.Bias().Num(), sum.nearestBiases * perFrame, draw.resourceBinds * perFrame,
		Kilobytes( draw.parmBytes ) * perFrame, sum.debugGroups * perFrame,
		Kilobytes( sum.uploadBytes ) * perFrame, Kilobytes( maxUploadBytes ), Kilobytes( sum.inPlaceBytes ) * perFrame,
		sum.submits * perFrame, draw.chunkSubmits * perFrame, sum.waits * perFrame, sum.barriers * perFrame,
		sum.transitions[static_cast<size_t>( d3d12BarrierSource_t::GRAPH )] * perFrame, sum.transitions[static_cast<size_t>( d3d12BarrierSource_t::RECORDER )] * perFrame,
		sum.transitions[static_cast<size_t>( d3d12BarrierSource_t::COPIES )] * perFrame, sum.transitions[static_cast<size_t>( d3d12BarrierSource_t::CONTEXT )] * perFrame,
		sum.samplersMade * perFrame, sum.colorCopies * perFrame, sum.depthCopies * perFrame, sum.copySurfaces, buffers.Num(),
		Megabytes( buffers.Bytes( bufferUsage_t::FRAME ) ), Megabytes( buffers.Bytes( bufferUsage_t::STATIC ) ), Megabytes( buffers.MirrorBytes() ),
		context.textures.Num(), Megabytes( context.textures.Bytes() ), Megabytes( maxStagingPeak ), Megabytes( context.staging.Size() ),
		context.staging.Pages(), Megabytes( maxConstantsPeak ), Megabytes( context.constants.Size() ), context.constants.Pages(), sum.pagesAdded, sum.graphExecutes * perFrame, sum.graphPasses * perFrame,
		sum.graphCulled * perFrame, sum.graphMerged * perFrame, draw.unnamedPasses * perFrame, sum.graphTransients * perFrame, sum.graphSplits * perFrame,
		context.barriers.Enhanced() ? " (enhanced)" : "", sum.graphActivations * perFrame, sum.graphAsyncPasses * perFrame, sum.graphForks * perFrame, draw.parallelLists * perFrame,
		sum.graphRunPasses * perFrame, sum.graphRuns * perFrame, Milliseconds( sum.graphRecordMicroseconds ) * perFrame, context.resourcePool.Num(), Megabytes( context.resourcePool.Bytes() ),
		Milliseconds( sum.gpuMicroseconds ) * perFrame, Milliseconds( maxGpuMicroseconds ), sum.timestamps * perFrame, sum.psoCreated,
		context.pipelines.TotalStats().warmed );
	const idD3D12TextureStore & textures = context.textures;
	common->Printf( "d3d12 textures: %d, %.1f MB:", textures.Num(), Megabytes( textures.Bytes() ) );
	for ( size_t c = 0; c < static_cast<size_t>( d3d12TextureClass_t::COUNT ); c++ ) {
		const auto textureClass = static_cast<d3d12TextureClass_t>( c );
		common->Printf( " %s %.1f MB", D3D12_TextureClassName( textureClass ), Megabytes( textures.Bytes( textureClass ) ) );
	}
	common->Printf( "\n" );
	idStr::snPrintf( overlay, sizeof( overlay ), "draws %.0f  pso %.0f  F %.1f  S %.1f  up %.2f MB", draw.draws * perFrame, draw.psoBinds * perFrame,
		Megabytes( buffers.Bytes( bufferUsage_t::FRAME ) ), Megabytes( buffers.Bytes( bufferUsage_t::STATIC ) ),
		Megabytes( sum.uploadBytes + sum.inPlaceBytes ) * perFrame );
	sum = {};
	maxUploadBytes = 0;
	maxConstantsPeak = 0;
	maxStagingPeak = 0;
	maxGpuMicroseconds = 0;
	frames = 0;
}
