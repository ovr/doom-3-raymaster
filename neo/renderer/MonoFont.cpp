// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "tr_local.h"
#include "MonoFont.h"

idMonoFont monoFont;

static const char * const MONOFONT_IMAGE = "_monoFont";

// the characters of the atlas, in the order of its cells
struct monoFontRange_t {
	int		first;
	int		last;
};
static const monoFontRange_t monoFontRanges[] = {
	{ 0x0020, 0x007E },		// ASCII
	{ 0x00A0, 0x00FF },		// Latin-1
	{ 0x0400, 0x045F },		// Cyrillic
	{ 0x0490, 0x0491 },
	{ 0x2013, 0x2026 },		// dashes, quotes, bullet, ellipsis
	{ 0x20AC, 0x20AC },		// euro
	{ 0x2116, 0x2116 },		// numero
	{ 0x2122, 0x2122 },		// trade mark
	{ 0x2190, 0x2193 },		// arrows
};

/*
========================
MonoFont_CellIndex
========================
*/
static int MonoFont_CellIndex( int ch ) {
	int index = 0;
	for ( const monoFontRange_t & range : monoFontRanges ) {
		if ( ch >= range.first && ch <= range.last ) {
			return index + ch - range.first;
		}
		index += range.last - range.first + 1;
	}
	return -1;
}

/*
========================
idMonoFont::RasterizeImage

The image's generator: vid_restart and reloadImages call it again with the last face and height.
========================
*/
void idMonoFont::RasterizeImage( idImage * image ) {
	idList<unsigned short> chars;
	for ( const monoFontRange_t & range : monoFontRanges ) {
		for ( int ch = range.first; ch <= range.last; ch++ ) {
			chars.Append( static_cast<unsigned short>( ch ) );
		}
	}
	sysMonoFont_t raster;
	if ( monoFont.pixelHeight <= 0 || !Sys_RasterizeMonoFont( monoFont.face.c_str(), monoFont.pixelHeight, chars.Ptr(), chars.Num(), raster ) ) {
		static const byte clear[4] = {};
		image->GenerateImage( clear, 1, 1, TF_LINEAR, TR_CLAMP, TD_LOOKUP_TABLE_RGBA );
		monoFont.cellWidth = 0;
		monoFont.cellHeight = 0;
		return;
	}
	image->GenerateImage( raster.rgba, raster.width, raster.height, TF_LINEAR, TR_CLAMP, TD_LOOKUP_TABLE_RGBA );
	Mem_Free( raster.rgba );

	monoFont.cellWidth = raster.cellWidth;
	monoFont.cellHeight = raster.cellHeight;
	monoFont.invWidth = 1.0f / raster.width;
	monoFont.invHeight = 1.0f / raster.height;
}

/*
========================
idMonoFont::Update
========================
*/
void idMonoFont::Update( const char * wantFace, int wantHeight ) {
	if ( !R_IsInitialized() || renderBackend == nullptr || !renderBackend->IsOwnerThread() ) {
		return;
	}
	// a restart of the renderer may have freed the image: ask for it by name every time
	idImage * image = globalImages->GetImage( MONOFONT_IMAGE );
	if ( image != nullptr && material != nullptr && wantHeight == pixelHeight && face.Icmp( wantFace ) == 0 ) {
		return;
	}
	face = wantFace;
	pixelHeight = wantHeight;

	if ( image == nullptr ) {
		// the implicit material finds the image by its name, so the image comes first
		globalImages->ImageFromFunction( MONOFONT_IMAGE, RasterizeImage );
		material = declManager->FindMaterial( MONOFONT_IMAGE );
		material->SetSort( SS_GUI );
	} else {
		image->Reload( true );
	}
}

/*
========================
idMonoFont::GlyphTexCoords
========================
*/
bool idMonoFont::GlyphTexCoords( int ch, float & s1, float & t1, float & s2, float & t2 ) const {
	if ( ch <= ' ' || ch == 0x00A0 ) {
		return false;
	}
	int index = MonoFont_CellIndex( ch );
	if ( index < 0 ) {
		index = MonoFont_CellIndex( '?' );
	}
	const int x = ( index % sysMonoFont_t::COLUMNS ) * ( cellWidth + sysMonoFont_t::GAP );
	const int y = ( index / sysMonoFont_t::COLUMNS ) * ( cellHeight + sysMonoFont_t::GAP );
	s1 = x * invWidth;
	t1 = y * invHeight;
	s2 = ( x + cellWidth ) * invWidth;
	t2 = ( y + cellHeight ) * invHeight;
	return true;
}
