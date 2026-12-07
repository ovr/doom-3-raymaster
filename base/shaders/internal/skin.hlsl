// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// R26: a skinned geometry, a thread per vertex, into SKINNED_VERT_BYTES (RenderBackendTypes.h). The sum and its
// order are id's skinning.inc's, joints and weights whole bytes as GetSkinnedDrawVert reads them; without previous
// joints the previous position is the position to the bit.

cbuffer SkinParms : register( b1 ) {
	uint sourceSrv;		// the vertex buffer, raw
	uint sourceOffset;	// bytes of the geometry's first idDrawVert
	uint numVerts;
	uint jointSrv;		// the frame's joint buffer, raw
	uint jointOffset;	// bytes of the block's first joint
	uint prevRow;		// float4 rows past jointOffset of the previous joints; 0: none
	uint targetUav;		// the skinned vertices, raw
	uint targetOffset;	// bytes of the geometry's first skinned vertex
};

static const uint SKINNED_VERT_BYTES = 64;

struct Rows {
	float4 x;
	float4 y;
	float4 z;
};

Rows Skin( ByteAddressBuffer joints, uint base, uint indexes, uint weights ) {
	Rows m = { float4( 0.0, 0.0, 0.0, 0.0 ), float4( 0.0, 0.0, 0.0, 0.0 ), float4( 0.0, 0.0, 0.0, 0.0 ) };
	[unroll]
	for ( uint j = 0; j < 4; j++ ) {
		const uint at = base + ( ( indexes >> ( j * 8 ) ) & 0xFF ) * 48;
		const float weight = float( ( weights >> ( j * 8 ) ) & 0xFF ) * ( 1.0 / 255.0 );
		m.x += asfloat( joints.Load4( at ) ) * weight;
		m.y += asfloat( joints.Load4( at + 16 ) ) * weight;
		m.z += asfloat( joints.Load4( at + 32 ) ) * weight;
	}
	return m;
}

float3 Position( Rows m, float4 position ) {
	return float3( dot( m.x, position ), dot( m.y, position ), dot( m.z, position ) );
}

float3 Direction( Rows m, float3 direction ) {
	return normalize( float3( dot( m.x.xyz, direction ), dot( m.y.xyz, direction ), dot( m.z.xyz, direction ) ) );
}

float3 Decode( uint packed ) {
	return float3( packed & 0xFF, ( packed >> 8 ) & 0xFF, ( packed >> 16 ) & 0xFF ) * ( 2.0 / 255.0 ) - 1.0;
}

[numthreads( 64, 1, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( id.x >= numVerts ) {
		return;
	}
	ByteAddressBuffer source = ResourceDescriptorHeap[sourceSrv];
	ByteAddressBuffer joints = ResourceDescriptorHeap[jointSrv];
	RWByteAddressBuffer target = ResourceDescriptorHeap[targetUav];
	const uint4 head = source.Load4( sourceOffset + id.x * 32 );		// xyz, st
	const uint4 tail = source.Load4( sourceOffset + id.x * 32 + 16 );	// normal, tangent, color (joints), color2 (weights)
	const float4 bind = float4( asfloat( head.xyz ), 1.0 );

	const Rows rows = Skin( joints, jointOffset, tail.z, tail.w );
	precise const float3 position = Position( rows, bind );
	precise float3 previous = position;
	if ( prevRow != 0 ) {
		previous = Position( Skin( joints, jointOffset + prevRow * 16, tail.z, tail.w ), bind );
	}
	const float3 normal = Direction( rows, Decode( tail.x ) ) * 0.5 + 0.5;
	const float3 tangent = Direction( rows, Decode( tail.y ) ) * 0.5 + 0.5;

	const uint at = targetOffset + id.x * SKINNED_VERT_BYTES;
	target.Store4( at, uint4( asuint( position ), head.w ) );
	target.Store4( at + 16, uint4( asuint( normal ), tail.z ) );
	target.Store4( at + 32, uint4( asuint( tangent ), asuint( float( tail.y >> 24 ) * ( 1.0 / 255.0 ) ) ) );
	target.Store4( at + 48, uint4( asuint( previous ), tail.w ) );
}
