// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// R23: one output of internal/screenLight.hlsl added to its target, the scene or the light target.

cbuffer AddParms : register( b1 ) {
	int2 first;		// the target's pixel of the source's first texel
	uint sourceSrv;
	uint unused;
};

float4 PSMain( float4 position : SV_Position ) : SV_Target {
	Texture2D<float4> source = ResourceDescriptorHeap[sourceSrv];
	return source.Load( int3( int2( position.xy ) - first, 0 ) );
}
