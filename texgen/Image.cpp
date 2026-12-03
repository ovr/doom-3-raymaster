// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Image.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <numbers>

namespace texgen {

namespace {

struct FileCloser {
	void operator()( FILE * file ) const { fclose( file ); }
};
using File = std::unique_ptr<FILE, FileCloser>;

// the paths are UTF-8, which the CRT's narrow calls would read in the ANSI code page
[[nodiscard]] std::filesystem::path WidePath( const std::string & utf8 ) {
	return std::filesystem::path( std::u8string( utf8.begin(), utf8.end() ) );
}

[[nodiscard]] File OpenFile( const std::string & path, const wchar_t * mode ) {
	FILE * file = nullptr;
	if ( _wfopen_s( &file, WidePath( path ).c_str(), mode ) != 0 ) {
		return nullptr;
	}
	return File( file );
}

[[nodiscard]] bool ReadWhole( const std::string & path, std::vector<uint8_t> & data ) {
	File file = OpenFile( path, L"rb" );
	if ( !file ) {
		return false;
	}
	_fseeki64( file.get(), 0, SEEK_END );
	const int64_t size = _ftelli64( file.get() );
	_fseeki64( file.get(), 0, SEEK_SET );
	if ( size < 0 ) {
		return false;
	}
	data.resize( static_cast<size_t>( size ) );
	return fread( data.data(), 1, data.size(), file.get() ) == data.size();
}

constexpr int TGA_HEADER = 18;

[[nodiscard]] float Lanczos3( float x ) {
	x = std::abs( x );
	if ( x < 1e-6f ) {
		return 1.0f;
	}
	if ( x >= 3.0f ) {
		return 0.0f;
	}
	const float px = std::numbers::pi_v<float> * x;
	return 3.0f * std::sin( px ) * std::sin( px / 3.0f ) / ( px * px );
}

// one axis: the taps and weights of every output position
struct Taps {
	int count = 0; // per output position
	std::vector<int> index;
	std::vector<float> weight;
};

[[nodiscard]] Taps MakeTaps( int from, int to, Edge edge ) {
	const float scale = static_cast<float>( from ) / static_cast<float>( to );
	const float support = 3.0f * std::max( 1.0f, scale );
	Taps taps;
	taps.count = static_cast<int>( std::ceil( support ) ) * 2 + 1;
	taps.index.resize( static_cast<size_t>( to ) * taps.count );
	taps.weight.resize( static_cast<size_t>( to ) * taps.count );
	const float widen = 1.0f / std::max( 1.0f, scale );
	for ( int i = 0; i < to; i++ ) {
		const float center = ( static_cast<float>( i ) + 0.5f ) * scale - 0.5f;
		const int first = static_cast<int>( std::floor( center ) ) - taps.count / 2;
		float sum = 0.0f;
		for ( int t = 0; t < taps.count; t++ ) {
			const int source = first + t;
			const float w = Lanczos3( ( static_cast<float>( source ) - center ) * widen );
			taps.index[static_cast<size_t>( i ) * taps.count + t] = EdgeIndex( source, from, edge );
			taps.weight[static_cast<size_t>( i ) * taps.count + t] = w;
			sum += w;
		}
		for ( int t = 0; t < taps.count; t++ ) {
			taps.weight[static_cast<size_t>( i ) * taps.count + t] /= sum;
		}
	}
	return taps;
}

} // namespace

Image::Image( int width_, int height_, int channels_, float value )
	: width( width_ ), height( height_ ), channels( channels_ ),
	  pixels( static_cast<size_t>( width_ ) * height_ * channels_, value ) {
}

int EdgeIndex( int i, int size, Edge edge ) {
	if ( edge == Edge::WRAP ) {
		const int m = i % size;
		return ( m < 0 ) ? m + size : m;
	}
	return std::clamp( i, 0, size - 1 );
}

Image FromBytes( std::span<const uint8_t> bytes, int width, int height, int channels ) {
	Image image( width, height, channels );
	const size_t count = std::min( bytes.size(), image.pixels.size() );
	for ( size_t i = 0; i < count; i++ ) {
		image.pixels[i] = static_cast<float>( bytes[i] ) * ( 1.0f / 255.0f );
	}
	return image;
}

std::vector<uint8_t> ToBytes( const Image & image ) {
	std::vector<uint8_t> bytes( image.pixels.size() );
	for ( size_t i = 0; i < bytes.size(); i++ ) {
		// a NaN of a model's output becomes 0
		const float v = image.pixels[i];
		bytes[i] = static_cast<uint8_t>( ( v > 0.0f ) ? std::min( v * 255.0f + 0.5f, 255.0f ) : 0.0f );
	}
	return bytes;
}

Image WithChannels( const Image & image, int channels ) {
	if ( image.channels == channels ) {
		return image;
	}
	Image out( image.width, image.height, channels );
	const size_t count = static_cast<size_t>( image.width ) * image.height;
	for ( size_t i = 0; i < count; i++ ) {
		const float * s = image.pixels.data() + i * image.channels;
		float * d = out.pixels.data() + i * channels;
		const bool sourceColour = image.channels >= 3;
		const float alpha = ( image.channels == 4 ) ? s[3] : ( image.channels == 2 ) ? s[1]
																					 : 1.0f;
		if ( channels >= 3 ) {
			d[0] = s[0];
			d[1] = sourceColour ? s[1] : s[0];
			d[2] = sourceColour ? s[2] : s[0];
			if ( channels == 4 ) {
				d[3] = alpha;
			}
		} else {
			d[0] = sourceColour ? 0.2126f * s[0] + 0.7152f * s[1] + 0.0722f * s[2] : s[0];
			if ( channels == 2 ) {
				d[1] = alpha;
			}
		}
	}
	return out;
}

Image Channel( const Image & image, int channel ) {
	Image out( image.width, image.height, 1 );
	const size_t count = out.pixels.size();
	for ( size_t i = 0; i < count; i++ ) {
		out.pixels[i] = image.pixels[i * image.channels + channel];
	}
	return out;
}

void SetChannel( Image & image, int channel, const Image & grey ) {
	const size_t count = std::min( grey.pixels.size() / grey.channels, image.pixels.size() / image.channels );
	for ( size_t i = 0; i < count; i++ ) {
		image.pixels[i * image.channels + channel] = grey.pixels[i * grey.channels];
	}
}

bool LoadTGA( const std::string & path, Image & image, std::string & error ) {
	std::vector<uint8_t> data;
	if ( !ReadWhole( path, data ) ) {
		error = "cannot read " + path;
		return false;
	}
	if ( data.size() < TGA_HEADER ) {
		error = path + " is no TGA";
		return false;
	}
	const int idLength = data[0];
	const int colourMap = data[1];
	const int type = data[2];
	const int width = data[12] | ( data[13] << 8 );
	const int height = data[14] | ( data[15] << 8 );
	const int bits = data[16];
	const bool topDown = ( data[17] & 0x20 ) != 0;
	const bool rle = type == 10 || type == 11;
	const bool grey = type == 3 || type == 11;
	if ( colourMap != 0 || !( type == 2 || type == 3 || rle ) || width <= 0 || height <= 0 ) {
		error = path + ": only true colour and grey TGA files are read";
		return false;
	}
	if ( !( ( grey && bits == 8 ) || ( !grey && ( bits == 24 || bits == 32 ) ) ) ) {
		error = path + ": " + std::to_string( bits ) + " bit TGA files are not read";
		return false;
	}
	const int bytes = bits / 8;
	const size_t count = static_cast<size_t>( width ) * height;
	std::vector<uint8_t> raw( count * bytes );
	size_t pos = static_cast<size_t>( TGA_HEADER ) + idLength;
	if ( !rle ) {
		if ( data.size() < pos + raw.size() ) {
			error = path + " is cut short";
			return false;
		}
		std::copy_n( data.begin() + static_cast<ptrdiff_t>( pos ), raw.size(), raw.begin() );
	} else {
		size_t written = 0;
		while ( written < count ) {
			if ( pos >= data.size() ) {
				error = path + " is cut short";
				return false;
			}
			const int packet = data[pos++];
			const size_t run = std::min( static_cast<size_t>( packet & 0x7f ) + 1, count - written );
			const size_t need = ( packet & 0x80 ) ? static_cast<size_t>( bytes ) : run * bytes;
			if ( pos + need > data.size() ) {
				error = path + " is cut short";
				return false;
			}
			if ( packet & 0x80 ) {
				for ( size_t i = 0; i < run; i++ ) {
					std::copy_n( data.begin() + static_cast<ptrdiff_t>( pos ), bytes, raw.begin() + static_cast<ptrdiff_t>( ( written + i ) * bytes ) );
				}
			} else {
				std::copy_n( data.begin() + static_cast<ptrdiff_t>( pos ), need, raw.begin() + static_cast<ptrdiff_t>( written * bytes ) );
			}
			pos += need;
			written += run;
		}
	}
	image = Image( width, height, bytes );
	for ( int y = 0; y < height; y++ ) {
		const uint8_t * row = raw.data() + static_cast<size_t>( topDown ? y : height - 1 - y ) * width * bytes;
		float * out = image.At( 0, y );
		for ( int x = 0; x < width; x++ ) {
			const uint8_t * s = row + static_cast<size_t>( x ) * bytes;
			float * d = out + static_cast<size_t>( x ) * bytes;
			if ( bytes == 1 ) {
				d[0] = s[0] * ( 1.0f / 255.0f );
			} else {
				// the file holds BGR(A)
				d[0] = s[2] * ( 1.0f / 255.0f );
				d[1] = s[1] * ( 1.0f / 255.0f );
				d[2] = s[0] * ( 1.0f / 255.0f );
				if ( bytes == 4 ) {
					d[3] = s[3] * ( 1.0f / 255.0f );
				}
			}
		}
	}
	return true;
}

bool SaveTGA( const std::string & path, const Image & image, std::string & error ) {
	if ( image.Empty() || image.channels == 2 || image.width > 65535 || image.height > 65535 ) {
		error = "cannot write " + path + ": a TGA holds 1, 3 or 4 channels and at most 65535 pixels a side";
		return false;
	}
	const int bytes = image.channels;
	std::vector<uint8_t> out( static_cast<size_t>( TGA_HEADER ) + image.pixels.size() );
	out[2] = ( bytes == 1 ) ? 3 : 2;
	out[12] = static_cast<uint8_t>( image.width & 255 );
	out[13] = static_cast<uint8_t>( image.width >> 8 );
	out[14] = static_cast<uint8_t>( image.height & 255 );
	out[15] = static_cast<uint8_t>( image.height >> 8 );
	out[16] = static_cast<uint8_t>( bytes * 8 );
	out[17] = static_cast<uint8_t>( 0x20 | ( ( bytes == 4 ) ? 8 : 0 ) ); // rows from the top, the alpha bits
	const std::vector<uint8_t> rgba = ToBytes( image );
	uint8_t * d = out.data() + TGA_HEADER;
	const size_t count = static_cast<size_t>( image.width ) * image.height;
	for ( size_t i = 0; i < count; i++ ) {
		const uint8_t * s = rgba.data() + i * bytes;
		if ( bytes == 1 ) {
			d[i] = s[0];
		} else {
			d[i * bytes + 0] = s[2];
			d[i * bytes + 1] = s[1];
			d[i * bytes + 2] = s[0];
			if ( bytes == 4 ) {
				d[i * bytes + 3] = s[3];
			}
		}
	}
	// a reader never meets half a file: written beside it, then renamed over it
	const std::string partial = path + ".part";
	{
		File file = OpenFile( partial, L"wb" );
		if ( !file || fwrite( out.data(), 1, out.size(), file.get() ) != out.size() ) {
			error = "cannot write " + partial;
			return false;
		}
	}
	// takes the place of a file that is there
	std::error_code failed;
	std::filesystem::rename( WidePath( partial ), WidePath( path ), failed );
	if ( failed ) {
		error = "cannot rename " + partial;
		return false;
	}
	return true;
}

Image Resize( const Image & image, int width, int height, Edge edge ) {
	if ( image.width == width && image.height == height ) {
		return image;
	}
	const int channels = image.channels;
	const Taps tapsX = MakeTaps( image.width, width, edge );
	Image wide( width, image.height, channels );
	for ( int y = 0; y < image.height; y++ ) {
		const float * row = image.At( 0, y );
		float * out = wide.At( 0, y );
		for ( int x = 0; x < width; x++ ) {
			const int * index = tapsX.index.data() + static_cast<size_t>( x ) * tapsX.count;
			const float * weight = tapsX.weight.data() + static_cast<size_t>( x ) * tapsX.count;
			for ( int c = 0; c < channels; c++ ) {
				float sum = 0.0f;
				for ( int t = 0; t < tapsX.count; t++ ) {
					sum += row[static_cast<size_t>( index[t] ) * channels + c] * weight[t];
				}
				out[static_cast<size_t>( x ) * channels + c] = sum;
			}
		}
	}
	const Taps tapsY = MakeTaps( image.height, height, edge );
	Image out( width, height, channels );
	const size_t rowFloats = static_cast<size_t>( width ) * channels;
	for ( int y = 0; y < height; y++ ) {
		const int * index = tapsY.index.data() + static_cast<size_t>( y ) * tapsY.count;
		const float * weight = tapsY.weight.data() + static_cast<size_t>( y ) * tapsY.count;
		float * d = out.At( 0, y );
		for ( int t = 0; t < tapsY.count; t++ ) {
			const float * s = wide.At( 0, index[t] );
			const float w = weight[t];
			for ( size_t i = 0; i < rowFloats; i++ ) {
				d[i] += s[i] * w;
			}
		}
	}
	return out;
}

} // namespace texgen
