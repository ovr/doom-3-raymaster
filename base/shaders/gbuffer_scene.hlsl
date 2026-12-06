// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// The thin G-buffer (include/gbuffer.hlsli) of a surface of the GPU scene, from its tables (include/sceneDraw.hlsli):
// gbuffer.hlsl and gbuffer_pbr in one. The draw writes its depth and black into the scene too, as the depth pass
// does, so it stands with that pass before it or without. SKINNED=1 is gbuffer_scene_skinned.

#include "include/common.hlsli"
#include "include/gbuffer.hlsli"
#include "include/pbr.hlsli"
#include "include/sceneDraw.hlsli"
#if SKINNED
#define JOINT_VECTORS 816
#include "include/skinning.hlsli"
#endif

cbuffer VertexParms : register( b0 ) {
	float4 rpGlobalEyePos;
};

// rpGBufferParms: x the gloss scale, zw half the viewport in pixels. rpSceneParms: x the bias of every mip level
// (the samplers of the records have none), y 1 when a height map may shift the textures (r_parallax)
cbuffer PixelParms : register( b1 ) {
	float4 rpGBufferParms;
	float4 rpSceneParms;
};

struct VSInput {
	float4 position : POSITION;
	float2 texcoord : TEXCOORD0;
	float4 normal : NORMAL;
	float4 tangent : TANGENT;
#if SKINNED
	float4 color : COLOR0;
	float4 color2 : COLOR1;
#endif
};

struct VSOutput {
	float4 position : SV_Position;
	float4 uv : TEXCOORD0;				// xy bump, zw specular
	float3 tangent : TEXCOORD1;			// world space
	float3 binormal : TEXCOORD2;
	float3 normal : TEXCOORD3;
	float3 toEye : TEXCOORD4;
	float3 clip : TEXCOORD5;			// GL clip xyw of this frame
	float3 prevClip : TEXCOORD6;		// and of the previous one
	float4 diffuseUV : TEXCOORD7;		// xy diffuse, zw the alpha-tested stage
};

VSOutput VSMain( VSInput input ) {
	VSOutput output;
	const SceneSpace space = SceneLoadSpace();
	const uint material = SceneMaterial();
	const float4 vNormal = input.normal * 2.0 - 1.0;
	const float4 vTangent = input.tangent * 2.0 - 1.0;
	const float3 vBinormal = cross( vNormal.xyz, vTangent.xyz ) * vTangent.w;
#if SKINNED
	const SkinMatrix skin = SkinningMatrix( input.color, input.color2 );
	const float3 normal = SkinDirection( skin, vNormal.xyz );
	const float3 tangent = SkinDirection( skin, vTangent.xyz );
	const float3 binormal = SkinDirection( skin, vBinormal );
	const float4 modelPosition = SkinPosition( skin, input.position );
	precise const float4 prevPosition = SkinPosition( SkinningMatrixAt( input.color, input.color2, int( SceneJointRow() ) ), input.position );
#else
	const float3 normal = vNormal.xyz;
	const float3 tangent = vTangent.xyz;
	const float3 binormal = vBinormal;
	const float4 modelPosition = input.position;
	const float4 prevPosition = input.position;
#endif

	float4 glPosition;
	glPosition.x = dot4( modelPosition, space.mvp[0] );
	glPosition.y = dot4( modelPosition, space.mvp[1] );
	glPosition.z = dot4( modelPosition, space.mvp[2] );
	glPosition.w = dot4( modelPosition, space.mvp[3] );
	precise float4 position = GLClipToD3D( glPosition );
	output.position = position;

	// both the same way, so a still surface has no motion to the bit
	precise float3 clip = glPosition.xyw;
	precise float3 prevClip = float3( dot4( prevPosition, space.prevMvpX ), dot4( prevPosition, space.prevMvpY ),
		dot4( prevPosition, space.prevMvpW ) );
	output.clip = clip;
	output.prevClip = prevClip;

	float4 s;
	float4 t;
	SceneTextureMatrix( material, SCENE_TEX_BUMP, s, t );
	output.uv.x = dot4( input.texcoord.xy, s );
	output.uv.y = dot4( input.texcoord.xy, t );
	SceneTextureMatrix( material, SCENE_TEX_SPECULAR, s, t );
	output.uv.z = dot4( input.texcoord.xy, s );
	output.uv.w = dot4( input.texcoord.xy, t );
	SceneTextureMatrix( material, SCENE_TEX_DIFFUSE, s, t );
	output.diffuseUV.x = dot4( input.texcoord.xy, s );
	output.diffuseUV.y = dot4( input.texcoord.xy, t );
	SceneTextureMatrix( material, SCENE_TEX_ALPHA, s, t );
	output.diffuseUV.z = dot4( input.texcoord.xy, s );
	output.diffuseUV.w = dot4( input.texcoord.xy, t );

	output.tangent = float3( dot3( space.model[0], tangent ), dot3( space.model[1], tangent ), dot3( space.model[2], tangent ) );
	output.binormal = float3( dot3( space.model[0], binormal ), dot3( space.model[1], binormal ), dot3( space.model[2], binormal ) );
	output.normal = float3( dot3( space.model[0], normal ), dot3( space.model[1], normal ), dot3( space.model[2], normal ) );
	const float3 worldPosition = float3( dot4( modelPosition, space.model[0] ), dot4( modelPosition, space.model[1] ),
		dot4( modelPosition, space.model[2] ) );
	output.toEye = rpGlobalEyePos.xyz - worldPosition;
	return output;
}

