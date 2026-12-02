// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The thin G-buffer (R14 of RenderBackend.h), written by gbuffer.hlsl after the depth pass:

	  GB0  R16G16_SNORM         the world normal, octahedral
	  GB1  R8G8B8A8_UNORM_SRGB  rgb F0, the reflectance at normal incidence (linear; the view encodes it), a roughness
	  GB2  R16G16_FLOAT         the motion in pixels of the scene from the previous frame to this one, +y up
	  GB3  R8G8B8A8_UNORM_SRGB  rgb the albedo: the diffuse map times its stage colour (linear; the view encodes it);
	                            a what was drawn: 0 nothing, 1 a surface, 0.5 one under the weapon's depth hack,
	                            whose clip z is a quarter of the true one; a material with an aomap writes its
	                            occlusion below these: 13/16..1 a surface, 5/16..1/2 the weapon's (GBufferAlpha)

	A cleared texel is no surface: normal (0, 0), F0 0, no motion, albedo and its alpha 0.
*/

static const float GBUFFER_WEAPON = 0.5;

bool GBufferDrawn( float albedoAlpha ) {
	return albedoAlpha > 0.25;
}

bool GBufferWeapon( float albedoAlpha ) {
	return albedoAlpha > 0.25 && albedoAlpha < 0.75;
}

static const float GBUFFER_OCCLUSION_SPAN = 0.1875;

// The alpha of a surface whose ambient light the material occludes: 1 open, 0 closed.
float GBufferAlpha( bool weapon, float occlusion ) {
	return ( weapon ? GBUFFER_WEAPON : 1.0 ) - GBUFFER_OCCLUSION_SPAN * ( 1.0 - saturate( occlusion ) );
}

// 1 for a surface without an aomap.
float GBufferOcclusion( float albedoAlpha ) {
	const float open = GBufferWeapon( albedoAlpha ) ? GBUFFER_WEAPON : 1.0;
	return saturate( 1.0 - ( open - albedoAlpha ) / GBUFFER_OCCLUSION_SPAN );
}

float2 OctahedralWrap( float2 v ) {
	return ( 1.0 - abs( v.yx ) ) * select( v >= 0.0, float2( 1.0, 1.0 ), float2( -1.0, -1.0 ) );
}

float2 EncodeOctahedral( float3 n ) {
	n /= abs( n.x ) + abs( n.y ) + abs( n.z );
	return ( n.z >= 0.0 ) ? n.xy : OctahedralWrap( n.xy );
}

float3 DecodeOctahedral( float2 e ) {
	float3 n = float3( e.x, e.y, 1.0 - abs( e.x ) - abs( e.y ) );
	const float t = saturate( -n.z );
	n.xy += select( n.xy >= 0.0, float2( -t, -t ), float2( t, t ) );
	return normalize( n );
}
