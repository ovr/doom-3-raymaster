// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma once

/*
	The block formats of plan D from RGBA pixels, with third_party/bc7enc_rdo: BC7 (bc7enc), BC4 and
	BC5 (rgbcx, its high quality search). A block depends on its 16 texels alone, so the rows of blocks
	go to several threads and the bytes are the same on every run and for any number of threads.

	  BC7  RGBA, colour error weighted perceptually (the maps are sRGB)
	  BC5  red and green: a normal map's x and y
	  BC4  one channel, channel of the call: a mask, a coverage
*/

// width and height multiples of 4; rgba rows of width pixels from the top; out: the blocks, row by row.
// threads 0: one per core but one.
void R_EncodeBlocks( textureFormat_t format, const byte * rgba, int width, int height, byte * out, int channel = 0, int threads = 0 );

// Blocks back into RGBA, for the export of a map and the tests; false for a format it does not decode.
[[nodiscard]] bool R_DecodeBlocks( textureFormat_t format, const byte * blocks, int width, int height, byte * rgba );
