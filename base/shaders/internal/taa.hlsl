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
	uint weightSrv;			// with TAA_WEIGHT_HISTORY: the history's accumulated weight and its lock's age (RG16F)
	uint weightUav;			// with TAA_WEIGHT_STORE: this frame's
	float lockFrames;		// TAAU: frames a thin feature's history holds after its box last held it
};

static const uint TAA_HISTORY = 1u;
static const uint TAA_ENCODED = 2u;
static const uint TAA_GBUFFER = 4u;
static const uint TAA_VISUALIZE = 8u;
static const uint TAA_RESPONSIVE = 16u;				// the stencil holds the responsive mask (d3d12_StateMap.h)
static const uint TAA_VISUALIZE_RESPONSIVE = 32u;	// the visualization shows that mask
static const uint TAA_RESPONSIVE_BASE = 64u;
static const uint TAA_WEIGHT = 256u;				// blend by the history's accumulated weight (d3d12_Taa.h)
static const uint TAA_WEIGHT_HISTORY = 512u;		// weightSrv holds the history's weight
static const uint TAA_WEIGHT_STORE = 1024u;
static const uint RESPONSIVE_BIT = 0x01u;			// D3D12_TAA_RESPONSIVE_STENCIL
// internal_taa_upscale (UPSCALE=1) is TAAU, the output larger than the input; internal_taa is native, without TAAU's
// code: its registers slowed the native pass by 8-10 % at 4K.
#if defined( UPSCALE )
static const bool UPSCALED = true;
#else
static const bool UPSCALED = false;
#endif
// How far the clamp moved the history, against the box's size and at least half its brightest luma: a box of samples
// that agree is no measure, and the mixed pixel next to an edge would lose its weight every frame.
static const float WEIGHT_BOX_FLOOR = 0.5;
// A lock: a still thin feature's history keeps whole while frames miss it, lockFrames after its box last held it
// (moved at most LOCK_HELD_BY_BOX); LOCK_EXPIRED is no lock. A run of up to LOCK_RUN pixels outside the box is thin,
// its ends inside within LOCK_ENDS of its own distance outside.
static const float LOCK_HELD_BY_BOX = 0.25;
static const float LOCK_EXPIRED = 255.0;
static const int LOCK_RUN = 3;
static const float LOCK_ENDS = 0.25;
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

// Per axis, a projection: a step toward the centre scaled by the thinnest axis (a grey scene's chroma, an ulp wide)
// turned ulp noise there into whole levels of luma, and a driver's flake grew over the screen.
float3 ClipToBox( float3 h, float3 low, float3 high ) {
	return clamp( h, low, high );
}

float Max3( float3 v ) {
	return max( v.x, max( v.y, v.z ) );
}

// How much the still history at pixel + offset agrees with this frame's box, against LOCK_ENDS of the centre's distance
// outside it (1 inside); the view's edge agrees, so a strip along it is thin too.
float InsideBox( int2 pixel, int2 offset, float3 low, float3 high, float distance ) {
	const int2 tap = pixel + offset;
	if ( any( tap < int2( outputRect.xy ) ) || any( tap >= int2( outputRect.xy + outputRect.zw ) ) ) {
		return 1.0;
	}
	Texture2D<float4> historyMap = ResourceDescriptorHeap[historySrv];
	const float3 c = RgbToYCoCg( Finite( float4( historyMap.Load( int3( tap, 0 ) ).rgb * historyScale, 0.0 ) ).rgb );
	return 1.0 - saturate( Max3( max( max( low - c, c - high ), 0.0 ) ) / max( LOCK_ENDS * distance, 1e-20 ) );
}

