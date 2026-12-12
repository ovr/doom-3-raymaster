/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company. 

This file is part of the Doom 3 BFG Edition GPL Source Code ("Doom 3 BFG Edition Source Code").  

Doom 3 BFG Edition Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 BFG Edition Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 BFG Edition Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 BFG Edition Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 BFG Edition Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "tr_local.h"
#include "ImageStreamer.h"
#include "TexMetric.h"

idCVar image_modernFormats( "image_modernFormats", "1", CVAR_RENDERER | CVAR_BOOL,
	"an image with a source file is baked as BC7, a normal map as BC5, a mask and a coverage as BC4; 0: id's DXT" );
idCVar r_texStreaming( "r_texStreaming", "1", CVAR_RENDERER | CVAR_BOOL,
	"a 2D material map is loaded as its small levels first, the large ones follow; 0: all levels at once" );
idCVar image_streamTail( "image_streamTail", "64", CVAR_RENDERER | CVAR_INTEGER,
	"the levels up to this size in pixels stay loaded when a texture is streamed", 4, 4096 );
idCVar r_texStreamingHold( "r_texStreamingHold", "0", CVAR_RENDERER | CVAR_BOOL, "a streamed texture keeps its tail only, to see the streaming" );
idCVar r_texStreamingSync( "r_texStreamingSync", "0", CVAR_RENDERER | CVAR_BOOL,
	"a texture used in a frame gets its levels before it is drawn, read on the main thread: frames that repeat (vdemo)" );
idCVar r_texUploadMB( "r_texUploadMB", "16", CVAR_RENDERER | CVAR_INTEGER, "the megabytes of streamed levels a frame hands to the GPU", 1, 4096 );
idCVar r_texStreamMs( "r_texStreamMs", "1", CVAR_RENDERER | CVAR_FLOAT,
	"the milliseconds of the main thread a frame spends handing streamed levels to the GPU and lowering textures, one texture at least", 0.1f, 100.0f );
idCVar r_texPoolMB( "r_texPoolMB", "0", CVAR_RENDERER | CVAR_INTEGER,
	"the megabytes the levels of streamed textures may hold; 0: half of the video memory budget", 0, 1 << 20 );
idCVar r_texStreamingDebug( "r_texStreamingDebug", "0", CVAR_RENDERER | CVAR_BOOL,
	"prints every second what the streamed textures hold, the pool, the bias and the most a frame spent on them" );

static constexpr int STREAM_WINDOW_FRAMES = 64; // the recent level is the finest of the last two windows

static bool R_MaterialMapUsage( textureUsage_t usage ) {
	switch ( usage ) {
		case TD_DIFFUSE:
		case TD_SPECULAR:
		case TD_DEFAULT:
		case TD_BUMP:
		case TD_COVERAGE:
		case TD_MASK:
			return true;
		default:
			return false;
	}
}

// the first level whose larger side is at most tail; the last level when none is
static int R_TailLevel( int width, int height, int numLevels, int tail ) {
	int level = 0;
	while ( level < numLevels - 1 && Max( Max( 1, width >> level ), Max( 1, height >> level ) ) > tail ) {
		level++;
	}
	return level;
}

// a base of whole blocks: the new formats are not made for a GPU without unaligned block textures
static bool R_WholeBlocks( int width, int height ) {
	return ( width & 3 ) == 0 && ( height & 3 ) == 0;
}

/*
================
BitsForFormat
================
*/
int BitsForFormat( textureFormat_t format ) {
	switch ( format ) {
		case FMT_NONE:		return 0;
		case FMT_RGBA8:		return 32;
		case FMT_XRGB8:		return 32;
		case FMT_RGB565:	return 16;
		case FMT_L8A8:		return 16;
		case FMT_ALPHA:		return 8;
		case FMT_LUM8:		return 8;
		case FMT_INT8:		return 8;
		case FMT_DXT1:		return 4;
		case FMT_DXT5:		return 8;
		case FMT_DEPTH:		return 32;
		case FMT_X16:		return 16;
		case FMT_Y16_X16:	return 32;
		case FMT_BC4:		return 4;
		case FMT_BC5:		return 8;
		case FMT_BC6H:		return 8;
		case FMT_BC7:		return 8;
		default:
			assert( 0 );
			return 0;
	}
}

