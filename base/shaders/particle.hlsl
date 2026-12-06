// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	A particle stage (RB_BindParticle): texture_color's texture times the vertex colour, plus

	  the soft fade     where the quad meets the scene's depth (rpSoftParticle, GLS_SoftParticleMode; y < 0: none)
	  the flipbook      COLOR1 = the step to the next frame in cells (128 = none), the blend, 255 when it is set
	                    (idParticleStage::CreateParticle); rpParticleGrid.xy is the size of a cell
	  its motion        a material's flipbookMotion (rpParticleGrid.w, the reach in cells): where a frame's picture
	                    goes by the next one. Both frames of a blend are read moved along it, so the picture flows
	                    from one to the other and no double image fades through
	  the heat ramp     a material's emissiveRamp (rpParticle.z): the texture's red times the vertex colour is a
	                    heat, the ramp gives its colour and rpParticle.w how much brighter the hottest is; alpha
	                    stays the texture's times the vertex colour's
	  the light         a material's particleLit (rpParticleGrid.z): four point lights around the surface, per vertex,
	                    without shadows, over the material's own ambient (RB_ParticleLights)
	  the near fade     a material's particleNearFade (rpParticle.z = 1 / distance, w the blend's mode): out from
	                    that view depth to a quarter of it

	A particle that fades out cools through the ramp instead of only dimming.
*/

#include "include/common.hlsli"

cbuffer VertexParms : register( b0 ) {
	float4 rpVertexColorModulate;
	float4 rpVertexColorAdd;
	float4 rpColor;
	float4 rpMVPmatrixX;
	float4 rpMVPmatrixY;
	float4 rpMVPmatrixZ;
	float4 rpMVPmatrixW;
	float4 rpTextureMatrixS;
	float4 rpTextureMatrixT;
	float4 rpParticleGrid;		// xy the size of a flipbook cell in texture coordinates, z 1: lit, w the motion's reach in cells
	float4 rpParticleLightOrigin0;	// a point light in the surface's space, w = 1 / its radius
	float4 rpParticleLightOrigin1;
	float4 rpParticleLightOrigin2;
	float4 rpParticleLightOrigin3;
	float4 rpParticleLightColor0;	// its colour; the first one's w is the light the material has of its own
	float4 rpParticleLightColor1;
	float4 rpParticleLightColor2;
	float4 rpParticleLightColor3;
};

cbuffer PixelParms : register( b1 ) {
	float4 rpProjectionMatrixZ;
	float4 rpAlphaTest;
	float4 rpSoftParticle;		// 1 / fade depth, GLS_SoftParticleMode or -1, the viewport's origin (texel 0 of the copy)
	float4 rpParticle;			// x 1: the heat ramp, y how much brighter the hottest is, z 1 / near fade distance, w its mode
};

TEXTURE2D( Texture2D, textureMap, 0 );
SAMPLER( textureSampler, 0 );
TEXTURE2D( Texture2D, viewDepthMap, 1 );	// the view's depth copy: GL window z
TEXTURE2D( Texture2D, rampMap, 2 );
SAMPLER( rampSampler, 2 );
TEXTURE2D( Texture2D, motionMap, 3 );
SAMPLER( motionSampler, 3 );

// idRenderMatrix::ApplyDepthHack: the weapon's clip z is a quarter of the true one
static const float WEAPON_DEPTH_SCALE = 0.25;

// as motionBlur.hlsl; the far clear (z 1) lies past the plane of GL's infinite projection (-0.999): no depth
float ViewDepth( float windowZ ) {
	const float denominator = -rpProjectionMatrixZ.z - ( windowZ * 2.0 - 1.0 );
	return ( denominator > 0.0 ) ? -rpProjectionMatrixZ.w / denominator : 1e30;
}

// a covering ramp particle: its cover at full glow, and the heat that reaches it
static const float COVER = 0.7;
static const float COVER_HEAT = 2.4;

struct VSInput {
	float4 position : POSITION;
	float2 texcoord : TEXCOORD0;
	float4 color : COLOR0;
	float4 color2 : COLOR1;
};

struct VSOutput {
	float4 position : SV_Position;
	float2 texcoord : TEXCOORD0;
	float4 color : COLOR0;
	float3 nextFrame : TEXCOORD1;	// the next frame's coordinates and its weight
	float4 heatColor : COLOR1;		// the vertex colour not decoded: a heat is no colour
	float3 light : TEXCOORD2;		// what lights a particleLit material here; 1 without
	float2 motion : TEXCOORD3;		// the motion image's reach in texture coordinates; 0 without
};

static const float PARTICLE_LIGHT_GAIN = 2.0;

// A point light without a shadow: full at its origin, none at its radius.
float3 PointLight( float4 origin, float3 color, float3 position ) {
	const float d = length( position - origin.xyz ) * origin.w;
	// smoke scatters to every side: more of the light than a wall that faces away gets
	return color * ( PARTICLE_LIGHT_GAIN * saturate( 1.0 - d * d ) );
}