// How thin the still history about pixel is outside the box: along some axis a run of at most LOCK_RUN pixels outside,
// two pixels inside at both ends. Samples a drawn pixel apart may miss such a strip, speck or rod; a lit region that
// changed (a dying flash) is wider or has its ends outside too, and ridges every other pixel have no two inside.
float ThinFeature( int2 pixel, float3 low, float3 high, float distance ) {
	static const int2 AXES[4] = { int2( 1, 0 ), int2( 0, 1 ), int2( 1, 1 ), int2( 1, -1 ) };
	float thin = 0.0;
	[unroll]
	for ( int a = 0; a < 4; a++ ) {
		float back[LOCK_RUN + 1];
		float ahead[LOCK_RUN + 1];
		[unroll]
		for ( int j = 0; j <= LOCK_RUN; j++ ) {
			back[j] = InsideBox( pixel, -( j + 1 ) * AXES[a], low, high, distance );
			ahead[j] = InsideBox( pixel, ( j + 1 ) * AXES[a], low, high, distance );
		}
		float before[LOCK_RUN];		// the most inside, two pixels in a row, within 1..k pixels back
		float after[LOCK_RUN];
		float b = 0.0;
		float f = 0.0;
		[unroll]
		for ( int k = 1; k <= LOCK_RUN; k++ ) {
			b = max( b, min( back[k - 1], back[k] ) );
			f = max( f, min( ahead[k - 1], ahead[k] ) );
			before[k - 1] = b;
			after[k - 1] = f;
		}
		[unroll]
		for ( int k = 1; k <= LOCK_RUN; k++ ) {
			thin = max( thin, min( before[k - 1], after[LOCK_RUN - k] ) );
		}
	}
	return thin;
}

// The history's weight at position (texels), bilinear inside its rectangle.
float HistoryWeight( float2 position ) {
	Texture2D<float2> weightMap = ResourceDescriptorHeap[weightSrv];
	const float2 base = floor( position - 0.5 );
	const float2 t = position - 0.5 - base;
	const int2 first = int2( historyRect.xy );
	const int2 last = first + int2( historyRect.zw ) - 1;
	const float w00 = weightMap.Load( int3( clamp( int2( base ), first, last ), 0 ) ).x;
	const float w10 = weightMap.Load( int3( clamp( int2( base ) + int2( 1, 0 ), first, last ), 0 ) ).x;
	const float w01 = weightMap.Load( int3( clamp( int2( base ) + int2( 0, 1 ), first, last ), 0 ) ).x;
	const float w11 = weightMap.Load( int3( clamp( int2( base ) + int2( 1, 1 ), first, last ), 0 ) ).x;
	return lerp( lerp( w00, w10, t.x ), lerp( w01, w11, t.x ), t.y );
}

