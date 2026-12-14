// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	A volumeLit stage (renderer/Material.h) in a vertex stage: its colour times the light the irradiance volume (R32,
	include/rtVolume.hlsli) holds at the vertex, times the scale, at most the colour itself. b5 is
	d3d12VolumeResources_t: rtVolumeProbes 0 (no volume, a stage that is not volumeLit) leaves the colour as it is.
*/

#include "colorspace.hlsli"
#include "rtVolume.hlsli"

cbuffer VolumeResources : register( b5 ) {
	uint rtVolumeProbes;
	float3 rtVolumeEye;
	float rtVolumeScale;
	float3 rtVolumeUnused;
};

// colour: the vertex stage's output colour; world: the vertex in the world.
float4 VolumeLitColor( float4 colour, float3 world ) {
	if ( rtVolumeProbes == 0 ) {
		return colour;
	}
	RtVolumeView volume;
	volume.probes = rtVolumeProbes;
	volume.eye = rtVolumeEye;
	float held;
	const float3 light = RtVolumeAround( volume, world, held );
	// where the volume holds nothing (outside it, a probe not yet updated) the stage stays as made
	float3 lit = lerp( float3( 1.0, 1.0, 1.0 ), min( light * rtVolumeScale, 1.0 ), held );
	// the gamma phase's colours are sRGB: the factor that scales their light
	if ( GammaPhase() ) {
		lit = LinearToSRGB( lit );
	}
	return float4( colour.rgb * lit, colour.a );
}