/*
========================
idImage::DeriveOpts
========================
*/
ID_INLINE void idImage::DeriveOpts() {

	if ( opts.format == FMT_NONE && modernFormat ) {
		// the shaders read them as id's formats: a BC7 diffuse is RGB (colorFlags), BC5 lays x and y as DXT5's .wy
		opts.colorFormat = CFM_DEFAULT;
		opts.gammaMips = usage != TD_BUMP;
		switch ( usage ) {
			case TD_COVERAGE:
				opts.format = FMT_BC4;
				opts.colorFormat = CFM_GREEN_ALPHA;
				opts.gammaMips = false;
				break;
			case TD_BUMP:
				opts.format = FMT_BC5;
				break;
			case TD_MASK:
				opts.format = FMT_BC4;
				break;
			default:
				opts.format = FMT_BC7;
				break;
		}
	}

	if ( opts.format == FMT_NONE ) {
		opts.colorFormat = CFM_DEFAULT;

		switch ( usage ) {
			case TD_COVERAGE:
				opts.format = FMT_DXT1;
				opts.colorFormat = CFM_GREEN_ALPHA;
				break;
			case TD_DEPTH:
				opts.format = FMT_DEPTH;
				break;
			case TD_DIFFUSE: 
				// TD_DIFFUSE gets only set to when its a diffuse texture for an interaction
				opts.gammaMips = true;
				opts.format = FMT_DXT5;
				opts.colorFormat = CFM_YCOCG_DXT5;
				break;
			case TD_SPECULAR:
			case TD_MASK:
				opts.gammaMips = true;
				opts.format = FMT_DXT1;
				opts.colorFormat = CFM_DEFAULT;
				break;
			case TD_DEFAULT:
				opts.gammaMips = true;
				opts.format = FMT_DXT5;
				opts.colorFormat = CFM_DEFAULT;
				break;
			case TD_BUMP:
				opts.format = FMT_DXT5;
				opts.colorFormat = CFM_NORMAL_DXT5;
				break;
			case TD_FONT:
				opts.format = FMT_DXT1;
				opts.colorFormat = CFM_GREEN_ALPHA;
				opts.numLevels = 4; // We only support 4 levels because we align to 16 in the exporter
				opts.gammaMips = true;
				break;
			case TD_LIGHT:
				opts.format = FMT_RGB565;
				opts.gammaMips = true;
				break;
			case TD_LOOKUP_TABLE_MONO:
				opts.format = FMT_INT8;
				break;
			case TD_LOOKUP_TABLE_ALPHA:
				opts.format = FMT_ALPHA;
				break;
			case TD_LOOKUP_TABLE_RGB1:
			case TD_LOOKUP_TABLE_RGBA:
				opts.format = FMT_RGBA8;
				break;
			default:
				assert( false );
				opts.format = FMT_RGBA8;
		}
	}

	if ( opts.numLevels == 0 ) {
		opts.numLevels = 1;

		if ( filter == TF_LINEAR || filter == TF_NEAREST ) {
			// don't create mip maps if we aren't going to be using them
		} else {
			int	temp_width = opts.width;
			int	temp_height = opts.height;
			while ( temp_width > 1 || temp_height > 1 ) {
				temp_width >>= 1;
				temp_height >>= 1;
				if ( IsBlockFormat( opts.format ) &&
					( ( temp_width & 0x3 ) != 0 || ( temp_height & 0x3 ) != 0 ) ) {
						break;
				}
				opts.numLevels++;
			}
		}
	}
}

/*
========================
idImage::KeepIdFormat
========================
*/
void idImage::KeepIdFormat() {
	if ( modernFormat ) {
		modernFormat = false;
		opts.format = FMT_NONE;
		DeriveOpts();
	}
}

/*
========================
R_ImageBackendCallable

The render backend belongs to the main thread. Image code that runs on another thread (the game
thread parsing a material) never reached OpenGL either: its calls had no context and did nothing.
========================
*/
static bool R_ImageBackendCallable( [[maybe_unused]] const char * imageName ) {
	if ( renderBackend == nullptr ) {
		return false;
	}
	if ( renderBackend->IsOwnerThread() ) {
		return true;
	}
#ifdef _DEBUG
	// reported at 1, 2, 4, 8, ... so that a log shows whether it happens and how often
	static idSysInterlockedInteger skipped;
	const int count = skipped.Increment();
	if ( ( count & ( count - 1 ) ) == 0 ) {
		common->Warning( "idImage: %d render backend calls skipped off the main thread, the last for '%s'", count, imageName );
	}
#endif
	return false;
}

/*
========================
idImage::ResolveSampler
========================
*/
samplerDesc_t idImage::ResolveSampler() const {
	samplerDesc_t sampler = {};

	switch ( filter ) {
		case TF_DEFAULT:
			sampler.filter = r_useTrilinearFiltering.GetBool() ? samplerFilter_t::LINEAR_MIP_LINEAR : samplerFilter_t::LINEAR_MIP_NEAREST;
			break;
		case TF_LINEAR:
			sampler.filter = samplerFilter_t::LINEAR;
			break;
		case TF_NEAREST:
			sampler.filter = samplerFilter_t::NEAREST;
			break;
		default:
			common->FatalError( "%s: bad texture filter %d", GetName(), filter );
	}

	// only do aniso filtering on mip mapped images
	sampler.maxAnisotropy = 1.0f;
	if ( filter == TF_DEFAULT ) {
		const int maxAniso = static_cast<int>( renderBackend->Caps().maxAnisotropy );
		sampler.maxAnisotropy = static_cast<float>( Max( 1, Min( r_maxAnisotropicFiltering.GetInteger(), maxAniso ) ) );
	}

	// use a blurring LOD bias in combination with high anisotropy to fix our aliasing grate textures...
	sampler.lodBias = ( usage != TD_FONT ) ? r_lodBias.GetFloat() : 0.0f;

	// set the wrap/clamp modes
	switch ( repeat ) {
		case TR_REPEAT:
			sampler.address = samplerAddress_t::REPEAT;
			break;
		case TR_CLAMP_TO_ZERO:
			sampler.address = samplerAddress_t::BORDER_BLACK;
			break;
		case TR_CLAMP_TO_ZERO_ALPHA:
			sampler.address = samplerAddress_t::BORDER_TRANSPARENT;
			break;
		case TR_CLAMP:
			sampler.address = samplerAddress_t::CLAMP;
			break;
		default:
			common->FatalError( "%s: bad texture repeat %d", GetName(), repeat );
	}
	return sampler;
}

/*
========================
idImage::AllocImage

Every image will pass through this function. Allocates all the necessary MipMap levels for the
Image, but doesn't put anything in them.

This should not be done during normal game-play, if you can avoid it.
========================
*/
void idImage::AllocImage( int firstLevel ) {
	PurgeImage();

	// if we don't have a rendering context, just return after we
	// have filled in the parms.  We must have the values set, or
	// an image match from a shader before the render starts would miss
	// the generated texture
	if ( !R_IsInitialized() || !R_ImageBackendCallable( GetName() ) ) {
		return;
	}

	handle = renderBackend->CreateTexture( opts, role, ResolveSampler(), GetName(), firstLevel );
	streamTailLevel = 0;
	if ( handle != textureHandle_t::NONE ) {
		residentLevel = firstLevel;
		streamTailLevel = firstLevel;
	}
}

