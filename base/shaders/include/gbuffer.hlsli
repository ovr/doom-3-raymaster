// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The thin G-buffer (R14 of RenderBackend.h), written by gbuffer.hlsl and gbuffer_scene.hlsl after the depth pass:

	  GB0  R16G16_SNORM         the world normal, octahedral
	  GB1  R8G8B8A8_UNORM_SRGB  rgb F0, the reflectance at normal incidence (linear; the view encodes it), a roughness
	  GB2  R16G16_FLOAT         the motion in pixels of the scene from the previous frame to this one, +y up
	  GB3  R8G8B8A8_UNORM_SRGB  rgb the albedo: the diffuse map times its stage colour (linear; the view encodes it);
	                            a what was drawn: 0 nothing, 1 a surface, 0.5 one under the weapon's depth hack,
	                            whose clip z is a quarter of the true one; a material with an aomap writes its
	                            occlusion below these: 13/16..1 a surface, 5/16..1/2 the weapon's (GBufferAlpha)
	  GB4  R32_UINT             the id: in the low GBUFFER_ID_RECORD_BITS the surface's geometry record of the GPU
	                            scene + 1 (0: the tables do not hold it), above them GBUFFER_ID_* flags

	F0 is the surface's own also where it must not reflect the scene again (the weapon, a GUI, a mirror): the id
	says so, and the roughness there is that of F0 0 (1) or its map's. A reader of reflections takes F0 through GBufferReflectedF0.

	A cleared texel is no surface: normal (0, 0), F0 0, no motion, albedo and its alpha 0, id 0.
*/

static const uint GBUFFER_ID_RECORD_BITS = 24;
static const uint GBUFFER_ID_NO_REFLECT = 1u << 24;	// the scene is not reflected in it
// lit by the interactions only: its lights cannot be told from the G-buffer (several stage groups, a vertex colour
// on them), or the entity's are not the scene's (a spectrum, a depth hack, no dynamic interactions)
static const uint GBUFFER_ID_FORWARD = 1u << 25;
// fogged by draws only: fog and blend lights take no such surface, or not at its depth (the weapon, a depth hack)
static const uint GBUFFER_ID_NO_FOG = 1u << 26;

float3 GBufferReflectedF0( float3 f0, uint id ) {
	return ( ( id & GBUFFER_ID_NO_REFLECT ) != 0 ) ? float3( 0.0, 0.0, 0.0 ) : f0;
}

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
