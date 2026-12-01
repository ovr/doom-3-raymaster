// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	TAA, the first pass of the HDR resolve (d3d12_Taa.h): a thread per pixel of the output's rectangle blends this
	frame's jittered samples into the history of the frames before. Rows count up from the bottom as GL's, in every
	texture: the motion and the reprojection need no flip. The input and the output rectangles may differ in size;
	the history keeps the output's of the frame before. Under TAAU the output is the larger: the filter's distances
	count its pixels, and this frame's share follows how near its samples fell to the pixel.
*/

#include "../include/gbuffer.hlsli"
#include "../include/srgb.hlsli"

cbuffer TaaParms : register( b0 ) {
	float4 reprojection[4];	// rows: this frame's clip space without the jitter to the frame before's
	float4 inputRect;		// x, y, width, height of this frame's samples in the scene
	float4 outputRect;		// of the output in its texture
	float4 historyRect;		// of the history's output in its texture
	int4 gammaRect;			// left, top, right, bottom (exclusive): the scene holds the sRGB encoding there
	float2 jitter;			// pixels, +y up: a sample lies at its pixel's centre less it
	float filterScale;		// 1 / the filter's size in pixels
	float currentWeight;	// of this frame against the history
	float historyScale;		// this frame's preExposure / the history's
	float lumaScale;		// exposure / preExposure: the luma the tonemap will see
	uint flags;
	uint sceneSrv;
	uint depthSrv;
	uint motionSrv;			// GB2
	uint albedoSrv;			// GB3
	uint historySrv;
	uint outputUav;
	uint visualizeUav;
	uint stencilSrv;		// the depth's stencil plane, with TAA_RESPONSIVE
	float responsiveWeight;	// of this frame where the stencil has the mask bit
	uint baseSrv;			// with TAA_RESPONSIVE_BASE: the scene before the marked draws, encoded as the scene
	uint3 unused;
};

static const uint TAA_HISTORY = 1u;
static const uint TAA_ENCODED = 2u;
static const uint TAA_GBUFFER = 4u;
static const uint TAA_VISUALIZE = 8u;
static const uint TAA_RESPONSIVE = 16u;				// the stencil holds the responsive mask (d3d12_StateMap.h)
static const uint TAA_VISUALIZE_RESPONSIVE = 32u;	// the visualization shows that mask
static const uint TAA_RESPONSIVE_BASE = 64u;
static const uint TAA_UPSCALE = 128u;				// the output is larger than the input (TAAU)
static const uint RESPONSIVE_BIT = 0x01u;			// D3D12_TAA_RESPONSIVE_STENCIL
// The box's half width in deviations where the mask is set: what a translucent drew moves on its own, unlike the
// motion found for its pixel, so less of the history passes.
static const float RESPONSIVE_SIGMA = 0.5;
// The mask holds as much as the marked draws changed the pixel, by the brighter of before and after: a particle's
// clear texels and a faint haze over the view keep the anti-aliasing.
static const float RESPONSIVE_THRESHOLD = 0.02;
static const float RESPONSIVE_GAIN = 4.0;
static const float RESPONSIVE_DIMMEST = 0.1;		// of what the tonemap sees: a change in the dark counts less

float Luma( float3 c ) {
	return dot( c, float3( 0.2126, 0.7152, 0.0722 ) );
}

// 1 / ( 1 + luma ) of what the tonemap sees (Karis): a bright sample does not paint a hard step across an edge.
float HdrWeight( float3 c ) {
	return 1.0 / ( 1.0 + max( Luma( c ) * lumaScale, 0.0 ) );
}

float3 RgbToYCoCg( float3 c ) {
	return float3( dot( c, float3( 0.25, 0.5, 0.25 ) ), dot( c, float3( 0.5, 0.0, -0.5 ) ), dot( c, float3( -0.25, 0.5, -0.25 ) ) );
}

float3 YCoCgToRgb( float3 c ) {
	const float t = c.x - c.z;
	return float3( t + c.y, c.x + c.z, t - c.y );
}

