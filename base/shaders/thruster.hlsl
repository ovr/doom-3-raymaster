// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	The exhaust of a thruster as a volume. The quad is only a window on it: a billboard around the jet (a particle
	stage "orientation view"). Each pixel walks its ray through the jet's cylinder in the emitter's space, the jet
	along +z, and adds up what glows there, as far as the scene's depth lets it see. So the jet has a body from
	every side, along its axis as well, and ends softly where it meets the floor.

	  the jet's own space        z0                     z0 + length
	  nozzle ->  ================|##>-<##>-<##>-- . . .  |      the core pinches at each shock cell, a Mach
	                             |   plume, torn by noise |      disk glows behind the pinch

	rpUser0: the time, the seconds since the ignition, the time of the cut off (0: it burns), a seed
	rpUser1: the shock cells, the core's radius (of the jet's), the core's gain in the HDR scene, the flow's speed
	rpUser2: the jet's length, its radius, z0
*/

#include "include/common.hlsli"

cbuffer VertexParms : register( b0 ) {
	float4 rpLocalViewOrigin;
	float4 rpMVPmatrixX;
	float4 rpMVPmatrixY;
	float4 rpMVPmatrixZ;
	float4 rpMVPmatrixW;
};

cbuffer PixelParms : register( b1 ) {
	float4 rpProjectionMatrixZ;
	float4 rpSoftParticle;		// zw: the viewport's origin (texel 0 of the depth copy)
	float4 rpUser0;
	float4 rpUser1;
	float4 rpUser2;
};

TEXTURE2D( Texture2D, viewDepthMap, 0 );	// _currentDepth: the view's depth copy, GL window z

static const float PI = 3.14159265;
static const float IGNITION_SECONDS = 0.45;
static const float CUTOFF_SECONDS = 0.6;
static const int STEPS = 28;

struct VSInput {
	float4 position : POSITION;
	float4 color : COLOR0;
};

struct VSOutput {
	float4 position : SV_Position;
	float3 localPosition : TEXCOORD0;
	float3 localViewOrigin : TEXCOORD1;
	float4 color : COLOR0;
};

VSOutput VSMain( VSInput input ) {
	VSOutput output;
	float4 glPosition;
	glPosition.x = dot4( input.position, rpMVPmatrixX );
	glPosition.y = dot4( input.position, rpMVPmatrixY );
	glPosition.z = dot4( input.position, rpMVPmatrixZ );
	glPosition.w = dot4( input.position, rpMVPmatrixW );
	precise float4 position = GLClipToD3D( glPosition );
	output.position = position;
	output.localPosition = input.position.xyz;
	output.localViewOrigin = rpLocalViewOrigin.xyz;
	output.color = saturate( DecodeColor( input.color ) );
	return output;
}

// as texture_color_soft; the far clear lies past the plane of GL's infinite projection: no depth
float ViewDepth( float windowZ ) {
	const float denominator = -rpProjectionMatrixZ.z - ( windowZ * 2.0 - 1.0 );
	return ( denominator > 0.0 ) ? -rpProjectionMatrixZ.w / denominator : 1e30;
}

float Hash( float3 p ) {
	p = frac( p * float3( 0.1031, 0.1030, 0.0973 ) );
	p += dot( p, p.yxz + 33.33 );
	return frac( ( p.x + p.y ) * p.z );
}

float Noise( float3 p ) {
	const float3 cell = floor( p );
	float3 f = frac( p );
	f = f * f * ( 3.0 - 2.0 * f );
	const float a = lerp( lerp( Hash( cell ), Hash( cell + float3( 1, 0, 0 ) ), f.x ),
		lerp( Hash( cell + float3( 0, 1, 0 ) ), Hash( cell + float3( 1, 1, 0 ) ), f.x ), f.y );
	const float b = lerp( lerp( Hash( cell + float3( 0, 0, 1 ) ), Hash( cell + float3( 1, 0, 1 ) ), f.x ),
		lerp( Hash( cell + float3( 0, 1, 1 ) ), Hash( cell + float3( 1, 1, 1 ) ), f.x ), f.y );
	return lerp( a, b, f.z );
}

// What a point of the jet emits: x the tinted gas, y the white hot part, z the cooled gas of the tip and the
// edge. r is 0 on the axis and 1 at the jet's radius, x 0 at the nozzle and 1 at the tip.
float3 Emission( float2 across, float x, float time, float seed ) {
	const float r = length( across );
	if ( r >= 1.0 ) {
		return 0.0;	// outside the plume: no noise to pay for
	}
	const float fall = 1.0 - x;

	// standing shock cells: the core is thin at a node and a disk glows right behind it
	const float open = abs( sin( PI * ( x * rpUser1.x + 0.5 ) ) );
	const float coreRadius = rpUser1.y * ( 0.42 + 0.58 * open ) * ( 0.3 + 0.7 * fall );
	const float inCore = r / max( coreRadius, 0.0001 );
	const float core = exp( -inCore * inCore * 2.2 ) * pow( fall, 1.5 );
	const float inDisk = r / ( rpUser1.y * 0.75 );
	const float disk = pow( 1.0 - open, 4.0 ) * exp( -inDisk * inDisk * 3.0 ) * fall * fall;

	// the plume: the noise flows away from the nozzle and tears the edge more the farther out it is
	const float3 flow = float3( across * 3.2 + seed * 13.0, x * 7.0 - time * rpUser1.w );
	const float torn = Noise( flow ) * 0.65 + Noise( flow * 2.3 + 17.0 ) * 0.35;
	const float plumeRadius = lerp( rpUser1.y * 1.3, 0.85, x );
	const float edge = r / plumeRadius + ( torn - 0.5 ) * ( 0.25 + 0.9 * x );
	const float plume = smoothstep( 1.0, 0.1, edge ) * pow( fall, 1.4 ) * ( 0.5 + 0.5 * torn );
	const float inMouth = r / ( rpUser1.y * 1.4 );
	const float mouth = exp( -inMouth * inMouth * 2.0 ) * exp( -x * 12.0 );

	// the gas cools on its way out and at the edge, where it mixes with the air
	const float cool = saturate( x * 1.3 + edge * 0.35 - 0.15 );
	return float3( plume * 0.3 * ( 1.0 - cool ) + core * 0.9 + mouth * 0.6,
		core * core * 1.3 + disk * 2.5 + mouth * 0.8, plume * 0.3 * cool );
}

