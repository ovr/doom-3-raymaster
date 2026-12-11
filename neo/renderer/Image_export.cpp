// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma hdrstop
#include "../idlib/precompiled.h"

#include "tr_local.h"
#include "DXT/DXTCodec.h"
#include "Color/ColorSpace.h"

/*
	The pixels an image is drawn from, for the tools that make new maps of old ones.

	The retail game has no source pictures, only the compressed .bimage files, and each stores
	its picture the way its usage is sampled:

	    diffuse   DXT5, CoCg in red and green, their scale in blue, Y in alpha; the alpha of the
	              picture is another image of the same name, the coverage (DXT1, in green)
	    bump      DXT5, x in alpha, y in green
	    specular  DXT1
	    default   DXT5, RGBA

	and the images that have a source (plan D) as BC4 (a mask, a coverage), BC5 (a normal map, x and
	y) and BC7 (RGBA).

	R_ReadImagePixels undoes that into plain RGBA. An image that has a source file is read from
	it through its image program, never from the .bimage made of it.
*/

namespace {

struct imageUsageName_t {
	const char * name;
	textureUsage_t usage;
};

const imageUsageName_t imageUsageNames[] = {
	{ "diffuse", TD_DIFFUSE },
	{ "bump", TD_BUMP },
	{ "specular", TD_SPECULAR },
	{ "default", TD_DEFAULT },
	{ "coverage", TD_COVERAGE }
};

// One BC4 block (the layout of a DXT5 alpha block): its 16 values into out, stride bytes apart in a row, rows pitch apart.
void DecodeBc4Block( const byte * block, byte * out, int stride, int pitch ) {
	int v[8] = { block[0], block[1] };
	if ( v[0] > v[1] ) {
		for ( int i = 1; i < 7; i++ ) {
			v[i + 1] = ( ( 7 - i ) * v[0] + i * v[1] + 3 ) / 7;
		}
	} else {
		for ( int i = 1; i < 5; i++ ) {
			v[i + 1] = ( ( 5 - i ) * v[0] + i * v[1] + 2 ) / 5;
		}
		v[6] = 0;
		v[7] = 255;
	}
	uint64 bits = 0;
	for ( int i = 0; i < 6; i++ ) {
		bits |= static_cast<uint64>( block[2 + i] ) << ( 8 * i );
	}
	for ( int i = 0; i < 16; i++ ) {
		out[( i / 4 ) * pitch + ( i % 4 ) * stride] = static_cast<byte>( v[( bits >> ( 3 * i ) ) & 7] );
	}
}

// BC4 or BC5 blocks into RGBA: a mask grey, a coverage in every channel, a normal map's z from x and y.
void DecodeBc45( const bimageFile_t & header, const byte * data, byte * rgba, int width, int height ) {
	const bool twoChannels = header.format == FMT_BC5;
	const int blockBytes = twoChannels ? 16 : 8;
	for ( int by = 0; by < height / 4; by++ ) {
		for ( int bx = 0; bx < width / 4; bx++ ) {
			const byte * block = data + ( by * ( width / 4 ) + bx ) * blockBytes;
			byte * corner = rgba + ( ( by * 4 ) * width + bx * 4 ) * 4;
			DecodeBc4Block( block, corner, 4, width * 4 );
			if ( twoChannels ) {
				DecodeBc4Block( block + 8, corner + 1, 4, width * 4 );
			}
		}
	}
	for ( int p = 0; p < width * height; p++ ) {
		byte * texel = rgba + p * 4;
		if ( twoChannels ) {
			const float x = texel[0] / 127.5f - 1.0f;
			const float y = texel[1] / 127.5f - 1.0f;
			const float z = idMath::Sqrt( Max( 0.0f, 1.0f - x * x - y * y ) );
			texel[2] = static_cast<byte>( idMath::Ftoi( ( z * 0.5f + 0.5f ) * 255.0f + 0.5f ) );
			texel[3] = 255;
		} else {
			texel[1] = texel[2] = texel[0];
			texel[3] = ( header.colorFormat == CFM_GREEN_ALPHA ) ? texel[0] : 255;
		}
	}
}

// level 0 of a .bimage as RGBA, width x height; nullptr for a format no material map has
[[nodiscard]] byte * DecodeBinaryImage( idBinaryImage & im, int & width, int & height ) {
	const bimageFile_t & header = im.GetFileHeader();
	if ( header.textureType != TT_2D ) {
		return nullptr;
	}
	for ( int i = 0; i < im.NumImages(); i++ ) {
		const bimageImage_t & level = im.GetImageHeader( i );
		if ( level.level != 0 || level.destZ != 0 ) {
			continue;
		}
		width = level.width;
		height = level.height;
		const byte * data = im.GetImageData( i );
		const int count = width * height;
		byte * rgba = static_cast<byte *>( R_StaticAlloc( count * 4, TAG_IMAGE ) );

		if ( header.format == FMT_DXT1 || header.format == FMT_DXT5 ) {
			// the blocks are whole: a picture that is no multiple of four is stored padded
			const int paddedWidth = ( width + 3 ) & ~3;
			const int paddedHeight = ( height + 3 ) & ~3;
			idTempArray<byte> padded( paddedWidth * paddedHeight * 4 );
			idDxtDecoder decoder;
			if ( header.format == FMT_DXT1 ) {
				decoder.DecompressImageDXT1( data, padded.Ptr(), paddedWidth, paddedHeight );
			} else if ( header.colorFormat == CFM_YCOCG_DXT5 ) {
				decoder.DecompressYCoCgDXT5( data, padded.Ptr(), paddedWidth, paddedHeight );
				idColorSpace::ConvertCoCg_YToRGB( padded.Ptr(), padded.Ptr(), paddedWidth, paddedHeight );
			} else if ( header.colorFormat == CFM_NORMAL_DXT5 ) {
				decoder.DecompressNormalMapDXT5( data, padded.Ptr(), paddedWidth, paddedHeight );
			} else {
				decoder.DecompressImageDXT5( data, padded.Ptr(), paddedWidth, paddedHeight );
			}
			for ( int y = 0; y < height; y++ ) {
				memcpy( rgba + y * width * 4, padded.Ptr() + y * paddedWidth * 4, width * 4 );
			}
			const bool opaque = header.format == FMT_DXT1 || header.colorFormat == CFM_YCOCG_DXT5 || header.colorFormat == CFM_NORMAL_DXT5;
			for ( int p = 0; p < count; p++ ) {
				if ( header.colorFormat == CFM_GREEN_ALPHA ) {
					// a coverage or a font: one value, kept in green
					rgba[p * 4 + 0] = rgba[p * 4 + 2] = rgba[p * 4 + 3] = rgba[p * 4 + 1];
				} else if ( opaque ) {
					rgba[p * 4 + 3] = 255;
				}
			}
			return rgba;
		}
		if ( header.format == FMT_BC4 || header.format == FMT_BC5 ) {
			// the baker writes these only for sizes that are multiples of 4
			DecodeBc45( header, data, rgba, width, height );
			return rgba;
		}
		switch ( header.format ) {
			case FMT_RGBA8:
				memcpy( rgba, data, count * 4 );
				return rgba;
			case FMT_XRGB8:
				memcpy( rgba, data, count * 4 );
				for ( int p = 0; p < count; p++ ) {
					rgba[p * 4 + 3] = 255;
				}
				return rgba;
			case FMT_LUM8:
			case FMT_INT8:
			case FMT_ALPHA:
				for ( int p = 0; p < count; p++ ) {
					rgba[p * 4 + 0] = rgba[p * 4 + 1] = rgba[p * 4 + 2] = data[p];
					rgba[p * 4 + 3] = ( header.format == FMT_LUM8 ) ? 255 : data[p];
				}
				return rgba;
			default:
				Mem_Free( rgba );
				return nullptr;
		}
	}
	return nullptr;
}

// the .bimage of an image of the usage, decoded; nullptr when there is none that is up to date
[[nodiscard]] byte * ReadBinaryPixels( const char * name, textureUsage_t usage, ID_TIME_T sourceFileTime, int & width, int & height ) {
	idStrStatic<MAX_OSPATH> generatedName = name;
	idImage::GetGeneratedName( generatedName, usage, CF_2D );
	idBinaryImage im( generatedName );
	if ( im.LoadFromGeneratedFile( sourceFileTime ) == FILE_NOT_FOUND_TIMESTAMP ) {
		return nullptr;
	}
	return DecodeBinaryImage( im, width, height );
}

} // namespace