/*
========================
idImage::StreamTail

The tail size when the image is streamed, 0 when all its levels load at once.
========================
*/
int idImage::StreamTail() const {
	if ( !r_texStreaming.GetBool() || generatorFunction != NULL || cubeFiles != CF_2D || filter != TF_DEFAULT || role != textureRole_t::SAMPLED
		|| !R_MaterialMapUsage( usage ) ) {
		return 0;
	}
	return image_streamTail.GetInteger();
}

/*
========================
idImage::AllocImage
========================
*/
void idImage::AllocImage( const idImageOpts &imgOpts, textureFilter_t tf, textureRepeat_t tr ) {
	filter = tf;
	repeat = tr;
	opts = imgOpts;
	DeriveOpts();
	AllocImage();
}

/*
========================
idImage::PurgeImage
========================
*/
void idImage::PurgeImage() {
	if ( !R_ImageBackendCallable( GetName() ) ) {
		// off the main thread the texture leaks, as its OpenGL name did; its streaming state is the main thread's
		handle = textureHandle_t::NONE;
		if ( renderBackend != nullptr ) {
			return;
		}
	}
	// a request or bake in flight comes back to another generation and is dropped
	streamGeneration++;
	streamPending = false;
	streamFailed = false;
	baking = false;
	residentLevel = 0;
	if ( globalImages->streamer != nullptr ) {
		globalImages->streamer->Cancel( this );
	}
	if ( handle != textureHandle_t::NONE ) {
		renderBackend->DestroyTexture( handle );
		handle = textureHandle_t::NONE;
	}
}

/*
========================
idImage::Resize
========================
*/
void idImage::Resize( int width, int height ) {
	if ( opts.width == width && opts.height == height ) {
		return;
	}
	opts.width = width;
	opts.height = height;
	AllocImage();
}

/*
========================
idImage::SubImageUpload
========================
*/
void idImage::SubImageUpload( int mipLevel, int z, int width, int height, const void * pic, int pixelPitch ) const {
	assert( mipLevel >= 0 && width >= 0 && height >= 0 && mipLevel < opts.numLevels );

	if ( handle == textureHandle_t::NONE || !R_ImageBackendCallable( GetName() ) ) {
		return;
	}
	renderBackend->UploadTexture( handle, mipLevel, z, width, height, pic, pixelPitch );
}

/*
================
GenerateImage
================
*/
void idImage::GenerateImage( const byte *pic, int width, int height, textureFilter_t filterParm, textureRepeat_t repeatParm, textureUsage_t usageParm ) {
	PurgeImage();

	filter = filterParm;
	repeat = repeatParm;
	usage = usageParm;
	cubeFiles = CF_2D;

	opts.textureType = TT_2D;
	opts.width = width;
	opts.height = height;
	opts.numLevels = 0;
	DeriveOpts();

	// if we don't have a rendering context, just return after we
	// have filled in the parms.  We must have the values set, or
	// an image match from a shader before the render starts would miss
	// the generated texture
	if ( !R_IsInitialized() ) {
		return;
	}

	idBinaryImage im( GetName() );
	im.Load2DFromMemory( width, height, pic, opts.numLevels, opts.format, opts.colorFormat, opts.gammaMips );

	AllocImage();

	for ( int i = 0; i < im.NumImages(); i++ ) {
		const bimageImage_t & img = im.GetImageHeader( i );
		const byte * data = im.GetImageData( i );
		SubImageUpload( img.level, img.destZ, img.width, img.height, data );
	}
}

/*
====================
GenerateCubeImage

Non-square cube sides are not allowed
====================
*/
void idImage::GenerateCubeImage( const byte *pic[6], int size, textureFilter_t filterParm, textureUsage_t usageParm ) {
	PurgeImage();

	filter = filterParm;
	repeat = TR_CLAMP;
	usage = usageParm;
	cubeFiles = CF_NATIVE;

	opts.textureType = TT_CUBIC;
	opts.width = size;
	opts.height = size;
	opts.numLevels = 0;
	DeriveOpts();

	// if we don't have a rendering context, just return after we
	// have filled in the parms.  We must have the values set, or
	// an image match from a shader before the render starts would miss
	// the generated texture
	if ( !R_IsInitialized() ) {
		return;
	}

	idBinaryImage im( GetName() );
	im.LoadCubeFromMemory( size, pic, opts.numLevels, opts.format, opts.gammaMips );

	AllocImage();

	for ( int i = 0; i < im.NumImages(); i++ ) {
		const bimageImage_t & img = im.GetImageHeader( i );
		const byte * data = im.GetImageData( i );
		SubImageUpload( img.level, img.destZ, img.width, img.height, data );
	}
}

/*
===============
GetGeneratedName

name contains GetName() upon entry
===============
*/
 void idImage::GetGeneratedName( idStr &_name, const textureUsage_t &_usage, const cubeFiles_t &_cube ) {
	idStrStatic< 64 > extension;

	_name.ExtractFileExtension( extension );
	_name.StripFileExtension();

	_name += va( "#__%02d%02d", (int)_usage, (int)_cube );
	if ( extension.Length() > 0 ) {
		_name.SetFileExtension( extension );
	}
}