float4 PSMain( VSOutput input ) : SV_Target {
	const float time = rpUser0.x;
	const float seed = rpUser0.w;
	const float jetLength = rpUser2.x;
	const float jetRadius = rpUser2.y;
	const float z0 = rpUser2.z;

	float power = saturate( rpUser0.y / IGNITION_SECONDS );
	if ( rpUser0.z > 0.0 ) {
		// an emitter that starts off stops at 1 ms: it never burned, so it has no cut off to show
		power *= ( rpUser0.z > 0.002 ) ? saturate( 1.0 - ( time - rpUser0.z ) / CUTOFF_SECONDS ) : 0.0;
	}
	clip( power - 0.002 );

	// the jet breathes: its length and brightness follow a slow and a fast flicker
	const float flicker = 0.88 + 0.12 * Noise( float3( time * 23.0, seed * 31.0, 0.5 ) );
	const float reach = power * ( 0.82 + 0.18 * Noise( float3( time * 5.0, seed * 3.0, 9.5 ) ) );

	const float3 origin = input.localViewOrigin;
	const float3 toPixel = input.localPosition - origin;
	const float pixelDistance = length( toPixel );
	const float3 dir = toPixel / pixelDistance;

	// the ray's stretch inside the cylinder about z, between the nozzle and the tip
	float near = 0.0;
	float far = 1e30;
	const float a = dot( dir.xy, dir.xy );
	const float b = dot( origin.xy, dir.xy );
	const float c = dot( origin.xy, origin.xy ) - jetRadius * jetRadius;
	if ( a > 1e-6 ) {
		const float disc = b * b - a * c;
		clip( disc );
		const float root = sqrt( max( disc, 0.0 ) );
		near = max( near, ( -b - root ) / a );
		far = min( far, ( -b + root ) / a );
	} else {
		clip( -c );
	}
	if ( abs( dir.z ) > 1e-6 ) {
		const float t0 = ( z0 - origin.z ) / dir.z;
		const float t1 = ( z0 + jetLength * reach - origin.z ) / dir.z;
		near = max( near, min( t0, t1 ) );
		far = min( far, max( t0, t1 ) );
	} else {
		clip( min( origin.z - z0, z0 + jetLength * reach - origin.z ) );
	}

	// the scene stops the ray: depth grows evenly along it, and the quad's own pixel gives the scale
	const float sceneZ = viewDepthMap.Load( int3( int2( input.position.xy ) - int2( rpSoftParticle.zw ), 0 ) ).x;
	const float sceneDistance = pixelDistance * ViewDepth( sceneZ ) / ViewDepth( input.position.z );

	// a surface inside the jet glows where the gas strikes it, and the gas spreads over it
	float3 struck = 0.0;
	if ( sceneDistance > near && sceneDistance < far ) {
		const float3 hit = origin + dir * sceneDistance;
		const float hitX = saturate( ( hit.z - z0 ) / ( jetLength * reach ) );
		const float hitR = length( hit.xy ) / jetRadius;
		const float churn = Noise( float3( hit.xy * 0.09 + seed * 7.0, time * 6.0 ) );
		const float spread = saturate( 1.0 - hitR ) * ( 1.0 - hitX ) * ( 0.55 + 0.9 * churn );
		const float spot = exp( -hitR * hitR / ( rpUser1.y * rpUser1.y * 1.5 ) ) * ( 1.0 - hitX );
		struck = float3( spread * 0.7, spot * 1.6, 0.0 );
	}
	far = min( far, sceneDistance );
	clip( far - near - 0.001 );

	// a fixed offset per pixel hides the steps; the anti-aliasing blurs what is left
	const float jitter = frac( 52.9829189 * frac( dot( input.position.xy, float2( 0.06711056, 0.00583715 ) ) ) );
	const float stride = ( far - near ) / STEPS;
	float3 sum = 0.0;
	for ( int i = 0; i < STEPS; i++ ) {
		const float3 p = origin + dir * ( near + ( i + jitter ) * stride );
		const float x = ( p.z - z0 ) / ( jetLength * reach );
		sum += Emission( p.xy / jetRadius, saturate( x ), time, seed );
	}
	// a chord through the core's middle is about as bright as the surface of before
	sum *= stride / ( jetRadius * rpUser1.y * 0.8 );

	sum += struck;

	const float3 tint = input.color.rgb;
	// the cooled gas leaves the tint for a deep blue
	const float3 cooled = float3( tint.r * 0.5 + 0.06, tint.g * 0.42, tint.b * 1.25 + 0.12 );
	float3 color = tint * sum.x + cooled * sum.z * 1.5;
	color += lerp( tint, 1.0, 0.75 ) * sum.y * ( HdrPhase() ? rpUser1.z : 1.0 );
	color *= power * flicker;
	return SceneOutput( float4( color, 1.0 ) );
}
