// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#ifndef __MONOFONT_H__
#define __MONOFONT_H__

class idImage;
class idMaterial;

/*
================================================
idMonoFont

A fixed-pitch system font rasterized at an exact pixel height, for text that is drawn one texel
to one screen pixel. Every glyph is a cell of the same size. Characters are Unicode code points:
ASCII, Latin-1, Cyrillic and some punctuation have a glyph, the rest is drawn as '?'.
================================================
*/
class idMonoFont {
public:
	// The render backend's thread only. Rasterizes again when the face or the height changed.
	void				Update( const char * face, int pixelHeight );

	bool				IsReady() const { return material != nullptr && cellWidth > 0; }
	int					CellWidth() const { return cellWidth; }
	int					CellHeight() const { return cellHeight; }
	const idMaterial *	Material() const { return material; }

	// false for a character without a glyph (a space, a control code)
	bool				GlyphTexCoords( int ch, float & s1, float & t1, float & s2, float & t2 ) const;

private:
	static void			RasterizeImage( idImage * image );

	idStr				face;
	int					pixelHeight = 0;
	int					cellWidth = 0;
	int					cellHeight = 0;
	float				invWidth = 0.0f;
	float				invHeight = 0.0f;
	const idMaterial *	material = nullptr;
};

extern idMonoFont monoFont;

#endif
