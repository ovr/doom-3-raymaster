// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Ops.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <numbers>

namespace texgen {

namespace {

using Complex = std::complex<double>;

// in place, a power of two long
void Fft( Complex * data, int n, int stride, bool inverse ) {
	for ( int i = 1, j = 0; i < n; i++ ) {
		int bit = n >> 1;
		for ( ; j & bit; bit >>= 1 ) {
			j ^= bit;
		}
		j ^= bit;
		if ( i < j ) {
			std::swap( data[static_cast<size_t>( i ) * stride], data[static_cast<size_t>( j ) * stride] );
		}
	}
	for ( int length = 2; length <= n; length <<= 1 ) {
		const double angle = 2.0 * std::numbers::pi / length * ( inverse ? 1.0 : -1.0 );
		const Complex step( std::cos( angle ), std::sin( angle ) );
		for ( int i = 0; i < n; i += length ) {
			Complex w( 1.0, 0.0 );
			for ( int k = 0; k < length / 2; k++ ) {
				Complex & a = data[static_cast<size_t>( i + k ) * stride];
				Complex & b = data[static_cast<size_t>( i + k + length / 2 ) * stride];
				const Complex t = b * w;
				b = a - t;
				a += t;
				w *= step;
			}
		}
	}
	if ( inverse ) {
		for ( int i = 0; i < n; i++ ) {
			data[static_cast<size_t>( i ) * stride] /= n;
		}
	}
}

void Fft2D( std::vector<Complex> & data, int width, int height, bool inverse ) {
	for ( int y = 0; y < height; y++ ) {
		Fft( data.data() + static_cast<size_t>( y ) * width, width, 1, inverse );
	}
	for ( int x = 0; x < width; x++ ) {
		Fft( data.data() + x, height, width, inverse );
	}
}

// the slopes dz/dx and dz/dy (y up) of a normal map's pixel
void Slopes( const float * n, float & sx, float & sy ) {
	const float x = n[0] * 2.0f - 1.0f;
	const float y = n[1] * 2.0f - 1.0f;
	const float z = std::max( n[2] * 2.0f - 1.0f, 0.05f );
	sx = -x / z;
	sy = -y / z;
}

void StoreNormal( float * out, float x, float y, float z ) {
	const float length = std::sqrt( x * x + y * y + z * z );
	if ( length < 1e-8f ) {
		x = 0.0f;
		y = 0.0f;
		z = 1.0f;
	} else {
		x /= length;
		y /= length;
		z /= length;
	}
	out[0] = x * 0.5f + 0.5f;
	out[1] = y * 0.5f + 0.5f;
	out[2] = z * 0.5f + 0.5f;
}

// the periodic height of periodic slopes; gx along +x, gy along rows (down)
[[nodiscard]] std::vector<double> Integrate( const std::vector<double> & gx, const std::vector<double> & gy, int width, int height ) {
	const size_t count = static_cast<size_t>( width ) * height;
	std::vector<Complex> fx( count );
	std::vector<Complex> fy( count );
	for ( size_t i = 0; i < count; i++ ) {
		fx[i] = gx[i];
		fy[i] = gy[i];
	}
	Fft2D( fx, width, height, false );
	Fft2D( fy, width, height, false );
	std::vector<Complex> z( count );
	for ( int v = 0; v < height; v++ ) {
		// the transform of a central difference, so that the heights of NormalFromHeight come back
		const double wy = std::sin( 2.0 * std::numbers::pi * v / height );
		for ( int u = 0; u < width; u++ ) {
			const double wx = std::sin( 2.0 * std::numbers::pi * u / width );
			const double denom = wx * wx + wy * wy;
			const size_t i = static_cast<size_t>( v ) * width + u;
			z[i] = ( denom < 1e-12 ) ? Complex( 0.0, 0.0 ) : ( Complex( 0.0, -wx ) * fx[i] + Complex( 0.0, -wy ) * fy[i] ) / denom;
		}
	}
	Fft2D( z, width, height, true );
	std::vector<double> out( count );
	for ( size_t i = 0; i < count; i++ ) {
		out[i] = z[i].real();
	}
	return out;
}

} // namespace

float SrgbToLinear( float c ) {
	return ( c <= 0.04045f ) ? c / 12.92f : std::pow( ( c + 0.055f ) / 1.055f, 2.4f );
}

float LinearToSrgb( float c ) {
	return ( c <= 0.0031308f ) ? c * 12.92f : 1.055f * std::pow( c, 1.0f / 2.4f ) - 0.055f;
}

void Renormalize( Image & normal ) {
	const size_t count = static_cast<size_t>( normal.width ) * normal.height;
	for ( size_t i = 0; i < count; i++ ) {
		float * n = normal.pixels.data() + i * normal.channels;
		StoreNormal( n, n[0] * 2.0f - 1.0f, n[1] * 2.0f - 1.0f, std::max( n[2] * 2.0f - 1.0f, 0.0f ) );
	}
}

void RestoreZ( Image & normal ) {
	const size_t count = static_cast<size_t>( normal.width ) * normal.height;
	for ( size_t i = 0; i < count; i++ ) {
		float * n = normal.pixels.data() + i * normal.channels;
		const float x = n[0] * 2.0f - 1.0f;
		const float y = n[1] * 2.0f - 1.0f;
		n[2] = 0.5f + 0.5f * std::sqrt( std::max( 1.0f - x * x - y * y, 0.0f ) );
	}
}

Image HeightFromNormal( const Image & normal, Edge edge ) {
	// a power of two for the transform; twice the size, mirrored, where the picture does not repeat
	const bool mirror = edge != Edge::WRAP;
	const int width = static_cast<int>( std::bit_ceil( static_cast<unsigned>( normal.width ) ) );
	const int height = static_cast<int>( std::bit_ceil( static_cast<unsigned>( normal.height ) ) );
	const Image source = Resize( normal, width, height, edge );
	const int fullWidth = mirror ? width * 2 : width;
	const int fullHeight = mirror ? height * 2 : height;
	const size_t count = static_cast<size_t>( fullWidth ) * fullHeight;
	std::vector<double> gx( count );
	std::vector<double> gy( count );
	for ( int y = 0; y < fullHeight; y++ ) {
		const bool flipY = y >= height;
		const int sy = flipY ? fullHeight - 1 - y : y;
		for ( int x = 0; x < fullWidth; x++ ) {
			const bool flipX = x >= width;
			const int sx = flipX ? fullWidth - 1 - x : x;
			float slopeX = 0.0f;
			float slopeY = 0.0f;
			Slopes( source.At( sx, sy ), slopeX, slopeY );
			const size_t i = static_cast<size_t>( y ) * fullWidth + x;
			// a mirrored half runs the other way; rows go down while +y is up
			gx[i] = flipX ? -slopeX : slopeX;
			gy[i] = flipY ? slopeY : -slopeY;
		}
	}
	const std::vector<double> z = Integrate( gx, gy, fullWidth, fullHeight );
	Image big( width, height, 1 );
	double low = z[0];
	double high = z[0];
	for ( int y = 0; y < height; y++ ) {
		for ( int x = 0; x < width; x++ ) {
			const double v = z[static_cast<size_t>( y ) * fullWidth + x];
			low = std::min( low, v );
			high = std::max( high, v );
		}
	}
	const double range = ( high - low > 1e-9 ) ? high - low : 1.0;
	for ( int y = 0; y < height; y++ ) {
		for ( int x = 0; x < width; x++ ) {
			big.At( x, y )[0] = static_cast<float>( ( z[static_cast<size_t>( y ) * fullWidth + x] - low ) / range );
		}
	}
	return Resize( big, normal.width, normal.height, edge );
}

Image NormalFromHeight( const Image & height, float strength, Edge edge ) {
	Image out( height.width, height.height, 3 );
	for ( int y = 0; y < height.height; y++ ) {
		const int up = EdgeIndex( y - 1, height.height, edge );
		const int down = EdgeIndex( y + 1, height.height, edge );
		for ( int x = 0; x < height.width; x++ ) {
			const int left = EdgeIndex( x - 1, height.width, edge );
			const int right = EdgeIndex( x + 1, height.width, edge );
			const float dx = ( height.At( right, y )[0] - height.At( left, y )[0] ) * 0.5f * strength;
			const float dy = ( height.At( x, up )[0] - height.At( x, down )[0] ) * 0.5f * strength;
			StoreNormal( out.At( x, y ), -dx, -dy, 1.0f );
		}
	}
	return out;
}

Image OcclusionFromHeight( const Image & height, float strength, int radius, int directions, Edge edge ) {
	Image out( height.width, height.height, 1 );
	std::vector<float> dirX( directions );
	std::vector<float> dirY( directions );
	for ( int d = 0; d < directions; d++ ) {
		const float angle = 2.0f * std::numbers::pi_v<float> * ( static_cast<float>( d ) + 0.5f ) / static_cast<float>( directions );
		dirX[d] = std::cos( angle );
		dirY[d] = std::sin( angle );
	}
	for ( int y = 0; y < height.height; y++ ) {
		for ( int x = 0; x < height.width; x++ ) {
			const float here = height.At( x, y )[0];
			float open = 0.0f;
			for ( int d = 0; d < directions; d++ ) {
				// the steepest rise along the direction is its horizon
				float horizon = 0.0f;
				for ( int step = 1; step <= radius; step++ ) {
					const int sx = EdgeIndex( x + static_cast<int>( std::lround( dirX[d] * static_cast<float>( step ) ) ), height.width, edge );
					const int sy = EdgeIndex( y + static_cast<int>( std::lround( dirY[d] * static_cast<float>( step ) ) ), height.height, edge );
					const float rise = ( height.At( sx, sy )[0] - here ) * strength / static_cast<float>( step );
					horizon = std::max( horizon, rise );
				}
				// the cosine-weighted part of the half circle above the horizon: 1 - sin^2
				open += 1.0f / ( 1.0f + horizon * horizon );
			}
			out.At( x, y )[0] = open / static_cast<float>( directions );
		}
	}
	return out;
}

Image CombineNormals( const Image & base, const Image & detail, float amount ) {
	const Image fitted = Resize( detail, base.width, base.height, Edge::WRAP );
	Image out( base.width, base.height, 3 );
	const size_t count = static_cast<size_t>( base.width ) * base.height;
	for ( size_t i = 0; i < count; i++ ) {
		const float * b = base.pixels.data() + i * base.channels;
		const float * d = fitted.pixels.data() + i * fitted.channels;
		// t = base + (0,0,1), u = detail * (-1,-1,1): r = t * dot(t,u) / t.z - u
		const float tx = b[0] * 2.0f - 1.0f;
		const float ty = b[1] * 2.0f - 1.0f;
		const float tz = std::max( b[2] * 2.0f - 1.0f, 0.0f ) + 1.0f;
		const float ux = -( d[0] * 2.0f - 1.0f ) * amount;
		const float uy = -( d[1] * 2.0f - 1.0f ) * amount;
		const float uz = std::max( d[2] * 2.0f - 1.0f, 0.0f );
		const float dot = tx * ux + ty * uy + tz * uz;
		StoreNormal( out.pixels.data() + i * 3, tx * dot / tz - ux, ty * dot / tz - uy, tz * dot / tz - uz );
	}
	return out;
}

Image RoughnessFromSpecular( const Image & specular, float gloss ) {
	Image out( specular.width, specular.height, 1 );
	const size_t count = out.pixels.size();
	const bool colour = specular.channels >= 3;
	for ( size_t i = 0; i < count; i++ ) {
		const float * s = specular.pixels.data() + i * specular.channels;
		const float r = SrgbToLinear( s[0] );
		const float g = colour ? SrgbToLinear( s[1] ) : r;
		const float b = colour ? SrgbToLinear( s[2] ) : r;
		const float luminance = 0.2126f * r + 0.7152f * g + 0.0722f * b;
		out.pixels[i] = 1.0f - std::clamp( std::sqrt( luminance ) * gloss, 0.0f, 1.0f );
	}
	return out;
}

Image MetalnessFromSpecular( const Image & diffuse, const Image & specular ) {
	const Image fitted = Resize( specular, diffuse.width, diffuse.height, Edge::WRAP );
	Image out( diffuse.width, diffuse.height, 1 );
	const size_t count = out.pixels.size();
	for ( size_t i = 0; i < count; i++ ) {
		const float * d = diffuse.pixels.data() + i * diffuse.channels;
		const float * s = fitted.pixels.data() + i * fitted.channels;
		const bool specularColour = fitted.channels >= 3;
		const bool diffuseColour = diffuse.channels >= 3;
		const float f0 = std::max( { SrgbToLinear( s[0] ), SrgbToLinear( specularColour ? s[1] : s[0] ), SrgbToLinear( specularColour ? s[2] : s[0] ) } );
		const float albedo = std::max( { SrgbToLinear( d[0] ), SrgbToLinear( diffuseColour ? d[1] : d[0] ), SrgbToLinear( diffuseColour ? d[2] : d[0] ) } );
		// a dielectric reflects about 0.04; a metal's diffuse is next to nothing beside what it reflects
		const float bright = std::clamp( ( f0 - 0.08f ) / 0.3f, 0.0f, 1.0f );
		const float share = f0 / ( f0 + albedo + 1e-4f );
		out.pixels[i] = bright * std::clamp( ( share - 0.4f ) / 0.3f, 0.0f, 1.0f );
	}
	return out;
}

} // namespace texgen