// Whether the responsive mask is set in the 3x3 of drawn pixels about center: a translucent that moves on its own drew
// there, and what it leaves is no feature to hold.
bool MarkedNear( int2 center ) {
	if ( ( flags & TAA_RESPONSIVE ) == 0 ) {
		return false;
	}
	Texture2D<uint2> stencilMap = ResourceDescriptorHeap[stencilSrv];
	const int2 first = int2( inputRect.xy );
	const int2 last = first + int2( inputRect.zw ) - 1;
	uint bits = 0u;
	[unroll]
	for ( int y = -1; y <= 1; y++ ) {
		[unroll]
		for ( int x = -1; x <= 1; x++ ) {
			bits |= stencilMap.Load( int3( clamp( center + int2( x, y ), first, last ), 0 ) ).g;
		}
	}
	return ( bits & RESPONSIVE_BIT ) != 0;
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
	const bool upscale = UPSCALED;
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
			// under TAAU a tap clamped into the rectangle repeats a sample: it would count twice in the coverage, and
			// the last drawn row would weigh double
			const float bh = ( upscale && any( tap != center + int2( x, y ) ) ) ? 0.0 : exp( -2.29 * dot( d, d ) );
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
	const bool weighted = ( flags & TAA_WEIGHT ) != 0;
	bool clipped = false;
	float3 history = 0.0;
	float accumulated = 0.0;	// the history's weight, in frames whose samples cover the pixel whole
	float age = LOCK_EXPIRED;	// frames since the box last held the history
	float authority = 1.0;		// how much of the clamp the history takes: less where a lock holds a thin feature
	float shrink = 0.0;			// how much of its weight the history loses
	if ( valid ) {
		const bool still = all( prevNdc == ndc ) && all( historyRect == outputRect );
		const float2 historyPosition = historyRect.xy + ( prevNdc * 0.5 + 0.5 ) * historyRect.zw;
		if ( still ) {
			Texture2D<float4> historyMap = ResourceDescriptorHeap[historySrv];
			history = historyMap.Load( int3( pixel, 0 ) ).rgb;
		} else {
			history = HistoryCatmullRom( historyPosition );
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
		if ( weighted ) {
			if ( ( flags & TAA_WEIGHT_HISTORY ) == 0 ) {
				accumulated = HALF_MAX;		// a history written without its weight blends as converged
			} else if ( still ) {
				Texture2D<float2> weightMap = ResourceDescriptorHeap[weightSrv];
				const float2 stored = weightMap.Load( int3( pixel, 0 ) );
				accumulated = stored.x;
				age = stored.y;
			} else {
				accumulated = HistoryWeight( historyPosition );
			}
			const float distance = Max3( abs( inside - historyYCoCg ) );
			const float moved = saturate( distance / max( Max3( boxHigh - boxLow ), WEIGHT_BOX_FLOOR * max( boxHigh.x, 0.0 ) + 1e-6 ) );
			if ( upscale && still ) {
				age = MarkedNear( center ) ? LOCK_EXPIRED : ( ( moved <= LOCK_HELD_BY_BOX ) ? 0.0 : min( age + 1.0, LOCK_EXPIRED ) );
				if ( moved > LOCK_HELD_BY_BOX && age <= lockFrames ) {
					authority = 1.0 - ThinFeature( pixel, boxLow, boxHigh, distance ) * ( 1.0 - responsive );
				}
			} else {
				age = LOCK_EXPIRED;
			}
			// where the history moved, a clamp says the scene changed under it: the weight goes as far as the clamp moved
			// it. A still pixel keeps its weight: its clamp clips aliasing that later samples cover (its shrink flickered
			// edges and mirror ridges), and the box itself takes a change of the light
			shrink = still ? 0.0 : moved;
		}
		history = clipped ? YCoCgToRgb( ( authority < 1.0 ) ? lerp( historyYCoCg, inside, authority ) : inside ) : history;
	}

	float3 result = current;
	// without a history this frame stands alone and starts the weight
	float frameWeight = 1.0;
	if ( upscale ) {
		// by the coverage over its mean for samples of random place, so the history converges to the filtered image;
		// where that mean is below a sample's at the centre (1), by the coverage alone: no frame counts more than
		// without the upscale, so an edge flickers no more
		const float meanCoverage = 3.14159265 / ( 2.29 * filterScale * filterScale * outputPerInput.x * outputPerInput.y );
		frameWeight = coverage / max( meanCoverage, 1.0 );
	}
	float nextAccumulated = frameWeight;
	if ( valid ) {
		float weight = responsive > 0.0 ? lerp( currentWeight, max( currentWeight, responsiveWeight ), responsive ) : currentWeight;
		if ( weighted ) {
			// this frame's share of the weights so far, the history's held to (1 - weight) / weight: a pixel every frame
			// covers whole blends at weight once converged
			const float limit = ( 1.0 - weight ) / weight;
			const float held = min( accumulated, limit ) * ( 1.0 - shrink );
			nextAccumulated = min( held + frameWeight, limit );
			weight = frameWeight / max( held + frameWeight, 1e-20 );
		} else if ( upscale ) {
			weight *= frameWeight;
		}
		const float wc = weight * HdrWeight( current );
		const float wh = ( 1.0 - weight ) * HdrWeight( history );
		result = ( current * wc + history * wh ) / ( wc + wh );
	}
	result = HalfNearest( result );
	RWTexture2D<float4> output = ResourceDescriptorHeap[outputUav];
	output[pixel] = float4( result, alpha );
	if ( ( flags & TAA_WEIGHT_STORE ) != 0 ) {
		RWTexture2D<float2> weightOutput = ResourceDescriptorHeap[weightUav];
		weightOutput[pixel] = HalfNearest( float3( nextAccumulated, age, 0.0 ) ).xy;
	}
	if ( ( flags & TAA_VISUALIZE ) != 0 ) {
		RWTexture2D<float4> visualize = ResourceDescriptorHeap[visualizeUav];
		// cyan where a lock held a thin feature against the clip
		float3 tint = !valid ? float3( 1.0, 0.15, 0.15 ) : ( ( authority < 1.0 ) ? float3( 0.2, 1.0, 1.0 )
			: ( clipped ? float3( 0.25, 0.45, 1.0 ) : float3( 1.0, 1.0, 1.0 ) ) );
		if ( ( flags & TAA_VISUALIZE_RESPONSIVE ) != 0 ) {
			tint = lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.2, 1.0, 0.2 ), responsive );
		}
		visualize[pixel] = float4( Luma( result ) * tint, alpha );
	}
}
