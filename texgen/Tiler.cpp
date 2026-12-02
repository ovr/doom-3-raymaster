// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Tiler.h"

#include <algorithm>

namespace texgen {

namespace {

// one axis of the padded picture
struct Axis {
	int padded = 0; // its length, with what a fixed or rounded tile adds at the end
	int tile = 0;
	std::vector<int> starts;
};

[[nodiscard]] Axis MakeAxis( int size, const TileSpec & spec ) {
	Axis axis;
	const int multiple = std::max( spec.multiple, 1 );
	axis.padded = size + spec.overlap * 2;
	if ( spec.fixed ) {
		axis.padded = std::max( axis.padded, spec.tile );
		axis.tile = spec.tile;
	} else {
		axis.padded = ( axis.padded + multiple - 1 ) / multiple * multiple;
		axis.tile = std::min( spec.tile / multiple * multiple, axis.padded );
	}
	if ( axis.padded <= axis.tile ) {
		axis.starts.push_back( 0 );
		return axis;
	}
	const int step = std::max( axis.tile - spec.overlap * 2, multiple );
	for ( int start = 0; start < axis.padded - axis.tile; start += step ) {
		axis.starts.push_back( start );
	}
	axis.starts.push_back( axis.padded - axis.tile );
	return axis;
}

// the weight of a result pixel i of n in the mix with a neighbour: a ramp over the shared part
[[nodiscard]] float Ramp( int i, int n, int shared ) {
	const int edge = std::min( i, n - 1 - i ) + 1;
	return static_cast<float>( std::min( edge, std::max( shared, 1 ) ) );
}

} // namespace

int TileCount( int width, int height, const TileSpec & spec ) {
	return static_cast<int>( MakeAxis( width, spec ).starts.size() * MakeAxis( height, spec ).starts.size() );
}

bool RunTiled( const Image & input, int scale, const TileSpec & spec, Edge edge, const TileFunction & run,
	const Progress & progress, const std::atomic<bool> * cancel, Image & output, std::string & error ) {
	const Axis axisX = MakeAxis( input.width, spec );
	const Axis axisY = MakeAxis( input.height, spec );
	const int channels = input.channels;

	Image padded( axisX.padded, axisY.padded, channels );
	for ( int y = 0; y < axisY.padded; y++ ) {
		const int sy = EdgeIndex( y - spec.overlap, input.height, edge );
		for ( int x = 0; x < axisX.padded; x++ ) {
			const int sx = EdgeIndex( x - spec.overlap, input.width, edge );
			std::copy_n( input.At( sx, sy ), channels, padded.At( x, y ) );
		}
	}

	Image sum;
	std::vector<float> weights;
	Image tile( axisX.tile, axisY.tile, channels );
	Image result;
	const int total = static_cast<int>( axisX.starts.size() * axisY.starts.size() );
	const int shared = spec.overlap * 2 * scale;
	int done = 0;
	for ( const int startY : axisY.starts ) {
		for ( const int startX : axisX.starts ) {
			if ( cancel != nullptr && cancel->load() ) {
				error = "cancelled";
				return false;
			}
			for ( int y = 0; y < axisY.tile; y++ ) {
				std::copy_n( padded.At( startX, startY + y ), static_cast<size_t>( axisX.tile ) * channels, tile.At( 0, y ) );
			}
			if ( !run( tile, result, error ) ) {
				return false;
			}
			if ( result.width != axisX.tile * scale || result.height != axisY.tile * scale || result.channels <= 0 ) {
				error = "the model gave " + std::to_string( result.width ) + "x" + std::to_string( result.height ) + " for a tile of "
					+ std::to_string( axisX.tile ) + "x" + std::to_string( axisY.tile ) + " at scale " + std::to_string( scale );
				return false;
			}
			if ( sum.Empty() ) {
				sum = Image( axisX.padded * scale, axisY.padded * scale, result.channels );
				weights.assign( static_cast<size_t>( sum.width ) * sum.height, 0.0f );
			}
			for ( int y = 0; y < result.height; y++ ) {
				const float wy = Ramp( y, result.height, shared );
				const int outY = startY * scale + y;
				const float * s = result.At( 0, y );
				float * d = sum.At( startX * scale, outY );
				float * w = weights.data() + static_cast<size_t>( outY ) * sum.width + static_cast<size_t>( startX ) * scale;
				for ( int x = 0; x < result.width; x++ ) {
					const float weight = wy * Ramp( x, result.width, shared );
					for ( int c = 0; c < result.channels; c++ ) {
						d[static_cast<size_t>( x ) * result.channels + c] += s[static_cast<size_t>( x ) * result.channels + c] * weight;
					}
					w[x] += weight;
				}
			}
			done++;
			if ( progress ) {
				progress( static_cast<float>( done ) / static_cast<float>( total ), "tiles" );
			}
		}
	}

	output = Image( input.width * scale, input.height * scale, sum.channels );
	const int offset = spec.overlap * scale;
	for ( int y = 0; y < output.height; y++ ) {
		const float * s = sum.At( offset, offset + y );
		const float * w = weights.data() + static_cast<size_t>( offset + y ) * sum.width + offset;
		float * d = output.At( 0, y );
		for ( int x = 0; x < output.width; x++ ) {
			for ( int c = 0; c < sum.channels; c++ ) {
				d[static_cast<size_t>( x ) * sum.channels + c] = s[static_cast<size_t>( x ) * sum.channels + c] / w[x];
			}
		}
	}
	return true;
}

} // namespace texgen
