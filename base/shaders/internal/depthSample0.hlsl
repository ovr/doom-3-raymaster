// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../include/bindless.hlsli"

// R14 under MSAA: sample 0 of the scene's depth (its R24 view) into a one-sample D24S8 target, the value as it is
// stored, which the G-buffer's draws and the passes that read the depth take.
TEXTURE2D( Texture2DMS<float>, depth, 0 );

float PSMain( float4 position : SV_Position ) : SV_Depth {
	return depth.Load( int2( position.xy ), 0 );
}
