// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

/*
	The picture every operation of the texture generator works on: floats, rows from the top,
	1 to 4 interleaved channels, 0..1 for what a byte held. A colour is as its file stored it
	(sRGB bytes scaled), a normal map is 0.5 + 0.5 n, a mask is linear.

	Files are TGA, the one format the engine reads and writes: uncompressed or RLE, 8 bit grey,
	24 and 32 bit. Any other format reaches the generator as pixels its caller decoded.
*/
namespace texgen {

struct Image {
	int width = 0;
	int height = 0;
	int channels = 0;
	std::vector<float> pixels; // width * height * channels

	Image() = default;
	Image( int width_, int height_, int channels_, float value = 0.0f );

	[[nodiscard]] bool Empty() const { return pixels.empty(); }
	[[nodiscard]] float * At( int x, int y ) { return pixels.data() + ( static_cast<size_t>( y ) * width + x ) * channels; }
	[[nodiscard]] const float * At( int x, int y ) const { return pixels.data() + ( static_cast<size_t>( y ) * width + x ) * channels; }
};

// how a read outside the picture finds its pixel
enum class Edge {
	CLAMP,
	WRAP // a texture that repeats
};

[[nodiscard]] int EdgeIndex( int i, int size, Edge edge );

// 8 bit per channel, rows from the top; channels 1, 3 or 4
[[nodiscard]] Image FromBytes( std::span<const uint8_t> bytes, int width, int height, int channels );
// rounds to nearest; channels as the image has them
[[nodiscard]] std::vector<uint8_t> ToBytes( const Image & image );

// the channels of the image as another count: grey <-> colour (Rec. 709 luma), alpha added as 1 or dropped
[[nodiscard]] Image WithChannels( const Image & image, int channels );
[[nodiscard]] Image Channel( const Image & image, int channel );
void SetChannel( Image & image, int channel, const Image & grey );

// false with a reason in error; a 16 bit or colour mapped TGA is refused
[[nodiscard]] bool LoadTGA( const std::string & path, Image & image, std::string & error );
// uncompressed, 8, 24 or 32 bit by the channels (2 channels are refused), rows from the top
[[nodiscard]] bool SaveTGA( const std::string & path, const Image & image, std::string & error );

// separable Lanczos 3, with the kernel widened when the picture shrinks
[[nodiscard]] Image Resize( const Image & image, int width, int height, Edge edge );

} // namespace texgen