struct PSOutput {
	float2 normal : SV_Target0;
	float4 material : SV_Target1;
	float2 motion : SV_Target2;
	float4 albedo : SV_Target3;
	uint id : SV_Target4;
	float4 scene : SV_Target5;
};

PSOutput PSMain( VSOutput input ) {
	const ByteAddressBuffer materials = ResourceDescriptorHeap[sceneMaterials];
	const uint material = SceneMaterial();
	const uint2 head = materials.Load2( material );
	const float bias = rpSceneParms.x;
	uint flags = head.x;
	if ( rpSceneParms.y == 0.0 ) {
		flags &= ~SCENE_MAT_HEIGHT;
	}
	const bool weapon = ( SceneSpaceFlags() & SCENE_SPACE_WEAPON ) != 0;

	// the depth pass's test of the one alpha-tested stage, and what it writes into the scene's alpha
	float sceneAlpha = 1.0;
	if ( ( flags & SCENE_MAT_ALPHA_TEST ) != 0 ) {
		const float2 alphaTest = asfloat( materials.Load2( material + SCENE_MAT_ALPHA ) );
		const float alpha = SceneTexture( material, SCENE_TEX_ALPHA ).SampleBias( SceneSampler( material, SCENE_TEX_ALPHA ), input.diffuseUV.zw, bias ).a
			* saturate( alphaTest.y );
		clip( alpha - alphaTest.x );
		sceneAlpha = saturate( alpha );
	}

	float2 diffuseUV = input.diffuseUV.xy;
	if ( ( flags & SCENE_MAT_HEIGHT ) != 0 ) {
		const float3 toView = float3( dot( input.toEye, input.tangent ), dot( input.toEye, input.binormal ), dot( input.toEye, input.normal ) );
		const float2 shift = PbrParallax( SceneTexture( material, SCENE_TEX_HEIGHT ), SceneSampler( material, SCENE_TEX_HEIGHT ), diffuseUV, toView,
			asfloat( materials.Load( material + 8 ) ), bias );
		input.uv += shift.xyxy;
		diffuseUV += shift;
	}
	const float4 bump = SceneTexture( material, SCENE_TEX_BUMP ).SampleBias( SceneSampler( material, SCENE_TEX_BUMP ), input.uv.xy, bias );
	const float4 specMap = DecodeColor( SceneTexture( material, SCENE_TEX_SPECULAR ).SampleBias( SceneSampler( material, SCENE_TEX_SPECULAR ), input.uv.zw, bias ) );
	const float3 diffuseColor = DecodeColor( asfloat( materials.Load3( material + SCENE_MAT_COLORS ) ) );
	const float3 specularColor = DecodeColor( asfloat( materials.Load3( material + SCENE_MAT_COLORS + 16 ) ) );

	// the decode of interaction.hlsl
	float3 localNormal;
	localNormal.xy = bump.wy - 0.5;
	localNormal.z = sqrt( abs( dot( localNormal.xy, localNormal.xy ) - 0.25 ) );
	localNormal = normalize( localNormal );

	float3 normal = normalize( input.normal );
	float3 worldNormal = localNormal.x * input.tangent + localNormal.y * input.binormal + localNormal.z * input.normal;
	if ( ( flags & SCENE_MAT_TWO_SIDED ) != 0 && dot( normal, input.toEye ) < 0.0 ) {
		worldNormal = -worldNormal;
	}

	PSOutput output;
	output.normal = EncodeOctahedral( normalize( worldNormal ) );

	// the weapon must not reflect the scene again: its roughness is that of nothing reflected
	float3 f0 = saturate( specMap.rgb * specularColor );
	const float3 reflectedF0 = !weapon ? f0 : float3( 0.0, 0.0, 0.0 );
	const float gloss = saturate( sqrt( dot( reflectedF0, float3( 0.2126, 0.7152, 0.0722 ) ) ) * rpGBufferParms.x );
	float roughness = 1.0 - gloss;

	// interaction.hlsl's diffuse without the light; the vertex colour white, as for a traced hit
	const float3 diffuse = DecodeColor( ConvertYCoCgToRGB( SceneTexture( material, SCENE_TEX_DIFFUSE ).SampleBias( SceneSampler( material, SCENE_TEX_DIFFUSE ), diffuseUV, bias ) ) );
	float3 albedo = saturate( diffuse * diffuseColor );
	if ( ( flags & SCENE_MAT_ROUGHNESS ) != 0 ) {
		roughness = SceneTexture( material, SCENE_TEX_ROUGHNESS ).SampleBias( SceneSampler( material, SCENE_TEX_ROUGHNESS ), diffuseUV, bias ).g;
	}
	if ( ( flags & SCENE_MAT_METALNESS ) != 0 ) {
		// a metal reflects in its own colour and scatters nothing; one that does not reflect here keeps its albedo
		const float metal = SceneTexture( material, SCENE_TEX_METALNESS ).SampleBias( SceneSampler( material, SCENE_TEX_METALNESS ), diffuseUV, bias ).g;
		if ( !weapon ) {
			f0 = lerp( f0, albedo, metal );
			albedo *= 1.0 - metal;
		}
	}
	float occlusion = 1.0;
	if ( ( flags & SCENE_MAT_OCCLUSION ) != 0 ) {
		occlusion = SceneTexture( material, SCENE_TEX_OCCLUSION ).SampleBias( SceneSampler( material, SCENE_TEX_OCCLUSION ), diffuseUV, bias ).g;
	}
	output.material = float4( f0, roughness );
	output.albedo = float4( albedo, GBufferAlpha( weapon, occlusion ) );

	output.motion = float2( 0.0, 0.0 );
	if ( input.prevClip.z > 0.0 ) {
		output.motion = ( input.clip.xy / input.clip.z - input.prevClip.xy / input.prevClip.z ) * rpGBufferParms.zw;
	}
	output.id = sceneRecord2 | ( weapon ? GBUFFER_ID_NO_REFLECT : 0u );
	output.scene = float4( 0.0, 0.0, 0.0, sceneAlpha );
	return output;
}