/*
===============
ActuallyLoadImage

Absolutely every image goes through this path
On exit, the idImage will have a texture of the render backend that can be bound
===============
*/
void idImage::ActuallyLoadImage() {

	// if we don't have a rendering context yet, just return
	if ( !R_IsInitialized() ) {
		return;
	}
	loadMark = globalImages->LoadMark();

	// this is the ONLY place generatorFunction will ever be called
	if ( generatorFunction ) {
		generatorFunction( this );
		return;
	}

	if ( com_productionMode.GetInteger() != 0 ) {
		sourceFileTime = FILE_NOT_FOUND_TIMESTAMP;
		if ( cubeFiles != CF_2D ) {
			opts.textureType = TT_CUBIC;
			repeat = TR_CLAMP;
		}
	} else {
		if ( cubeFiles != CF_2D ) {
			opts.textureType = TT_CUBIC;
			repeat = TR_CLAMP;
			R_LoadCubeImages( GetName(), cubeFiles, NULL, NULL, &sourceFileTime );
		} else {
			opts.textureType = TT_2D;
			R_LoadImageProgram( GetName(), NULL, NULL, NULL, &sourceFileTime, &usage );
		}
	}

	// plan D: only an image with a source gets the new formats; a retail .bimage is taken as it is
	const bool hasSource = sourceFileTime != FILE_NOT_FOUND_TIMESTAMP && sourceFileTime != 0;
	modernFormat = image_modernFormats.GetBool() && hasSource && cubeFiles == CF_2D && R_MaterialMapUsage( usage );
	if ( opts.format != FMT_NONE && IsModernBlockFormat( opts.format ) != modernFormat ) {
		opts.format = FMT_NONE; // reloadImages after the cvar changed
	}

	// Figure out opts.colorFormat and opts.format so we can make sure the binary image is up to date
	DeriveOpts();

	idStrStatic< MAX_OSPATH > generatedName = GetName();
	GetGeneratedName( generatedName, usage, cubeFiles );

	const int streamTail = StreamTail();
	idBinaryImage im( generatedName );
	binaryFileTime = im.LoadFromGeneratedFile( sourceFileTime, streamTail );

	// BFHACK, do not want to tweak on buildgame so catch these images here
	if ( binaryFileTime == FILE_NOT_FOUND_TIMESTAMP && fileSystem->UsingResourceFiles() ) {
		int c = 1;
		while ( c-- > 0 ) {
			if ( generatedName.Find( "guis/assets/white#__0000", false ) >= 0 ) {
				generatedName.Replace( "white#__0000", "white#__0200" );
				im.SetName( generatedName );
				binaryFileTime = im.LoadFromGeneratedFile( sourceFileTime, streamTail );
				break;
			}
			if ( generatedName.Find( "guis/assets/white#__0100", false ) >= 0 ) {
				generatedName.Replace( "white#__0100", "white#__0200" );
				im.SetName( generatedName );
				binaryFileTime = im.LoadFromGeneratedFile( sourceFileTime, streamTail );
				break;
			}
			if ( generatedName.Find( "textures/black#__0100", false ) >= 0 ) {
				generatedName.Replace( "black#__0100", "black#__0200" );
				im.SetName( generatedName );
				binaryFileTime = im.LoadFromGeneratedFile( sourceFileTime, streamTail );
				break;
			}
			if ( generatedName.Find( "textures/decals/bulletglass1_d#__0100", false ) >= 0 ) {
				generatedName.Replace( "bulletglass1_d#__0100", "bulletglass1_d#__0200" );
				im.SetName( generatedName );
				binaryFileTime = im.LoadFromGeneratedFile( sourceFileTime, streamTail );
				break;
			}
			if ( generatedName.Find( "models/monsters/skeleton/skeleton01_d#__1000", false ) >= 0 ) {
				generatedName.Replace( "skeleton01_d#__1000", "skeleton01_d#__0100" );
				im.SetName( generatedName );
				binaryFileTime = im.LoadFromGeneratedFile( sourceFileTime, streamTail );
				break;
			}
		}
	}
	const bimageFile_t & header = im.GetFileHeader();
	if ( binaryFileTime != FILE_NOT_FOUND_TIMESTAMP && !R_WholeBlocks( header.width, header.height ) ) {
		KeepIdFormat();
	}
	bool levelsInFile = false;	// im holds only the tail, the rest is read from the file

	if ( ( fileSystem->InProductionMode() && binaryFileTime != FILE_NOT_FOUND_TIMESTAMP ) || ( ( binaryFileTime != FILE_NOT_FOUND_TIMESTAMP )
		&& ( header.colorFormat == opts.colorFormat )
		&& ( header.format == opts.format )
		&& ( header.textureType == opts.textureType )
		) ) {
		opts.width = header.width;
		opts.height = header.height;
		opts.numLevels = header.numLevels;
		opts.colorFormat = (textureColor_t)header.colorFormat;
		opts.format = (textureFormat_t)header.format;
		opts.textureType = (textureType_t)header.textureType;
		levelsInFile = im.FirstLevel() > 0;
		if ( cvarSystem->GetCVarBool( "fs_buildresources" ) ) {
			// for resource gathering write this image to the preload file for this map
			fileSystem->AddImagePreload( GetName(), filter, repeat, usage, cubeFiles );
		}
	} else {
		if ( cubeFiles != CF_2D ) {
			int size;
			byte * pics[6];

			if ( !R_LoadCubeImages( GetName(), cubeFiles, pics, &size, &sourceFileTime ) || size == 0 ) {
				idLib::Warning( "Couldn't load cube image: %s", GetName() );
				return;
			}

			opts.textureType = TT_CUBIC;
			repeat = TR_CLAMP;
			opts.width = size;
			opts.height = size;
			opts.numLevels = 0;
			DeriveOpts();
			im.LoadCubeFromMemory( size, (const byte **)pics, opts.numLevels, opts.format, opts.gammaMips );
			repeat = TR_CLAMP;

			for ( int i = 0; i < 6; i++ ) {
				if ( pics[i] ) {
					Mem_Free( pics[i] );
				}
			}
		} else {
			int width, height;
			byte * pic;

			// load the full specification, and perform any image program calculations
			R_LoadImageProgram( GetName(), &pic, &width, &height, &sourceFileTime, &usage );

			if ( pic == NULL ) {
				idLib::Warning( "Couldn't load image: %s : %s", GetName(), generatedName.c_str() );
				// create a default so it doesn't get continuously reloaded
				opts.width = 8;
				opts.height = 8;
				opts.numLevels = 1;
				DeriveOpts();
				AllocImage();
				
				// clear the data so it's not left uninitialized
				idTempArray<byte> clear( opts.width * opts.height * 4 );
				memset( clear.Ptr(), 0, clear.Size() );
				for ( int level = 0; level < opts.numLevels; level++ ) {
					SubImageUpload( level, 0, opts.width >> level, opts.height >> level, clear.Ptr() );
				}

				return;
			}

			if ( !R_WholeBlocks( width, height ) ) {
				KeepIdFormat();
			}
			opts.width = width;
			opts.height = height;
			opts.numLevels = 0;
			DeriveOpts();
			if ( BakesInBackground() ) {
				StartBake( im.GetName(), pic );
				return;
			}
			im.Load2DFromMemory( opts.width, opts.height, pic, opts.numLevels, opts.format, opts.colorFormat, opts.gammaMips );

			Mem_Free( pic );
		}
		binaryFileTime = im.WriteGeneratedFile( sourceFileTime );
	}

	const int tailLevel = levelsInFile ? im.FirstLevel() : ( streamTail > 0 ? R_TailLevel( opts.width, opts.height, opts.numLevels, streamTail ) : 0 );
	AllocImage( tailLevel );

	for ( int i = 0; i < im.NumImages(); i++ ) {
		const bimageImage_t & img = im.GetImageHeader( i );
		if ( img.level >= tailLevel ) {
			SubImageUpload( img.level, img.destZ, img.width, img.height, im.GetImageData( i ) );
		}
	}
	// the levels above the tail come when the texture is used (Touch); a rebaked image has them at hand
	streamName = im.GetName();
	LocateStreamLevels( levelsInFile ? &im : nullptr, streamTail );
	if ( tailLevel > 0 && !levelsInFile && !r_texStreamingHold.GetBool() ) {
		RaiseLevels( &im );
	}
}

