// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include "win_local.h"

/*
================
Sys_RasterizeMonoFont
================
*/
bool Sys_RasterizeMonoFont( const char * face, int pixelHeight, const unsigned short * chars, int numChars, sysMonoFont_t & font ) {
	font = {};

	const HDC dc = CreateCompatibleDC( nullptr );
	if ( dc == nullptr ) {
		return false;
	}
	// the font mapper takes another fixed-pitch face when this one is not installed
	const HFONT gdiFont = CreateFontA( pixelHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
		CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, face );
	if ( gdiFont == nullptr ) {
		DeleteDC( dc );
		return false;
	}
	const HGDIOBJ oldFont = SelectObject( dc, gdiFont );

	TEXTMETRICA metrics = {};
	SIZE extent = {};
	GetTextMetricsA( dc, &metrics );
	GetTextExtentPoint32A( dc, "M", 1, &extent );

	const int cellWidth = extent.cx;
	const int cellHeight = metrics.tmHeight;
	if ( cellWidth > 0 && cellHeight > 0 ) {
		const int numRows = ( numChars + sysMonoFont_t::COLUMNS - 1 ) / sysMonoFont_t::COLUMNS;
		const int width = sysMonoFont_t::COLUMNS * ( cellWidth + sysMonoFont_t::GAP );
		const int height = numRows * ( cellHeight + sysMonoFont_t::GAP );

		BITMAPINFO info = {};
		info.bmiHeader.biSize = sizeof( info.bmiHeader );
		info.bmiHeader.biWidth = width;
		info.bmiHeader.biHeight = -height; // top-down
		info.bmiHeader.biPlanes = 1;
		info.bmiHeader.biBitCount = 32;
		info.bmiHeader.biCompression = BI_RGB;

		void * bits = nullptr;
		const HBITMAP bitmap = CreateDIBSection( dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0 );
		if ( bitmap != nullptr && bits != nullptr ) {
			const HGDIOBJ oldBitmap = SelectObject( dc, bitmap );
			SetTextColor( dc, RGB( 255, 255, 255 ) );
			SetBkMode( dc, TRANSPARENT );
			SetTextAlign( dc, TA_LEFT | TA_TOP );
			for ( int i = 0; i < numChars; i++ ) {
				// clipped: a glyph the face borrows from another font may be wider than the cell
				const int left = ( i % sysMonoFont_t::COLUMNS ) * ( cellWidth + sysMonoFont_t::GAP );
				const int top = ( i / sysMonoFont_t::COLUMNS ) * ( cellHeight + sysMonoFont_t::GAP );
				const RECT cell = { left, top, left + cellWidth, top + cellHeight };
				const wchar_t ch = chars[i];
				ExtTextOutW( dc, left, top, ETO_CLIPPED, &cell, &ch, 1, nullptr );
			}
			GdiFlush();

			// white text on the zeroed section: any colour channel is the coverage
			const byte * src = static_cast<const byte *>( bits );
			font.rgba = static_cast<byte *>( Mem_Alloc( width * height * 4, TAG_TEMP ) );
			for ( int i = 0; i < width * height; i++ ) {
				font.rgba[i * 4 + 0] = 255;
				font.rgba[i * 4 + 1] = 255;
				font.rgba[i * 4 + 2] = 255;
				font.rgba[i * 4 + 3] = src[i * 4 + 1];
			}
			font.cellWidth = cellWidth;
			font.cellHeight = cellHeight;
			font.width = width;
			font.height = height;

			SelectObject( dc, oldBitmap );
		}
		if ( bitmap != nullptr ) {
			DeleteObject( bitmap );
		}
	}

	SelectObject( dc, oldFont );
	DeleteObject( gdiFont );
	DeleteDC( dc );
	return font.rgba != nullptr;
}

/*
================
Sys_AnsiToUnicode
================
*/
int Sys_AnsiToUnicode( int c ) {
	struct ansiTable_t {
		ansiTable_t() {
			for ( int i = 0; i < 256; i++ ) {
				const char ansi = static_cast<char>( i );
				wchar_t wide = 0;
				chars[i] = ( MultiByteToWideChar( CP_ACP, 0, &ansi, 1, &wide, 1 ) == 1 ) ? wide : L'?';
			}
		}
		wchar_t chars[256];
	};
	static const ansiTable_t table;
	return table.chars[c & 255];
}