// A NaN or an infinity would stay in the history for good.
float4 Finite( float4 c ) {
	return select( isfinite( c ), c, float4( 0.0, 0.0, 0.0, 0.0 ) );
}

// A texel of the scene as the decode pass would store it: under TAA that pass is spared.
float4 Decoded( float4 c, int2 pixel ) {
	if ( ( flags & TAA_ENCODED ) != 0 && all( pixel >= gammaRect.xy ) && all( pixel < gammaRect.zw ) ) {
		c = HalfStored( float4( SRGBToLinear( c.rgb ), c.a ) );
	}
	return Finite( c );
}

float4 SceneAt( int2 pixel ) {
	Texture2D<float4> scene = ResourceDescriptorHeap[sceneSrv];
	return Decoded( scene.Load( int3( pixel, 0 ) ), pixel );
}

// Catmull-Rom of the history at position (texels), its taps clamped to the history's rectangle.
float3 HistoryCatmullRom( float2 position ) {
	Texture2D<float4> history = ResourceDescriptorHeap[historySrv];
	const float2 base = floor( position - 0.5 );
	const float2 t = position - 0.5 - base;
	const float2 w0 = t * ( -0.5 + t * ( 1.0 - 0.5 * t ) );
	const float2 w1 = 1.0 + t * t * ( -2.5 + 1.5 * t );
	const float2 w2 = t * ( 0.5 + t * ( 2.0 - 1.5 * t ) );
	const float2 w3 = t * t * ( -0.5 + 0.5 * t );
	const float wx[4] = { w0.x, w1.x, w2.x, w3.x };
	const float wy[4] = { w0.y, w1.y, w2.y, w3.y };
	const int2 first = int2( historyRect.xy );
	const int2 last = first + int2( historyRect.zw ) - 1;
	float3 sum = 0.0;
	[unroll]
	for ( int y = 0; y < 4; y++ ) {
		[unroll]
		for ( int x = 0; x < 4; x++ ) {
			const int2 tap = clamp( int2( base ) + int2( x - 1, y - 1 ), first, last );
			sum += history.Load( int3( tap, 0 ) ).rgb * ( wx[x] * wy[y] );
		}
	}
	return sum;
}

// The nearest RGBA16F value of v, 0 .. HALF_MAX (ties to even): a typed store and f32tof16 may truncate (AMD's),
// and a still flat colour must hold to the bit. fp16's subnormals keep more bits than they can store.
float3 HalfNearest( float3 v ) {
	const uint3 bits = asuint( clamp( v, 0.0, HALF_MAX ) );
	return min( asfloat( ( bits + 0x0FFFu + ( ( bits >> 13 ) & 1u ) ) & ~0x1FFFu ), HALF_MAX );
}

// Per axis, a projection: a step toward the centre scaled by the thinnest axis (a grey scene's chroma, an ulp wide)
// turned ulp noise there into whole levels of luma, and a driver's flake grew over the screen.
float3 ClipToBox( float3 h, float3 low, float3 high ) {
	return clamp( h, low, high );
}