/*
===============
Touch

Plan D: a texture with its tail only asks for the rest when a frame uses it
===============
*/
void idImage::Touch( bool view, int level ) {
	// what the first view after a load draws is waited for, as under the loading screen, even when the
	// scene's records asked for it first
	const bool firstView = view && globalImages->firstView;
	const bool wait = firstView || ( view && globalImages->streamWait );
	if ( streamTailLevel > 0 ) {
		const int frame = globalImages->streamFrame;
		const int window = frame / STREAM_WINDOW_FRAMES;
		int & finest = usedLevel[window & 1];
		finest = ( usedWindow[window & 1] == window ) ? Min( finest, level ) : level;
		usedWindow[window & 1] = window;
		usedFrame = frame;
	}
	if ( baking || streamFailed || level >= residentLevel || ( streamPending && !wait ) || handle == textureHandle_t::NONE
		|| r_texStreamingHold.GetBool() ) {
		return;
	}
	if ( r_texStreamingSync.GetBool() || streamPath.IsEmpty() || globalImages->streamer == nullptr || wait ) {
		if ( streamPending ) {
			streamGeneration++;
			streamPending = false;
			globalImages->streamer->Cancel( this );
		}
		globalImages->firstViewRaised += firstView ? 1 : 0;
		RaiseLevels( nullptr, level );
		return;
	}
	auto request = std::make_unique<imageStreamRequest_t>();
	request->image = this;
	request->generation = streamGeneration;
	request->osPath = streamPath;
	for ( int i = 0; i < streamPlaces.Num(); i++ ) {
		if ( streamPlaces[i].level >= level && streamPlaces[i].level < residentLevel ) {
			request->reads.push_back( { streamPlaces[i], {} } );
		}
	}
	streamPending = true;
	globalImages->streamer->Request( std::move( request ) );
}

/*
===============
NeededLevel

Plan D's metric: the sampler reads from log2 of the texels a pixel spans plus the LOD biases, a negative one
nearer; anisotropic filtering and the traced cone read no finer than the span says (R_TriTexDensity)
===============
*/
int idImage::NeededLevel( float span, float viewLodBias ) const {
	const int level = R_SpanLevel( span, opts.width, opts.height, opts.numLevels, Min( 0.0f, r_lodBias.GetFloat() ) + Min( 0.0f, viewLodBias ) );
	return Min( level + globalImages->streamBias, Max( 0, opts.numLevels - 1 ) );
}

/*
===============
LevelBytes
===============
*/
uint64 idImage::LevelBytes( int first ) const {
	const bool block = IsBlockFormat( opts.format );
	uint64 bytes = 0;
	for ( int level = Max( 0, first ); level < opts.numLevels; level++ ) {
		const uint64 width = Max( 1, opts.width >> level );
		const uint64 height = Max( 1, opts.height >> level );
		const uint64 pixels = block ? ( ( width + 3 ) & ~3ull ) * ( ( height + 3 ) & ~3ull ) : width * height;
		bytes += pixels * BitsForFormat( opts.format ) / 8;
	}
	return bytes;
}

