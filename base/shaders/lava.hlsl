// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	An add of a lavaFlow material (RB_BindLava): a heavy liquid that creeps. The stage's texture holds what the
	lava emits (rgb) and its heat (alpha: 0 a thick plate of crust, 1 open melt); the flow image is data.

	  the flow     the flow image's RG is a direction (0.5 = none). The heat is read twice, each reading carried
	               along the direction through its phase and faded out where the phase wraps. The phase starts
	               at another time in every place (the image's A) and each cycle reads another part of the
	               texture (LAVA_JUMP), so neither a pulse nor a loop shows
	  the swell    the image's B is how thin the crust is; two readings of it drift across each other and a slow
	               pulse breathes. Thin crust lowers the heat a plate needs to glow: the plates part along
	               their cracks and close again, instead of dimming as a whole
	  the plates   in patches (both ends of the image's A at another scale) the texture is read turned and larger, so a
	               lake does not repeat one size of plate
	  the regions  over a lake the crust is thicker and thinner in regions many plates wide: a field of dark
	               plates here, open cracks there, not one net of cracks to the horizon
	  the melt     where the crust is thinnest it opens: no plates, a melt of bright and dark threads drawn out along
	               the flow (the image's A read at several points down the direction), carried as the heat is
	  the shore    where a material blends the lava into rock by the vertex colour, the crust is thin half way:
	               the lava glows along the rock it meets
	  the colour   a material's emissiveRamp at the heat, the hottest 1 + boost times brighter (rpLava.z);
	               without a ramp the texture's rgb, dimmed and reddened by the crust

	The stage's own matrix still scrolls and scales the whole, as in the material.
*/

#include "include/common.hlsli"
#include "include/rtDraw.hlsli"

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
	float4 rpModelMatrixX;
	float4 rpModelMatrixY;
	float4 rpModelMatrixZ;
};

cbuffer PixelParms : register( b1 ) {
	float4 rpAlphaTest;
	float4 rpLava;			// the flow's cycle count (wrapped to 0..64), its reach in texture repeats, the boost, 1: a ramp
	float4 rpLavaDrift;		// xy the drift of the crust field, z the pulse's time (wrapped to 0..1: only whole multiples)
};

TEXTURE2D( Texture2D, textureMap, 0 );
SAMPLER( textureSampler, 0 );
TEXTURE2D( Texture2D, flowMap, 1 );
SAMPLER( flowSampler, 1 );
TEXTURE2D( Texture2D, rampMap, 2 );
SAMPLER( rampSampler, 2 );

// the flow field covers this many repeats of the texture, the crust field more
static const float FLOW_SCALE = 1.0 / 3.0;
static const float CRUST_SCALE = 1.0 / 5.0;
static const float NOISE_SCALE = 0.9;
// the patches of large plates, and their size against the texture's own
static const float PATCH_SCALE = 1.0 / 7.0;
static const float LARGE_PLATES = 0.59;
// a cycle's step through the texture: 64 of them are whole repeats, where the cycle count wraps
static const float2 LAVA_JUMP = float2( 13.0, 29.0 ) / 64.0;
// the heat a plate needs to glow under the thickest and the thinnest crust
static const float THICK_CRUST = 0.46;
static const float THIN_CRUST = -0.22;
static const float PULSE = 0.16;
static const float PLATE_DARK = 0.45;
static const float SHORE = 0.55;
// the bank: rock that stands in the lava or bounds it is found by BANK_RAYS short rays along the surface, BANK_LIFT
// over it and BANK_REACH long (world units); next to it the crust is thin and the melt shows, as at a blend's shore
static const int BANK_RAYS = 4;
static const float BANK_REACH = 40.0;
static const float BANK_LIFT = 3.0;
static const float BANK_HEAT = 0.8;
// from this bank on the flow has nothing left that runs into the rock
static const float BANK_TURN = 0.5;
// regions many plates wide of thicker and thinner crust: the difference of two readings, none over a flat image
static const float REGION_SCALE = 1.0 / 19.0;
static const float REGION = 0.9;
// the open melt: the crust's thinness it opens between, its grain, the threads' length in repeats of the grain and
// the heats of its dark and bright threads
static const float2 MELT_OPEN = float2( 0.28, 0.56 );
static const float MELT_SCALE = 13.0;
static const float MELT_LENGTH = 2.2;
static const float2 MELT_HEAT = float2( 0.5, 1.0 );
static const int MELT_TAPS = 12;
// the melt's bands of heat (its gain at the two ends of the crust field), how dark a smear of crust floats in it,
// and how much of the plates' cracks shows through it
static const float2 MELT_BANDS = float2( 0.62, 1.22 );
static const float MELT_BROAD = 0.4;
static const float MELT_SMEAR = 0.8;
static const float MELT_CRACKS = 0.5;
// without a ramp: how far the crust dims the texture and the thin crust brightens it
static const float CRUST_DARK = 0.42;
static const float CRUST_BRIGHT = 1.25;

// The texture, and where large is 1 the same turned a quarter and 1.7 times as large.
float4 Plates( float2 uv, float large ) {
	const float4 small = textureMap.Sample( textureSampler, uv );
	if ( large <= 0.0 ) {
		return small;
	}
	return lerp( small, textureMap.Sample( textureSampler, float2( uv.y, -uv.x ) * LARGE_PLATES + 0.17 ), large );
}

// The grain averaged along the flow about a point: threads where it flows, the grain itself where it rests.
float Threads( float2 at, float2 along ) {
	float fine = 0.0;
	float wide = 0.0;
	for ( int tap = 0; tap < MELT_TAPS; tap++ ) {
		const float2 spot = at + along * ( ( tap + 0.5 ) / MELT_TAPS - 0.5 );
		fine += flowMap.Sample( flowSampler, spot ).a;
		// every other reading also takes a grain 2.7 times as wide: threads of two widths, not one comb
		if ( ( tap & 1 ) != 0 ) {
			wide += flowMap.Sample( flowSampler, spot * 0.37 + 0.19 ).a;
		}
	}
	const float sum = lerp( fine / MELT_TAPS, wide / ( MELT_TAPS / 2 ), 0.42 );
	// the average of many readings is flat: back to the grain's contrast
	return saturate( ( sum - 0.5 ) * 2.6 + 0.5 );
}

struct VSInput {
	float4 position : POSITION;
	float2 texcoord : TEXCOORD0;
	float4 color : COLOR0;
};

struct VSOutput {
	float4 position : SV_Position;
	float4 texcoord : TEXCOORD0;	// xy through the stage's matrix, zw without its scroll: the fields stay with the surface
	float4 color : COLOR0;
	float shore : TEXCOORD1;		// 1 half way between the lava and the rock of a blend, 0 at both and without a blend
	float3 worldPosition : TEXCOORD2;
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

	output.texcoord.x = dot4( input.texcoord.xy, rpTextureMatrixS );
	output.texcoord.y = dot4( input.texcoord.xy, rpTextureMatrixT );
	output.texcoord.z = dot( input.texcoord.xy, rpTextureMatrixS.xy );
	output.texcoord.w = dot( input.texcoord.xy, rpTextureMatrixT.xy );

	const float4 vertexColor = ( DecodeColor( input.color ) * rpVertexColorModulate ) + rpVertexColorAdd;
	output.color = saturate( vertexColor * rpColor );
	const float weight = saturate( vertexColor.r );
	output.shore = 4.0 * weight * ( 1.0 - weight );
	output.worldPosition = float3( dot4( input.position, rpModelMatrixX ), dot4( input.position, rpModelMatrixY ), dot4( input.position, rpModelMatrixZ ) );
	return output;
}

// 1 at rock that the surface meets, 0 from BANK_REACH on and where nothing may be traced. toward: where the rock
// stands, in the world, the nearer the longer
float Bank( float3 position, float3 normal, out float3 toward ) {
	toward = float3( 0.0, 0.0, 0.0 );
	if ( !RtDrawValid() ) {
		return 0.0;
	}
	const float3 across = normalize( cross( normal, ( abs( normal.z ) < 0.9 ) ? float3( 0.0, 0.0, 1.0 ) : float3( 1.0, 0.0, 0.0 ) ) );
	const float3 along = cross( normal, across );
	const float3 origin = position + normal * BANK_LIFT;
	float nearest = BANK_REACH;
	for ( int i = 0; i < BANK_RAYS; i++ ) {
		const float angle = 6.2831853 * ( i + 0.25 ) / BANK_RAYS;
		float t;
		const float3 direction = across * cos( angle ) + along * sin( angle );
		RtNearestOccluder( RtDrawHeap(), origin, direction, BANK_REACH, 1.0, rtSampler, RT_MASK_SHADOW, t );
		nearest = min( nearest, t );
		toward += direction * ( 1.0 - t / BANK_REACH );
	}
	return 1.0 - nearest / BANK_REACH;
}

float4 PSMain( VSOutput input ) : SV_Target {
	// the side of the surface that is seen: before any branch
	float3 side = cross( ddx( input.worldPosition ), ddy( input.worldPosition ) );
	const float area = length( side );
	const float3 alongX = ddx( input.worldPosition );
	const float3 alongY = ddy( input.worldPosition );
	const float2 stillX = ddx( input.texcoord.zw );
	const float2 stillY = ddy( input.texcoord.zw );
	float3 toward;
	const float bank = ( area > 1e-16 ) ? Bank( input.worldPosition, side / area, toward ) : 0.0;
	const float2 uv = input.texcoord.xy;
	const float2 still = input.texcoord.zw;
	const float4 flow = flowMap.Sample( flowSampler, still * FLOW_SCALE );
	float2 run = ( flow.rg - 0.5 ) * 2.0;
	// the flow does not run into the rock: what of it moves the picture there (a reading moves against its
	// run) is taken away, so it turns along the bank.
	// The rock's direction goes from the world to the texture by the pixel's own steps in both
	const float xx = dot( alongX, alongX );
	const float xy = dot( alongX, alongY );
	const float yy = dot( alongY, alongY );
	const float det = xx * yy - xy * xy;
	if ( bank > 0.0 && det > 1e-20 ) {
		const float2 seen = float2( dot( toward, alongX ), dot( toward, alongY ) );
		const float2 steps = float2( yy * seen.x - xy * seen.y, xx * seen.y - xy * seen.x ) / det;
		const float2 rock = steps.x * stillX + steps.y * stillY;
		const float size = length( rock );
		if ( size > 1e-12 ) {
			const float2 against = rock / size;
			run -= against * min( dot( run, against ), 0.0 ) * smoothstep( 0.0, BANK_TURN, bank );
		}
	}
	const float2 reach = run * rpLava.y;

	// two readings half a cycle apart, each at rest in the middle of its phase and gone at its ends
	const float start = flowMap.Sample( flowSampler, still * NOISE_SCALE ).a;
	const float2 time = rpLava.x + start + float2( 0.0, 0.5 );
	const float2 phase = frac( time );
	const float2 cycle = time - phase;
	// plates of two sizes, in patches: one size over a whole lake shows the texture's period
	const float patch = flowMap.Sample( flowSampler, still * PATCH_SCALE + 0.31 ).a;
	const float large = 1.0 - smoothstep( 0.1, 0.24, patch ) + smoothstep( 0.76, 0.9, patch );
	const float4 first = Plates( uv + reach * ( phase.x - 0.5 ) + cycle.x * LAVA_JUMP, large );
	const float4 second = Plates( uv + reach * ( phase.y - 0.5 ) + cycle.y * LAVA_JUMP + float2( 0.37, 0.61 ), large );
	// a quick change from one reading to the other: half and half, two nets of cracks lie over each other and
	// the plates read as ripples
	const float4 texel = lerp( first, second, smoothstep( 0.3, 0.7, abs( 1.0 - 2.0 * phase.x ) ) );

	// how thin the crust is here and now
	const float one = flowMap.Sample( flowSampler, still * CRUST_SCALE + rpLavaDrift.xy ).b;
	// the drift wraps from 1 to 0: a reading takes whole multiples of it, or its picture jumps at the wrap
	const float two = flowMap.Sample( flowSampler, still * CRUST_SCALE * 1.7 - rpLavaDrift.yx + 0.5 ).b;
	const float pulse = sin( 6.2831853 * ( rpLavaDrift.z + start ) );
	const float region = flowMap.Sample( flowSampler, still * REGION_SCALE + 0.63 ).b - flowMap.Sample( flowSampler, still.yx * REGION_SCALE * 1.37 + 0.11 ).b;
	const float thin = saturate( one + two - 0.5 + PULSE * pulse + REGION * region + SHORE * max( input.shore, bank * bank ) );

	float4 color;
	if ( rpLava.w > 0.5 ) {
		const float level = lerp( THICK_CRUST, THIN_CRUST, thin );
		const float warm = saturate( ( texel.a - level ) / ( 1.0 - level ) );
		// a plate's inside is nearly black, as on a real lake: the low heats fall off faster than the cracks
		float heat = warm * smoothstep( 0.0, PLATE_DARK, warm );
		const float open = smoothstep( MELT_OPEN.x, MELT_OPEN.y, thin );
		if ( open > 0.0 ) {
			const float2 grain = still * MELT_SCALE;
			const float2 carried = run * rpLava.y * MELT_SCALE;
			// a slow flow draws threads as well, only the still points keep the grain
			const float2 along = run * ( MELT_LENGTH / max( length( run ), 0.3 ) );
			const float early = Threads( grain + carried * ( phase.x - 0.5 ) + cycle.x * LAVA_JUMP, along );
			const float late = Threads( grain + carried * ( phase.y - 0.5 ) + cycle.y * LAVA_JUMP + float2( 0.37, 0.61 ), along );
			const float threads = lerp( early, late, smoothstep( 0.3, 0.7, abs( 1.0 - 2.0 * phase.x ) ) );
			// wide bands of hotter and cooler melt drift with the crust field, and smears of crust float in it
			// the bands are of two widths: the wider ones read as the lake's own slow swirls from afar
			const float broad = flowMap.Sample( flowSampler, still * CRUST_SCALE * MELT_BROAD + rpLavaDrift.yx * 2.0 + 0.27 ).b;
			const float band = smoothstep( 0.25, 0.75, lerp( two, broad, 0.6 ) );
			float melt = lerp( MELT_HEAT.x, MELT_HEAT.y, threads ) * lerp( MELT_BANDS.x, MELT_BANDS.y, band );
			melt *= 1.0 - MELT_SMEAR * smoothstep( 0.42, 0.2, patch ) * ( 0.6 + 0.4 * threads );
			// a melt has no plates: little is left of their cracks
			heat = lerp( heat, max( melt, heat * MELT_CRACKS ), open );
		}
		// at the rock itself the melt wells up
		heat = max( heat, BANK_HEAT * smoothstep( 0.55, 0.95, bank ) * ( 0.55 + 0.45 * texel.a ) );
		// the ramp is an 8 bit colour: the boost is light, so in the gamma phase it goes through linear
		const float3 ramp = rampMap.SampleLevel( rampSampler, float2( heat, 0.5 ), 0.0 ).rgb;
		const float gain = 1.0 + rpLava.z * heat * heat * heat;
		color.rgb = GammaPhase() ? LinearToSRGB( SRGBToLinear( ramp ) * gain ) : DecodeColor( ramp ) * gain;
		color.a = 1.0;
	} else {
		color = SceneColor( texel, 0 );
		const float heat = lerp( CRUST_DARK, CRUST_BRIGHT, smoothstep( 0.2, 0.8, thin ) );
		// cooling takes the green and blue first: yellow goes to orange, orange to red
		color.rgb *= heat * float3( 1.0, lerp( 0.72, 1.0, saturate( heat ) ), lerp( 0.5, 1.0, saturate( heat ) ) );
		if ( rpLava.z > 0.0 ) {
			const bool gamma = GammaPhase();
			float3 radiance = gamma ? SRGBToLinear( color.rgb ) : color.rgb;
			const float luminance = saturate( dot( radiance, float3( 0.2126, 0.7152, 0.0722 ) ) );
			radiance *= 1.0 + rpLava.z * luminance * luminance;
			color.rgb = gamma ? LinearToSRGB( radiance ) : radiance;
		}
	}

	color *= input.color;
	clip( color.a - rpAlphaTest.x );
	return SceneOutput( color );
}
