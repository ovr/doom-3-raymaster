// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R25: a thread per command of a view's list (d3d12_SceneDraws.h). The command draws nothing when the eight corners
	of its bounds all lie past one side plane of its view entity's clip space (x or y beyond w): every triangle then
	lies past it too. The near and far planes are left, as the weapon's depth is squeezed after the matrix.
*/

cbuffer SceneCullParms : register( b0 ) {
	uint numCommands;
	uint commandsUav;
	uint spacesSrv;
	uint boundsOffset; // bytes: two float4 per command, min then max
};

// d3d12SceneCommand_t: b2's address, the three records, then D3D12_DRAW_INDEXED_ARGUMENTS
static const uint COMMAND_BYTES = 40;
static const uint COMMAND_SPACE = 8;
static const uint COMMAND_INSTANCES = 24;
// gpuSceneSpace_t, its mvp rows first (include/sceneDraw.hlsli)
static const uint SCENE_SPACE_BYTES = 176;

[numthreads( 64, 1, 1 )]
void CSMain( uint3 thread : SV_DispatchThreadID ) {
	const uint command = thread.x;
	if ( command >= numCommands ) {
		return;
	}
	RWByteAddressBuffer commands = ResourceDescriptorHeap[commandsUav];
	const float3 lo = asfloat( commands.Load3( boundsOffset + command * 32 ) );
	const float3 hi = asfloat( commands.Load3( boundsOffset + command * 32 + 16 ) );
	if ( any( lo > hi ) ) {
		return;
	}
	const ByteAddressBuffer spaces = ResourceDescriptorHeap[spacesSrv];
	const uint at = commands.Load( command * COMMAND_BYTES + COMMAND_SPACE ) * SCENE_SPACE_BYTES;
	const float4 rowX = asfloat( spaces.Load4( at ) );
	const float4 rowY = asfloat( spaces.Load4( at + 16 ) );
	const float4 rowW = asfloat( spaces.Load4( at + 48 ) );
	// per side: 1 once a corner is on its inner side
	uint4 inside = 0;
	for ( uint corner = 0; corner < 8; corner++ ) {
		const float4 p = float4( ( corner & 1 ) ? hi.x : lo.x, ( corner & 2 ) ? hi.y : lo.y, ( corner & 4 ) ? hi.z : lo.z, 1.0 );
		const float x = dot( p, rowX );
		const float y = dot( p, rowY );
		const float w = dot( p, rowW );
		inside = max( inside, uint4( x <= w, x >= -w, y <= w, y >= -w ) );
	}
	if ( any( inside == 0 ) ) {
		commands.Store( command * COMMAND_BYTES + COMMAND_INSTANCES, 0 );
	}
}