/*
===============
RecentLevel

The finest level the frames of the last two windows asked for; the tail when none did
===============
*/
int idImage::RecentLevel() const {
	const int window = globalImages->streamFrame / STREAM_WINDOW_FRAMES;
	int level = streamTailLevel;
	for ( int i = 0; i < 2; i++ ) {
		if ( usedWindow[i] >= window - 1 ) {
			level = Min( level, usedLevel[i] );
		}
	}
	return level;
}

/*
===============
LowerLevels

Plan D, S4: the levels finer than level go; the GPU copies the rest, nothing is read again
===============
*/
void idImage::LowerLevels( int level ) {
	level = Min( level, streamTailLevel );
	if ( handle == textureHandle_t::NONE || baking || level <= residentLevel ) {
		return;
	}
	// a read in flight would come back for levels the texture no longer borders
	if ( streamPending ) {
		streamGeneration++;
		streamPending = false;
		globalImages->streamer->Cancel( this );
	}
	if ( SetBackendLevels( level ) ) {
		residentLevel = level;
		globalImages->debugLowered++;
	}
}

// on the streamer's thread
static void R_BakeJob( imageBakeJob_t & job ) {
	job.baked = std::make_unique<idBinaryImage>( job.name.c_str() );
	textureFormat_t format = job.format;
	textureColor_t colorFormat = job.colorFormat;
	job.baked->Load2DFromMemory( job.width, job.height, job.pic, job.numLevels, format, colorFormat, job.gammaMips );
	assert( format == job.format && colorFormat == job.colorFormat ); // the new formats keep theirs
	Mem_Free( job.pic );
	job.pic = nullptr;
}

/*
===============
BakesInBackground

The new formats of an image with a source bake on the streamer's thread, unless frames must repeat
===============
*/
bool idImage::BakesInBackground() const {
	return modernFormat && IsModernBlockFormat( opts.format ) && opts.numLevels > 1 && StreamTail() > 0 && !r_texStreamingSync.GetBool()
		&& globalImages->streamer != nullptr && R_IsInitialized() && R_ImageBackendCallable( GetName() );
}

/*
===============
StartBake

Until the bake is done the texture holds its last level, the source's average colour
===============
*/
void idImage::StartBake( const char * generatedName, byte * pic ) {
	const int last = opts.numLevels - 1;
	const int width = Max( 1, opts.width >> last );
	const int height = Max( 1, opts.height >> last );
	uint64 sum[4] = {};
	const int64 pixels = static_cast<int64>( opts.width ) * opts.height;
	for ( int64 i = 0; i < pixels; i++ ) {
		for ( int c = 0; c < 4; c++ ) {
			sum[c] += pic[i * 4 + c];
		}
	}
	std::vector<byte> flat( static_cast<size_t>( width ) * height * 4 );
	for ( size_t i = 0; i < flat.size(); i++ ) {
		flat[i] = static_cast<byte>( sum[i & 3] / static_cast<uint64>( Max<int64>( 1, pixels ) ) );
	}
	idBinaryImage tail( generatedName );
	textureFormat_t format = opts.format;
	textureColor_t colorFormat = opts.colorFormat;
	tail.Load2DFromMemory( width, height, flat.data(), 1, format, colorFormat, opts.gammaMips );
	AllocImage( last );
	streamName = generatedName;
	streamPath.Clear();
	streamPlaces.Clear();
	if ( handle == textureHandle_t::NONE ) {
		Mem_Free( pic );
		return;
	}
	SubImageUpload( last, 0, width, height, tail.GetImageData( 0 ) );
	auto job = std::make_unique<imageBakeJob_t>();
	job->image = this;
	job->generation = streamGeneration;
	job->name = generatedName;
	job->width = opts.width;
	job->height = opts.height;
	job->numLevels = opts.numLevels;
	job->format = opts.format;
	job->colorFormat = opts.colorFormat;
	job->gammaMips = opts.gammaMips;
	job->pic = pic;
	job->run = R_BakeJob;
	baking = true;
	globalImages->streamer->Bake( std::move( job ) );
}

/*
===============
ApplyBaked

The bake is done: the main thread writes the generated file and uploads every level. From then on the image
streams as one loaded from that file: its tail stays, the levels above it are read again.
===============
*/
void idImage::ApplyBaked( imageBakeJob_t & job ) {
	if ( job.generation != streamGeneration || !baking ) {
		return;
	}
	baking = false;
	binaryFileTime = job.baked->WriteGeneratedFile( sourceFileTime );
	if ( handle == textureHandle_t::NONE ) {
		return;
	}
	const int streamTail = StreamTail();
	streamTailLevel = ( streamTail > 0 ) ? R_TailLevel( opts.width, opts.height, opts.numLevels, streamTail ) : 0;
	LocateStreamLevels( nullptr, streamTail );
	if ( !SetBackendLevels( 0 ) ) {
		return;
	}
	residentLevel = 0;
	for ( int i = 0; i < job.baked->NumImages(); i++ ) {
		const bimageImage_t & img = job.baked->GetImageHeader( i );
		SubImageUpload( img.level, img.destZ, img.width, img.height, job.baked->GetImageData( i ) );
	}
}

/*
===============
ApplyStreamed

The levels the streaming thread read, on the main thread
===============
*/
void idImage::ApplyStreamed( imageStreamRequest_t & request ) {
	if ( request.generation != streamGeneration ) {
		return;
	}
	streamPending = false;
	int first = residentLevel;
	for ( const imageStreamRead_t & r : request.reads ) {
		first = Min( first, r.place.level );
	}
	if ( !request.ok ) {
		idLib::Warning( "%s: the streaming thread could not read %s", GetName(), request.osPath.c_str() );
		RaiseLevels( nullptr, first );
		return;
	}
	if ( handle == textureHandle_t::NONE || first >= residentLevel ) {
		return;
	}
	const int tailLevel = residentLevel;
	if ( !SetBackendLevels( first ) ) {
		return;
	}
	residentLevel = first;
	globalImages->debugRaised++;
	globalImages->frameUploadBytes += LevelBytes( first ) - LevelBytes( tailLevel );
	for ( const imageStreamRead_t & r : request.reads ) {
		if ( r.place.level < tailLevel ) {
			SubImageUpload( r.place.level, 0, r.place.width, r.place.height, r.data.data() );
		}
	}
}