[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID ) {
	if ( any( float2( id.xy ) >= outputRect.zw ) ) {
		return;
	}
	const int2 pixel = int2( outputRect.xy ) + int2( id.xy );
	// the output pixel's centre in pixels of this frame's samples
	const float2 position = inputRect.xy + ( float2( id.xy ) + 0.5 ) * inputRect.zw / outputRect.zw;
	const int2 first = int2( inputRect.xy );
	const int2 last = first + int2( inputRect.zw ) - 1;
	const int2 center = clamp( int2( floor( position ) ), first, last );
	const bool upscale = ( flags & TAA_UPSCALE ) != 0;
	const float2 outputPerInput = outputRect.zw / inputRect.zw;

	Texture2D<float> depthMap = ResourceDescriptorHeap[depthSrv];
	float3 filtered = 0.0;
	float weights = 0.0;
	float coverage = 0.0;		// the filter's sum over the samples, without the luma weights
	float3 m1 = 0.0;
	float3 m2 = 0.0;
	float3 low = HALF_MAX;
	float3 high = -HALF_MAX;
	float alpha = 0.0;
	float3 centerColor = 0.0;
	float nearest = 2.0;
	int2 nearestPixel = center;
	[unroll]
	for ( int y = -1; y <= 1; y++ ) {
		[unroll]
		for ( int x = -1; x <= 1; x++ ) {
			const int2 tap = clamp( center + int2( x, y ), first, last );
			const float4 c = SceneAt( tap );
			alpha = ( x == 0 && y == 0 ) ? c.a : alpha;
			centerColor = ( x == 0 && y == 0 ) ? c.rgb : centerColor;
			// Blackman-Harris, its Gaussian fit, at the sample's distance from the output pixel's centre in output pixels
			const float2 offset = float2( tap ) + 0.5 - jitter - position;
			const float2 d = ( upscale ? offset * outputPerInput : offset ) * filterScale;
			const float bh = exp( -2.29 * dot( d, d ) );
			const float w = bh * HdrWeight( c.rgb );
			coverage += bh;
			filtered += c.rgb * w;
			weights += w;
			const float3 ycocg = RgbToYCoCg( c.rgb );
			m1 += ycocg;
			m2 += ycocg * ycocg;
			low = min( low, ycocg );
			high = max( high, ycocg );
			const float depth = depthMap.Load( int3( tap, 0 ) );
			if ( depth < nearest ) {
				nearest = depth;
				nearestPixel = tap;
			}
		}
	}
	const float3 current = filtered / max( weights, 1e-20 );
	const float3 currentYCoCg = RgbToYCoCg( current );
	float responsive = 0.0;		// how much of the mask holds
	if ( ( flags & TAA_RESPONSIVE ) != 0 ) {
		Texture2D<uint2> stencilMap = ResourceDescriptorHeap[stencilSrv];
		if ( ( stencilMap.Load( int3( center, 0 ) ).g & RESPONSIVE_BIT ) != 0 ) {
			responsive = 1.0;
			if ( ( flags & TAA_RESPONSIVE_BASE ) != 0 ) {
				Texture2D<float4> baseMap = ResourceDescriptorHeap[baseSrv];
				const float3 before = Decoded( baseMap.Load( int3( center, 0 ) ), center ).rgb;
				const float3 change = abs( centerColor - before );
				const float3 peak = max( centerColor, before );
				const float relative = max( change.r, max( change.g, change.b ) )
					/ max( max( peak.r, max( peak.g, peak.b ) ), RESPONSIVE_DIMMEST / max( lumaScale, 1e-6 ) );
				responsive = saturate( ( relative - RESPONSIVE_THRESHOLD ) * RESPONSIVE_GAIN );
			}
		}
	}
	const float3 mean = m1 / 9.0;
	const float3 sigma = sqrt( max( m2 / 9.0 - mean * mean, 0.0 ) ) * ( responsive > 0.0 ? lerp( 1.0, RESPONSIVE_SIGMA, responsive ) : 1.0 );
	const float3 sigmaLow = max( low, mean - sigma );
	const float3 sigmaHigh = min( high, mean + sigma );

	// where the output pixel was: by the G-buffer's motion at the nearest depth, else by the camera
	const float2 ndc = ( position - inputRect.xy ) / inputRect.zw * 2.0 - 1.0;
	bool byMotion = false;
	float2 motion = 0.0;
	if ( ( flags & TAA_GBUFFER ) != 0 && nearest < 1.0 ) {
		Texture2D<float4> albedoMap = ResourceDescriptorHeap[albedoSrv];
		if ( GBufferDrawn( albedoMap.Load( int3( nearestPixel, 0 ) ).a ) ) {
			Texture2D<float2> motionMap = ResourceDescriptorHeap[motionSrv];
			motion = motionMap.Load( int3( nearestPixel, 0 ) );
			byMotion = true;
		}
	}
	float2 prevNdc = ndc;
	bool inFront = true;
	if ( byMotion ) {
		prevNdc = ndc - motion * 2.0 / inputRect.zw;
	} else {
		// depth 1 is a direction: the far plane is at infinity
		const float4 clip = float4( ndc, min( nearest, 1.0 ) * 2.0 - 1.0, 1.0 );
		const float4 prevClip = float4( dot( reprojection[0], clip ), dot( reprojection[1], clip ), dot( reprojection[2], clip ), dot( reprojection[3], clip ) );
		inFront = prevClip.w > 0.0;
		prevNdc = inFront ? prevClip.xy / prevClip.w : ndc;
	}

	bool valid = ( flags & TAA_HISTORY ) != 0 && inFront && all( abs( prevNdc ) <= 1.0 );
	bool clipped = false;
	float3 history = 0.0;
	if ( valid ) {
		const bool still = all( prevNdc == ndc ) && all( historyRect == outputRect );
		if ( still ) {
			Texture2D<float4> historyMap = ResourceDescriptorHeap[historySrv];
			history = historyMap.Load( int3( pixel, 0 ) ).rgb;
		} else {
			history = HistoryCatmullRom( historyRect.xy + ( prevNdc * 0.5 + 0.5 ) * historyRect.zw );
		}
		history = Finite( float4( history * historyScale, 0.0 ) ).rgb;
		const float3 historyYCoCg = RgbToYCoCg( history );
		// the box holds this frame's own value: a thin line is not clipped toward its dark neighbours. Under TAAU a still
		// pixel's is the 3x3's min and max as far as the mask does not hold: the drawn pixels' sigma is narrower than the
		// detail of the output's size, and clipped it every frame (stepped diagonals, rods broken into dots)
		const bool wide = upscale && still;
		const float3 boxLow = min( wide ? lerp( low, sigmaLow, responsive ) : sigmaLow, currentYCoCg );
		const float3 boxHigh = max( wide ? lerp( high, sigmaHigh, responsive ) : sigmaHigh, currentYCoCg );
		const float3 inside = ClipToBox( historyYCoCg, boxLow, boxHigh );
		clipped = any( inside != historyYCoCg );
		history = clipped ? YCoCgToRgb( inside ) : history;
	}

	float3 result = current;
	if ( valid ) {
		float weight = responsive > 0.0 ? lerp( currentWeight, max( currentWeight, responsiveWeight ), responsive ) : currentWeight;
		if ( upscale ) {
			// by the coverage over its mean for samples of random place, so the history converges to the filtered image;
			// where that mean is below a sample's at the centre (1), by the coverage alone: no frame counts more than
			// without the upscale, so an edge flickers no more
			const float meanCoverage = 3.14159265 / ( 2.29 * filterScale * filterScale * outputPerInput.x * outputPerInput.y );
			weight *= coverage / max( meanCoverage, 1.0 );
		}
		const float wc = weight * HdrWeight( current );
		const float wh = ( 1.0 - weight ) * HdrWeight( history );
		result = ( current * wc + history * wh ) / ( wc + wh );
	}
	result = HalfNearest( result );
	RWTexture2D<float4> output = ResourceDescriptorHeap[outputUav];
	output[pixel] = float4( result, alpha );
	if ( ( flags & TAA_VISUALIZE ) != 0 ) {
		RWTexture2D<float4> visualize = ResourceDescriptorHeap[visualizeUav];
		float3 tint = !valid ? float3( 1.0, 0.15, 0.15 ) : ( clipped ? float3( 0.25, 0.45, 1.0 ) : float3( 1.0, 1.0, 1.0 ) );
		if ( ( flags & TAA_VISUALIZE_RESPONSIVE ) != 0 ) {
			tint = lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.2, 1.0, 0.2 ), responsive );
		}
		visualize[pixel] = float4( Luma( result ) * tint, alpha );
	}
}
