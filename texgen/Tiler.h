// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include "Image.h"

#include <atomic>
#include <functional>

/*
	A model sees a picture a tile at a time: a whole 4096 texture does not fit a GPU, and some
	models take one size only.

	    padded = picture + overlap pixels a side (wrapped for a texture that repeats, so the two
	             ends of the result meet without a seam; else the edge pixel again)
	    tiles of `tile` pixels, `overlap` shared by two neighbours, the last one moved back to end
	    at the picture's edge; where two tiles overlap the result is their mix by a ramp

	A model that changes no pixel outside its window gives the same result as one run on the
	whole picture; texgenTests holds that with an identity model.
*/
namespace texgen {

struct TileSpec {
	int tile = 256; // pixels of the input a run takes, a side
	int overlap = 16;
	int multiple = 1;	// a side of a tile is a multiple of it
	bool fixed = false; // every run is tile x tile: a smaller picture is padded up to it
};

// stage is a short text for a status bar; fraction 0..1 of the job
using Progress = std::function<void( float fraction, const char * stage )>;

// tile: a part of the input with its channels; out: scale times as large a side
using TileFunction = std::function<bool( const Image & tile, Image & out, std::string & error )>;

// false with error set when a tile fails, or with error "cancelled" once cancel is set
[[nodiscard]] bool RunTiled( const Image & input, int scale, const TileSpec & spec, Edge edge, const TileFunction & run,
	const Progress & progress, const std::atomic<bool> * cancel, Image & output, std::string & error );

// how many runs RunTiled makes of a picture
[[nodiscard]] int TileCount( int width, int height, const TileSpec & spec );

} // namespace texgen