/*
===============
LocateStreamLevels

Where the streaming thread reads the levels above the tail: in the file loaded, or with NULL in the one just
written, whose headers are read again
===============
*/
void idImage::LocateStreamLevels( const idBinaryImage * loaded, int streamTail ) {
	streamPath.Clear();
	streamPlaces.Clear();
	if ( streamTailLevel <= 0 || handle == textureHandle_t::NONE ) {
		return;
	}
	idBinaryImage written( streamName );
	if ( loaded == nullptr ) {
		if ( binaryFileTime == FILE_NOT_FOUND_TIMESTAMP || written.LoadFromGeneratedFile( sourceFileTime, streamTail, streamTailLevel ) == FILE_NOT_FOUND_TIMESTAMP ) {
			return;
		}
		loaded = &written;
	}
	if ( !loaded->Located() ) {
		return;
	}
	streamPath = loaded->OsPath();
	for ( int i = 0; i < loaded->Places().Num(); i++ ) {
		if ( loaded->Places()[i].level < streamTailLevel ) {
			streamPlaces.Append( loaded->Places()[i] );
		}
	}
}

/*
===============
SetBackendLevels
===============
*/
bool idImage::SetBackendLevels( int first ) {
	const uint64 start = Sys_Microseconds();
	const bool changed = renderBackend->SetTextureLevels( handle, first );
	globalImages->frameLevelsMicroseconds += Sys_Microseconds() - start;
	return changed;
}

/*
===============
RaiseLevels

The levels from level on at once on the main thread, from memory or, with NULL, from the generated file
===============
*/
void idImage::RaiseLevels( const idBinaryImage * inMemory, int level ) {
	if ( handle == textureHandle_t::NONE || level >= residentLevel ) {
		return;
	}
	// r_texStreamingDebug's time of the frame
	struct spent_t {
		uint64 start = Sys_Microseconds();
		~spent_t() {
			const uint64 spent = Sys_Microseconds() - start;
			globalImages->frameStreamMicroseconds += spent;
			globalImages->frameAtOnceMicroseconds += spent;
		}
	} spent;
	idBinaryImage upper( streamName );
	const idBinaryImage * source = inMemory;
	if ( source == nullptr ) {
		// the file's levels larger than level's are skipped
		const int largest = ( level > 0 ) ? Max( 1, Max( opts.width >> level, opts.height >> level ) ) : 0;
		if ( upper.LoadFromGeneratedFile( sourceFileTime, largest, residentLevel ) == FILE_NOT_FOUND_TIMESTAMP ) {
			idLib::Warning( "%s: the levels above the tail could not be read", GetName() );
			streamFailed = true;
			return;
		}
		source = &upper;
	}
	const int tailLevel = residentLevel;
	if ( !SetBackendLevels( level ) ) {
		return;
	}
	residentLevel = level;
	globalImages->debugRaised++;
	globalImages->frameUploadBytes += LevelBytes( level ) - LevelBytes( tailLevel );
	for ( int i = 0; i < source->NumImages(); i++ ) {
		const bimageImage_t & img = source->GetImageHeader( i );
		if ( img.level >= level && img.level < tailLevel ) {
			SubImageUpload( img.level, img.destZ, img.width, img.height, source->GetImageData( i ) );
		}
	}
}

/*
==============
Bind

Binds as a 2D or as a cube texture; a slot keeps one of each
==============
*/
void idImage::Bind( int slot ) {

	RENDERLOG_PRINTF( "idImage::Bind( %s, %i )\n", GetName(), slot );

	// load the image if necessary (FIXME: not SMP safe!)
	if ( !IsLoaded() ) {
		// load the image on demand here, which isn't our normal game operating mode
		ActuallyLoadImage();
	}

	assert( slot >= 0 && slot < MAX_TEXTURE_SLOTS );

	// an image that could not be loaded leaves the slot as it is
	if ( handle == textureHandle_t::NONE ) {
		return;
	}
	Touch( true, NeededLevel( backEnd.texSpan, renderBackend->GetTextureLodBias() ) );

	// bind the texture
	if ( opts.textureType == TT_2D ) {
		renderBackend->BindTexture( slot, textureKind_t::TEX_2D, handle );
	} else if ( opts.textureType == TT_CUBIC ) {
		renderBackend->BindTexture( slot, textureKind_t::TEX_CUBE, handle );
	}
}

/*
====================
CopyFramebuffer
====================
*/
void idImage::CopyFramebuffer( int x, int y, int imageWidth, int imageHeight ) {
	assert( role == textureRole_t::COLOR_COPY );

	if ( handle != textureHandle_t::NONE ) {
		renderBackend->CopyOutputToTexture( handle, x, y, imageWidth, imageHeight );
	}
	opts.width = imageWidth;
	opts.height = imageHeight;

	backEnd.pc.c_copyFrameBuffer++;
}

/*
====================
CopyDepthbuffer
====================
*/
void idImage::CopyDepthbuffer( int x, int y, int imageWidth, int imageHeight ) {
	assert( role == textureRole_t::DEPTH_COPY );

	if ( handle != textureHandle_t::NONE ) {
		renderBackend->CopyDepthToTexture( handle, x, y, imageWidth, imageHeight );
	}
	opts.width = imageWidth;
	opts.height = imageHeight;

	backEnd.pc.c_copyFrameBuffer++;
}

