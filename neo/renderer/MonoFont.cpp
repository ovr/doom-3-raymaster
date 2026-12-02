// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "tr_local.h"
#include "MonoFont.h"

idMonoFont monoFont;

static const char * const MONOFONT_IMAGE = "_monoFont";

/*
========================
idMonoFont::RasterizeImage

The image's generator: vid_restart and reloadImages call it again with the last face and height.
========================
*/
void idMonoFont::RasterizeImage( idImage * image ) {
	sysMonoFont_t raster;
	if ( monoFont.pixelHeight <= 0 || !Sys_RasterizeMonoFont( monoFont.face.c_str(), monoFont.pixelHeight, raster ) ) {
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
	if ( ch <= ' ' || ch > sysMonoFont_t::LAST_CHAR ) {
		if ( ch <= ' ' ) {
			return false;
		}
		ch = '?';
	}
	const int index = ch - sysMonoFont_t::FIRST_CHAR;
	const int x = ( index % sysMonoFont_t::COLUMNS ) * ( cellWidth + sysMonoFont_t::GAP );
	const int y = ( index / sysMonoFont_t::COLUMNS ) * ( cellHeight + sysMonoFont_t::GAP );
	s1 = x * invWidth;
	t1 = y * invHeight;
	s2 = ( x + cellWidth ) * invWidth;
	t2 = ( y + cellHeight ) * invHeight;
	return true;
}
