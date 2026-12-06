// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	A material's own maps (roughnessmap, metalnessmap, aomap, parallaxmap), shared by the PBR=1 programs:
	gbuffer_pbr, interaction_pbr, interaction_rt_pbr. Masks in the green channel, laid as the diffuse map is.
	rpPbrParms: x which maps it has (PBR_*), y the depth of the parallax in texture coordinates.
*/

static const uint PBR_ROUGHNESS = 8;
static const uint PBR_METALNESS = 16;
static const uint PBR_OCCLUSION = 32;
static const uint PBR_HEIGHT = 64;

// the least alpha (roughness squared) of a highlight: no narrower than a point light can show
static const float PBR_ALPHA_LEAST = 0.05;

// A metal's highlight over its diffuse colour: what the specular modifier, decoded as 2 x the colour, is over
// the diffuse one (4.6 to 4.95 by the colour).
static const float PBR_METAL_SPECULAR = 4.6;

// GGX times pi, as the diffuse term has no 1 / pi, over the visibility 4 ( L.H )^2.
float PbrLobe( float roughness, float nDotH, float lDotH ) {
	const float alpha = max( roughness * roughness, PBR_ALPHA_LEAST );
	const float spread = nDotH * nDotH * ( alpha * alpha - 1.0 ) + 1.0;
	return ( alpha * alpha ) / ( spread * spread * 4.0 * max( lDotH * lDotH, 0.1 ) );
}

// What every texture coordinate of the pixel moves by: the height under it about its middle, along the way to
// the eye (tangent space). Not divided by the view's z: the shift stays small at a grazing view.
// With a sampler that has no LOD bias of its own (a record's, include/sceneDraw.hlsli).
float2 PbrParallax( Texture2D heightMap, SamplerState heightSampler, float2 uv, float3 toView, float scale, float bias ) {
	const float height = heightMap.SampleBias( heightSampler, uv, bias ).g - 0.5;
	return normalize( toView ).xy * ( height * scale );
}

float2 PbrParallax( Texture2D heightMap, SamplerState heightSampler, float2 uv, float3 toView, float scale ) {
	const float height = heightMap.Sample( heightSampler, uv ).g - 0.5;
	return normalize( toView ).xy * ( height * scale );
}
