// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "tr_local.h"
#include "BlockEncoder.h"

#include "../../third_party/bc7enc_rdo/bc7decomp.h"
#include "../../third_party/bc7enc_rdo/bc7enc.h"
#include "../../third_party/bc7enc_rdo/rgbcx.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace {

// bc7enc's and rgbcx's tables, built once; neither is safe to build from two threads
void InitEncoders() {
	static std::once_flag once;
	std::call_once( once, [] {
		bc7enc_compress_block_init();
		rgbcx::init();
	} );
}

[[nodiscard]] int BlockBytes( textureFormat_t format ) {
	return ( format == FMT_BC4 ) ? 8 : 16;
}

// The 16 RGBA texels of block ( bx, by ), row by row.
void GatherBlock( const byte * rgba, int width, int bx, int by, byte texels[64] ) {
	for ( int y = 0; y < 4; y++ ) {
		memcpy( texels + y * 16, rgba + ( ( by * 4 + y ) * width + bx * 4 ) * 4, 16 );
	}
}

void EncodeBlock( textureFormat_t format, const byte texels[64], int channel, const bc7enc_compress_block_params & params, byte * out ) {
	switch ( format ) {
		case FMT_BC7: bc7enc_compress_block( out, texels, &params ); break;
		case FMT_BC5: rgbcx::encode_bc5_hq( out, texels, 0, 1, 4 ); break;
		case FMT_BC4: rgbcx::encode_bc4_hq( out, texels + channel, 4 ); break;
		default:	  assert( false ); break;
	}
}

} // namespace

void R_EncodeBlocks( textureFormat_t format, const byte * rgba, int width, int height, byte * out, int channel, int threads ) {
	assert( ( width & 3 ) == 0 && ( height & 3 ) == 0 );
	assert( format == FMT_BC7 || format == FMT_BC5 || format == FMT_BC4 );
	InitEncoders();
	bc7enc_compress_block_params params;
	bc7enc_compress_block_params_init( &params );
	bc7enc_compress_block_params_init_perceptual_weights( &params );

	const int blocksWide = width / 4;
	const int rows = height / 4;
	const int rowBytes = blocksWide * BlockBytes( format );
	std::atomic<int> next = 0;
	const auto work = [&] {
		byte texels[64];
		for ( int by = next++; by < rows; by = next++ ) {
			byte * row = out + static_cast<size_t>( by ) * rowBytes;
			for ( int bx = 0; bx < blocksWide; bx++ ) {
				GatherBlock( rgba, width, bx, by, texels );
				EncodeBlock( format, texels, channel, params, row + bx * BlockBytes( format ) );
			}
		}
	};
	if ( threads <= 0 ) {
		threads = Max( 1, static_cast<int>( std::thread::hardware_concurrency() ) - 1 );
	}
	threads = Min( threads, rows );
	std::vector<std::jthread> helpers;
	for ( int t = 1; t < threads; t++ ) {
		helpers.emplace_back( work );
	}
	work();
}

bool R_DecodeBlocks( textureFormat_t format, const byte * blocks, int width, int height, byte * rgba ) {
	if ( format != FMT_BC7 && format != FMT_BC5 && format != FMT_BC4 ) {
		return false;
	}
	const int blocksWide = width / 4;
	byte texels[64];
	for ( int by = 0; by < height / 4; by++ ) {
		for ( int bx = 0; bx < blocksWide; bx++ ) {
			const byte * block = blocks + ( by * blocksWide + bx ) * BlockBytes( format );
			memset( texels, 0, sizeof( texels ) );
			for ( int i = 0; i < 16; i++ ) {
				texels[i * 4 + 3] = 255;
			}
			if ( format == FMT_BC7 ) {
				bc7decomp::unpack_bc7( block, reinterpret_cast<bc7decomp::color_rgba *>( texels ) );
			} else if ( format == FMT_BC5 ) {
				rgbcx::unpack_bc5( block, texels, 0, 1, 4 );
			} else {
				rgbcx::unpack_bc4( block, texels, 4 );
			}
			for ( int y = 0; y < 4; y++ ) {
				memcpy( rgba + ( ( by * 4 + y ) * width + bx * 4 ) * 4, texels + y * 16, 16 );
			}
		}
	}
	return true;
}