VSOutput VSMain( VSInput input ) {
	VSOutput output;
	float4 glPosition;
	glPosition.x = dot4( input.position, rpMVPmatrixX );
	glPosition.y = dot4( input.position, rpMVPmatrixY );
	glPosition.z = dot4( input.position, rpMVPmatrixZ );
	glPosition.w = dot4( input.position, rpMVPmatrixW );
	precise float4 position = GLClipToD3D( glPosition );
	output.position = position;

	output.texcoord.x = dot4( input.texcoord.xy, rpTextureMatrixS );
	output.texcoord.y = dot4( input.texcoord.xy, rpTextureMatrixT );

	const bool flipbook = input.color2.w > 0.5;
	const float2 step = flipbook ? ( round( input.color2.xy * 255.0 ) - 128.0 ) * rpParticleGrid.xy : 0.0;
	const float2 next = input.texcoord.xy + step;
	output.nextFrame.x = dot4( next, rpTextureMatrixS );
	output.nextFrame.y = dot4( next, rpTextureMatrixT );
	output.nextFrame.z = flipbook ? input.color2.z : 0.0;
	// the stage's matrix of a flipbook only moves it
	output.motion = flipbook ? rpParticleGrid.xy * rpParticleGrid.w : 0.0;

	output.light = 1.0;
	if ( rpParticleGrid.z > 0.5 ) {
		output.light = rpParticleLightColor0.w + PointLight( rpParticleLightOrigin0, rpParticleLightColor0.rgb, input.position.xyz )
			+ PointLight( rpParticleLightOrigin1, rpParticleLightColor1.rgb, input.position.xyz )
			+ PointLight( rpParticleLightOrigin2, rpParticleLightColor2.rgb, input.position.xyz )
			+ PointLight( rpParticleLightOrigin3, rpParticleLightColor3.rgb, input.position.xyz );
	}

	output.heatColor = saturate( ( ( input.color * rpVertexColorModulate ) + rpVertexColorAdd ) * rpColor );
	const float4 vertexColor = ( DecodeColor( input.color ) * rpVertexColorModulate ) + rpVertexColorAdd;
	output.color = saturate( vertexColor * rpColor );
	return output;
}

float4 PSMain( VSOutput input ) : SV_Target {
	float4 texel;
	if ( input.nextFrame.z > 0.0 && input.motion.x > 0.0 ) {
		// what is here now left the first frame a part of the way back and reaches the second the rest ahead
		const float2 way = ( motionMap.Sample( motionSampler, input.texcoord ).rg * 2.0 - 1.0 ) * input.motion;
		texel = lerp( textureMap.Sample( textureSampler, input.texcoord - way * input.nextFrame.z ),
			textureMap.Sample( textureSampler, input.nextFrame.xy + way * ( 1.0 - input.nextFrame.z ) ), input.nextFrame.z );
	} else {
		texel = textureMap.Sample( textureSampler, input.texcoord );
		if ( input.nextFrame.z > 0.0 ) {
			texel = lerp( texel, textureMap.Sample( textureSampler, input.nextFrame.xy ), input.nextFrame.z );
		}
	}

	float4 color;
	if ( rpParticle.x > 0.5 ) {
		const float heat = saturate( texel.r * max( input.heatColor.r, max( input.heatColor.g, input.heatColor.b ) ) );
		const float3 ramp = DecodeColor( rampMap.SampleLevel( rampSampler, float2( heat, 0.5 ), 0.0 ).rgb );
		color.rgb = ramp * ( 1.0 + rpParticle.y * heat * heat * heat );
		// what a covering (premultiplied) stage hides behind it: as much as it glows, so its cold rim darkens nothing
		color.a = texel.a * input.color.a * COVER * saturate( heat * COVER_HEAT );
	} else {
		color = SceneColor( texel, 0 ) * input.color;
		color.rgb *= input.light;
	}
	clip( color.a - rpAlphaTest.x );

	int mode = int( rpSoftParticle.y );
	float fade = 1.0;
	if ( mode >= 0 ) {
		// the fragment's own z: a depth hack moves it, and the depth test sees the moved one
		const float sceneZ = viewDepthMap.Load( int3( int2( input.position.xy ) - int2( rpSoftParticle.zw ), 0 ) ).x;
		// the weapon's squeezed z reads as a surface a few units away: a scene z that close counts as far, so smoke in
		// front of the weapon still covers it (a true surface that close is within 2.7 times the near plane)
		const bool weapon = sceneZ * 2.0 - 1.0 <= WEAPON_DEPTH_SCALE * -rpProjectionMatrixZ.z;
		fade = weapon ? 1.0 : saturate( ( ViewDepth( sceneZ ) - ViewDepth( input.position.z ) ) * rpSoftParticle.x );
	}
	if ( rpParticle.z > 0.0 ) {
		// 0 at a quarter of the distance, 1 from the distance on
		fade *= saturate( ( ViewDepth( input.position.z ) * rpParticle.z - 0.25 ) / 0.75 );
		mode = int( rpParticle.w );
	}
	if ( mode == 0 ) {
		color.rgb *= fade;
	} else if ( mode == 1 ) {
		color.a *= fade;
	} else if ( mode == 2 ) {
		color *= fade;
	} else if ( mode == 3 ) {
		color.rgb = lerp( 1.0, color.rgb, fade );
	}
	return SceneOutput( color );
}