/*
========================
R_ReadImagePixels

RGBA, rows from the top, to be freed with Mem_Free; nullptr when the image has neither a
source nor a .bimage of the usage. binary: the pixels went through a block compression.
========================
*/
byte * R_ReadImagePixels( const char * imageName, textureUsage_t usage, int & width, int & height, bool & binary ) {
	// as idImageManager names its images
	idStr name = imageName;
	name.Replace( ".tga", "" );
	name.BackSlashesToSlashes();

	width = 0;
	height = 0;
	binary = false;
	ID_TIME_T sourceFileTime = FILE_NOT_FOUND_TIMESTAMP;
	textureUsage_t programUsage = usage;
	R_LoadImageProgram( name, nullptr, nullptr, nullptr, &sourceFileTime, &programUsage );

	// a source that exists is the picture; its .bimage is a lossy copy of it
	byte * rgba = nullptr;
	if ( sourceFileTime != FILE_NOT_FOUND_TIMESTAMP && sourceFileTime != 0 ) {
		R_LoadImageProgram( name, &rgba, &width, &height, &sourceFileTime, &programUsage );
		if ( rgba != nullptr ) {
			return rgba;
		}
		width = 0;
		height = 0;
	}

	rgba = ReadBinaryPixels( name, usage, sourceFileTime, width, height );
	if ( rgba != nullptr ) {
		binary = true;
		if ( usage == TD_DIFFUSE ) {
			// what the diffuse image lost: the alpha test's mask
			int coverageWidth = 0;
			int coverageHeight = 0;
			byte * coverage = ReadBinaryPixels( name, TD_COVERAGE, sourceFileTime, coverageWidth, coverageHeight );
			if ( coverage != nullptr ) {
				if ( coverageWidth == width && coverageHeight == height ) {
					for ( int p = 0; p < width * height; p++ ) {
						rgba[p * 4 + 3] = coverage[p * 4 + 3];
					}
				}
				Mem_Free( coverage );
			}
		}
		return rgba;
	}
	R_LoadImageProgram( name, &rgba, &width, &height, &sourceFileTime, &programUsage );
	return rgba;
}