/*
=============
RB_UploadScratchImage
=============
*/
void idImage::UploadScratch( const byte * data, int cols, int rows ) {
	if ( opts.textureType != TT_2D || usage != TD_LOOKUP_TABLE_RGBA ) {
		GenerateImage( data, cols, rows, TF_LINEAR, TR_REPEAT, TD_LOOKUP_TABLE_RGBA );
		return;
	}
	if ( opts.width != cols || opts.height != rows ) {
		opts.width = cols;
		opts.height = rows;
		AllocImage();
	}
	SetSamplerState( TF_LINEAR, TR_REPEAT );
	SubImageUpload( 0, 0, opts.width, opts.height, data );
}

/*
==================
StorageSize
==================
*/
int idImage::StorageSize() const {

	if ( !IsLoaded() ) {
		return 0;
	}
	int baseSize = opts.width * opts.height;
	if ( opts.numLevels > 1 ) {
		baseSize *= 4;
		baseSize /= 3;
	}
	baseSize *= BitsForFormat( opts.format );
	baseSize /= 8;
	return baseSize;
}

/*
==================
Print
==================
*/
void idImage::Print() const {
	if ( generatorFunction ) {
		common->Printf( "F" );
	} else {
		common->Printf( " " );
	}

	switch ( opts.textureType ) {
		case TT_2D:
			common->Printf( " " );
			break;
		case TT_CUBIC:
			common->Printf( "C" );
			break;
		default:
			common->Printf( "<BAD TYPE:%i>", opts.textureType );
			break;
	}

	common->Printf( "%4i %4i ",	opts.width, opts.height );

	switch ( opts.format ) {
#define NAME_FORMAT( x ) case FMT_##x: common->Printf( "%-6s ", #x ); break;
		NAME_FORMAT( NONE );
		NAME_FORMAT( RGBA8 );
		NAME_FORMAT( XRGB8 );
		NAME_FORMAT( RGB565 );
		NAME_FORMAT( L8A8 );
		NAME_FORMAT( ALPHA );
		NAME_FORMAT( LUM8 );
		NAME_FORMAT( INT8 );
		NAME_FORMAT( DXT1 );
		NAME_FORMAT( DXT5 );
		NAME_FORMAT( DEPTH );
		NAME_FORMAT( X16 );
		NAME_FORMAT( Y16_X16 );
		NAME_FORMAT( BC4 );
		NAME_FORMAT( BC5 );
		NAME_FORMAT( BC6H );
		NAME_FORMAT( BC7 );
		default:
			common->Printf( "<%3i>", opts.format );
			break;
	}

	switch( filter ) {
		case TF_DEFAULT:
			common->Printf( "mip  " );
			break;
		case TF_LINEAR:
			common->Printf( "linr " );
			break;
		case TF_NEAREST:
			common->Printf( "nrst " );
			break;
		default:
			common->Printf( "<BAD FILTER:%i>", filter );
			break;
	}

	switch ( repeat ) {
		case TR_REPEAT:
			common->Printf( "rept " );
			break;
		case TR_CLAMP_TO_ZERO:
			common->Printf( "zero " );
			break;
		case TR_CLAMP_TO_ZERO_ALPHA:
			common->Printf( "azro " );
			break;
		case TR_CLAMP:
			common->Printf( "clmp " );
			break;
		default:
			common->Printf( "<BAD REPEAT:%i>", repeat );
			break;
	}

	common->Printf( "%4ik ", StorageSize() / 1024 );

	// plan D: the first level held, the one recent frames asked for, the count
	if ( streamTailLevel > 0 ) {
		common->Printf( "%2i/%2i/%2i ", residentLevel, RecentLevel(), opts.numLevels );
	} else {
		common->Printf( "         " );
	}

	common->Printf( " %s\n", GetName() );
}

/*
===============
idImage::Reload
===============
*/
void idImage::Reload( bool force ) {
	// always regenerate functional images
	if ( generatorFunction ) {
		common->DPrintf( "regenerating %s.\n", GetName() );
		generatorFunction( this );
		return;
	}

	// check file times
	if ( !force ) {
		ID_TIME_T current;
		if ( cubeFiles != CF_2D ) {
			R_LoadCubeImages( imgName, cubeFiles, NULL, NULL, &current );
		} else {
			// get the current values
			R_LoadImageProgram( imgName, NULL, NULL, NULL, &current );
		}
		if ( current <= sourceFileTime ) {
			return;
		}
	}

	common->DPrintf( "reloading %s.\n", GetName() );

	PurgeImage();

	// Load is from the front end, so the back end must be synced
	ActuallyLoadImage();
}

/*
========================
idImage::SetSamplerState
========================
*/
void idImage::SetSamplerState( textureFilter_t tf, textureRepeat_t tr ) {
	if ( tf == filter && tr == repeat ) {
		return;
	}
	filter = tf;
	repeat = tr;
	if ( handle != textureHandle_t::NONE && R_ImageBackendCallable( GetName() ) ) {
		renderBackend->SetTextureSampler( handle, ResolveSampler() );
	}
}

/*
========================
idImage::UpdateSampler

Does not go through Bind: the backend reaches the texture without the slots of the latch.
========================
*/
void idImage::UpdateSampler() {
	if ( !IsLoaded() ) {
		ActuallyLoadImage();
	}
	if ( handle != textureHandle_t::NONE ) {
		renderBackend->SetTextureSampler( handle, ResolveSampler() );
	}
}