/*
========================
R_ImageHasPixels

The game's materials name many images its data no longer has. An image is decoded only
when neither a dated source nor a .bimage tells.
========================
*/
bool R_ImageHasPixels( const char * imageName, textureUsage_t usage ) {
	idStr name = imageName;
	name.Replace( ".tga", "" );
	name.BackSlashesToSlashes();

	ID_TIME_T sourceFileTime = FILE_NOT_FOUND_TIMESTAMP;
	textureUsage_t programUsage = usage;
	R_LoadImageProgram( name, nullptr, nullptr, nullptr, &sourceFileTime, &programUsage );
	// the time of a program is that of any one of its files: only a single file is known by it
	if ( name.Find( '(' ) == -1 && sourceFileTime != FILE_NOT_FOUND_TIMESTAMP && sourceFileTime != 0 ) {
		return true;
	}
	idStrStatic<MAX_OSPATH> generatedName = name;
	idImage::GetGeneratedName( generatedName, usage, CF_2D );
	idFile * const file = fileSystem->OpenFileRead( va( "generated/images/%s.bimage", generatedName.c_str() ) );
	if ( file != nullptr ) {
		fileSystem->CloseFile( file );
		return true;
	}
	// a source inside a resource file has no time: the read itself tells
	int width = 0;
	int height = 0;
	bool binary = false;
	byte * const rgba = R_ReadImagePixels( imageName, usage, width, height, binary );
	if ( rgba == nullptr ) {
		return false;
	}
	Mem_Free( rgba );
	return true;
}

/*
========================
R_ExportImage

Writes the pixels as a 32 bit TGA into fs_savepath.
========================
*/
bool R_ExportImage( const char * imageName, textureUsage_t usage, const char * fileName, int & width, int & height, bool & binary ) {
	byte * rgba = R_ReadImagePixels( imageName, usage, width, height, binary );
	if ( rgba == nullptr ) {
		return false;
	}
	R_WriteTGA( fileName, rgba, width, height, false, "fs_savepath" );
	Mem_Free( rgba );
	return true;
}

/*
========================
R_ImageUsageFromName
========================
*/
bool R_ImageUsageFromName( const char * name, textureUsage_t & usage ) {
	for ( const imageUsageName_t & entry : imageUsageNames ) {
		if ( idStr::Icmp( name, entry.name ) == 0 ) {
			usage = entry.usage;
			return true;
		}
	}
	return false;
}

/*
========================
R_ExportImage_f
========================
*/
void R_ExportImage_f( const idCmdArgs & args ) {
	textureUsage_t usage = TD_DIFFUSE;
	if ( args.Argc() != 4 || !R_ImageUsageFromName( args.Argv( 2 ), usage ) ) {
		common->Printf( "usage: exportImage <image> <diffuse|bump|specular|default|coverage> <file.tga>\n"
						"  writes the image's pixels, its .bimage decoded, into fs_savepath\n" );
		return;
	}
	int width = 0;
	int height = 0;
	bool binary = false;
	if ( !R_ExportImage( args.Argv( 1 ), usage, args.Argv( 3 ), width, height, binary ) ) {
		common->Printf( "exportImage: '%s' has no %s image\n", args.Argv( 1 ), args.Argv( 2 ) );
		return;
	}
	common->Printf( "exportImage: %s, %d x %d, from %s\n", args.Argv( 3 ), width, height, binary ? "its .bimage" : "its source" );
}

/*
========================
R_ReloadImage

Reads again every image whose name holds the text and whose source file is newer than what it
was loaded from; returns how many.
========================
*/
int R_ReloadImage( const char * text ) {
	idStr name = text;
	name.Replace( ".tga", "" );
	name.BackSlashesToSlashes();
	int reloaded = 0;
	for ( int i = 0; i < globalImages->images.Num(); i++ ) {
		idImage * image = globalImages->images[i];
		if ( image->IsLoaded() && idStr::FindText( image->GetName(), name, false ) >= 0 ) {
			const ID_TIME_T before = image->GetSourceFileTime();
			image->Reload( false );
			reloaded += ( image->GetSourceFileTime() != before ) ? 1 : 0;
		}
	}
	return reloaded;
}

/*
========================
R_ReloadImage_f
========================
*/
void R_ReloadImage_f( const idCmdArgs & args ) {
	if ( args.Argc() != 2 ) {
		common->Printf( "usage: reloadImage <part of an image name>\n  reads again the images whose source file changed\n" );
		return;
	}
	common->Printf( "reloadImage: %d images read again\n", R_ReloadImage( args.Argv( 1 ) ) );
}
