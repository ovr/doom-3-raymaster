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

/*
====================================================================

IMAGE

idImage have a one to one correspondance with the textures of the render backend.

No texture is ever used that does not have a corresponding idImage.

====================================================================
*/

// How is this texture used?  Determines the storage and color format
typedef enum {
	TD_SPECULAR,			// may be compressed, and always zeros the alpha channel
	TD_DIFFUSE,				// may be compressed
	TD_DEFAULT,				// generic RGBA texture (particles, etc...)
	TD_BUMP,				// may be compressed with 8 bit lookup
	TD_FONT,				// Font image
	TD_LIGHT,				// Light image
	TD_LOOKUP_TABLE_MONO,	// Mono lookup table (including alpha)
	TD_LOOKUP_TABLE_ALPHA,	// Alpha lookup table with a white color channel
	TD_LOOKUP_TABLE_RGB1,	// RGB lookup table with a solid white alpha
	TD_LOOKUP_TABLE_RGBA,	// RGBA lookup table
	TD_COVERAGE,			// coverage map for fill depth pass when YCoCG is used
	TD_DEPTH,				// depth buffer copy for motion blur
	TD_MASK,				// a material's roughness, metalness, occlusion or height: grey, read from green
} textureUsage_t;

typedef enum {
	CF_2D,			// not a cube map
	CF_NATIVE,		// _px, _nx, _py, etc, directly sent to GL
	CF_CAMERA		// _forward, _back, etc, rotated and flipped as needed before sending to GL
} cubeFiles_t;

#include "RenderBackendTypes.h"
#include "ImageOpts.h"
#include "BinaryImage.h"

#define	MAX_IMAGE_NAME	256

struct imageStreamRequest_t;
struct imageBakeJob_t;
class idImageStreamer;

class idImage {
public:
				idImage( const char * name );

	const char *	GetName() const { return imgName; }

	// Makes this image what the draws that follow sample on the slot, as a 2D or a cube texture.
	// May perform file loading if the image was not preloaded; binds nothing when that fails.
	void		Bind( int slot );

	// Should be called at least once
	void		SetSamplerState( textureFilter_t tf, textureRepeat_t tr );

	// used by callback functions to specify the actual data
	// data goes from the bottom to the top line of the image
	// FIXME: should we implement cinematics this way, instead of with explicit calls?
	void		GenerateImage( const byte *pic, int width, int height, 
					   textureFilter_t filter, textureRepeat_t repeat, textureUsage_t usage );
	void		GenerateCubeImage( const byte *pic[6], int size, 
						textureFilter_t filter, textureUsage_t usage );

	void		CopyFramebuffer( int x, int y, int width, int height );
	void		CopyDepthbuffer( int x, int y, int width, int height );

	void		UploadScratch( const byte *pic, int width, int height );

	// estimates size of the texture based on dimensions and storage type
	int			StorageSize() const;

	// print a one line summary of the image
	void		Print() const;

	// check for changed timestamp on disk and reload if necessary
	void		Reload( bool force );

	void		AddReference()				{ refCount++; };

	void		MakeDefault();	// fill with a grid pattern

	const idImageOpts &	GetOpts() const { return opts; }
	int			GetUploadWidth() const { return opts.width; }
	int			GetUploadHeight() const { return opts.height; }

	void		ActuallyLoadImage();

	void		AllocImage( const idImageOpts &imgOpts, textureFilter_t filter, textureRepeat_t repeat );

	// Destroys the texture, but leaves the structure so it can be reloaded
	// or resized.
	void		PurgeImage();

	// Uploads one level: destZ is 0 for 2D textures and 0 - 5 for cube maps. The data is in the
	// format of the image (bytes in RGBA order, or DXT blocks). pixelPitch is the row length of
	// the source in pixels when it is wider than the level.
	void		SubImageUpload( int mipLevel, int destZ,
								int width, int height, const void * data,
								int pixelPitch = 0 ) const;

	// some scratch images are dynamically resized based on the display window size.  This 
	// simply purges the image and recreates it if the sizes are different, so it should not be 
	// done under any normal circumstances, and probably not at all on consoles.
	void		Resize( int width, int height );

	bool		IsCompressed() const { return IsBlockFormat( opts.format ); }

	bool		IsLoaded() const { return handle != textureHandle_t::NONE; }
	// its file was not found: the default image stands in for it
	bool		IsDefaulted() const { return defaulted; }
	// of the newest source file it was made from; 0 or FILE_NOT_FOUND_TIMESTAMP for one without a source
	ID_TIME_T	GetSourceFileTime() const { return sourceFileTime; }
	textureHandle_t	Handle() const { return handle; }	// changes when the image is purged and loaded again

	// Filtering and addressing from filter, repeat and usage: the only reader of
	// r_useTrilinearFiltering, r_maxAnisotropicFiltering and r_lodBias.
	samplerDesc_t	ResolveSampler() const;

	// Sends ResolveSampler() to the texture again after one of its cvars changed; loads the image if needed.
	void		UpdateSampler();

	// What the texture is for, read by the next AllocImage: a copy target says so before it is created.
	void		SetRole( textureRole_t r ) { role = r; }

	// Plan D: a frame reads the texture from level on; one that holds less asks for the rest. view: a draw binds it.
	void		Touch( bool view, int level );
	// The finest level a read reaches where a pixel spans span texture coordinates (0: unknown, level 0) under
	// the view's LOD bias; a level finer than the sampler's, for the rounding of derivatives.
	int			NeededLevel( float span, float viewLodBias ) const;
	// The bytes of the levels from first on.
	uint64		LevelBytes( int first ) const;
	int			wantGather = 0;	// the front end's: idGpuScene's gather that wanted it last, its entry there
	int			wantIndex = 0;
	int			ResidentLevel() const { return residentLevel; }
	void		ApplyStreamed( imageStreamRequest_t & request );
	void		ApplyBaked( imageBakeJob_t & job );

	static void			GetGeneratedName( idStr &_name, const textureUsage_t &_usage, const cubeFiles_t &_cube );

private:
	friend class idImageManager;

	void				AllocImage( int firstLevel = 0 );
	void				DeriveOpts();
	void				KeepIdFormat();
	int					StreamTail() const;
	void				RaiseLevels( const idBinaryImage * inMemory, int level = 0 );
	void				LowerLevels( int level );
	void				LocateStreamLevels( const idBinaryImage * loaded, int streamTail );
	bool				SetBackendLevels( int first ); // false: the texture kept its levels
	int					RecentLevel() const;
	bool				BakesInBackground() const;
	void				StartBake( const char * generatedName, byte * pic );

	// parameters that define this image
	idStr				imgName;				// game path, including extension (except for cube maps), may be an image program
	cubeFiles_t			cubeFiles;				// If this is a cube map, and if so, what kind
	void				(*generatorFunction)( idImage *image );	// NULL for files
	textureUsage_t		usage;					// Used to determine the type of compression to use
	bool				modernFormat = false;	// image_modernFormats: BC7, BC5 or BC4 for an image with a source
	idImageOpts			opts;					// Parameters that determine the storage method

	// Sampler settings
	textureFilter_t		filter;
	textureRepeat_t		repeat;

	bool				referencedOutsideLevelLoad;
	bool				levelLoadReferenced;	// for determining if it needs to be purged
	bool				defaulted;				// true if the default image was generated because a file couldn't be loaded
	ID_TIME_T			sourceFileTime;			// the most recent of all images used in creation, for reloadImages command
	ID_TIME_T			binaryFileTime;			// the time stamp of the binary file

	int					refCount;				// overall ref count
	int					loadMark = 0;			// idImageManager::loadMark when it was loaded

	textureHandle_t		handle = textureHandle_t::NONE;		// the texture of the render backend
	int					residentLevel = 0;		// the first level the texture holds (r_texStreaming)
	idStr				streamName;				// the generated file the levels above the tail come from
	idStr				streamPath;				// its OS file when that is a plain range, for the streaming thread
	idList<bimageLevelPlace_t>	streamPlaces;	// the levels below the tail in it
	uint32				streamGeneration = 0;	// a new one when the texture goes
	bool				streamPending = false;
	bool				streamFailed = false;	// the generated file could not be read: not asked again until it loads again
	bool				baking = false;			// on the streamer's thread; the texture holds a placeholder
	int					streamTailLevel = 0;	// the level it was created from: what it keeps at least; 0 not streamed
	int					usedFrame = -1000000;	// idImageManager::streamFrame of its last Touch
	int					usedLevel[2] = {};		// the finest level asked in a window of frames, the last two windows
	int					usedWindow[2] = { -2, -2 };
	textureRole_t		role = textureRole_t::SAMPLED;
};

ID_INLINE idImage::idImage( const char * name ) : imgName( name ) {
	generatorFunction = NULL;
	filter = TF_DEFAULT;
	repeat = TR_REPEAT;
	usage = TD_DEFAULT;
	cubeFiles = CF_2D;

	referencedOutsideLevelLoad = false;
	levelLoadReferenced = false;
	defaulted = false;
	sourceFileTime = FILE_NOT_FOUND_TIMESTAMP;
	binaryFileTime = FILE_NOT_FOUND_TIMESTAMP;
	refCount = 0;
}


// Image_export.cpp: the pixels an image is drawn from, its .bimage decoded; RGBA, Mem_Free it
byte *	R_ReadImagePixels( const char * imageName, textureUsage_t usage, int & width, int & height, bool & binary );
// the same as a 32 bit TGA in fs_savepath
bool	R_ExportImage( const char * imageName, textureUsage_t usage, const char * fileName, int & width, int & height, bool & binary );
// false: the image has neither a source nor a .bimage of the usage, R_ReadImagePixels would find nothing
bool	R_ImageHasPixels( const char * imageName, textureUsage_t usage );
// "diffuse", "bump", "specular", "default", "coverage"
bool	R_ImageUsageFromName( const char * name, textureUsage_t & usage );
// reads again the loaded images whose name holds the text and whose source file is newer; how many
int		R_ReloadImage( const char * text );
void	R_ExportImage_f( const idCmdArgs & args );
void	R_ReloadImage_f( const idCmdArgs & args );

// data is RGBA
void	R_WriteTGA( const char *filename, const byte *data, int width, int height, bool flipVertical = false, const char * basePath = "fs_savepath" );
// data is in top-to-bottom raster order unless flipVertical is set



class idImageManager {
public:

	idImageManager() 
	{
		insideLevelLoad = false;
		preloadingMapImages = false;
	}

	void				Init();
	void				Shutdown();

	// If the exact combination of parameters has been asked for already, an existing
	// image will be returned, otherwise a new image will be created.
	// Be careful not to use the same image file with different filter / repeat / etc parameters
	// if possible, because it will cause a second copy to be loaded.
	// If the load fails for any reason, the image will be filled in with the default
	// grid pattern.
	// Will automatically execute image programs if needed.
	idImage *			ImageFromFile( const char *name,
							 textureFilter_t filter, textureRepeat_t repeat, textureUsage_t usage, cubeFiles_t cubeMap = CF_2D );

	// look for a loaded image, whatever the parameters
	idImage *			GetImage( const char *name ) const;

	// The callback will be issued immediately, and later if images are reloaded or vid_restart
	// The callback function should call one of the idImage::Generate* functions to fill in the data
	idImage *			ImageFromFunction( const char *name, void (*generatorFunction)( idImage *image ));

	// scratch images are for internal renderer use.  ScratchImage names should always begin with an underscore
	idImage *			ScratchImage( const char *name, idImageOpts *imgOpts, textureFilter_t filter, textureRepeat_t repeat, textureUsage_t usage );

	// purges all the images before a vid_restart
	void				PurgeAllImages();

	// Images loaded from now on carry the mark, and PurgeMarked frees those again: for a tool that
	// loads images it shows once. A purged image loads again when something binds it.
	void				SetLoadMark( int mark ) { loadMark = mark; }
	[[nodiscard]] int	LoadMark() const { return loadMark; }
	void				PurgeMarked( int mark );

	// reloads all apropriate images after a vid_restart
	void				ReloadImages( bool all );

	// Called only by renderSystem::BeginLevelLoad
	void				BeginLevelLoad();

	// Called only by renderSystem::EndLevelLoad
	void				EndLevelLoad();

	void				Preload( const idPreloadManifest &manifest, const bool & mapPreload );

	// Plan D: hands what the streaming thread read to the backend, at the start of a backend frame
	void				PumpStreaming();
	// What the streamed textures hold against their files' every level, to the console.
	void				PrintStreaming() const;
	// Plan D, S4: past the pool the levels above those the frames need go, then every texture takes a level less.
	void				BalanceStreaming( uint64 start, uint64 microseconds );
	int					streamFrame = 0;			// one more each backend frame
	int					streamBias = 0;				// levels every streamed texture is asked coarser
	int					biasFrame = 0;				// the frame the bias last changed
	uint64				poolBytes = 0;				// 0 no limit
	uint64				heldBytes = 0;				// of the streamed textures' levels, at the last balance
	// r_texStreamingDebug's, of the frames since its last line
	int					debugRaised = 0;
	int					debugLowered = 0;
	uint64				frameUploadBytes = 0;
	uint64				debugUploadMax = 0;
	uint64				frameStreamMicroseconds = 0;
	uint64				debugStreamMax = 0;
	uint64				frameLevelsMicroseconds = 0;	// of it in SetTextureLevels
	uint64				debugLevelsMax = 0;
	uint64				frameAtOnceMicroseconds = 0;	// of it in RaiseLevels, read on the main thread
	uint64				debugAtOnceMax = 0;
	int					debugLastPrint = 0;
	idImageStreamer *	streamer = nullptr;
	bool				firstView = false;			// no 3D view drawn since a level load
	bool				streamWait = false;			// a view's textures are read at once (the editor's previews)
	int					firstViewRaised = 0;
	int					firstViewFrames = 0;

	// Loads unloaded level images
	int					LoadLevelImages( bool pacifier );

	void				PrintMemInfo( MemInfo_t *mi );

	// built-in images
	void CreateIntrinsicImages();
	int					loadMark = 0;
	idImage *			defaultImage;
	idImage *			flatNormalMap;				// 128 128 255 in all pixels
	idImage *			alphaNotchImage;			// 2x1 texture with just 1110 and 1111 with point sampling
	idImage *			whiteImage;					// full of 0xff
	idImage *			blackImage;					// full of 0x00
	idImage *			noFalloffImage;				// all 255, but zero clamped
	idImage *			fogImage;					// increasing alpha is denser fog
	idImage *			fogEnterImage;				// adjust fogImage alpha based on terminator plane
	idImage *			scratchImage;
	idImage *			scratchImage2;
	idImage *			accumImage;
	idImage *			currentRenderImage;				// for SS_POST_PROCESS shaders
	idImage *			currentDepthImage;				// for motion blur
	idImage *			originalCurrentRenderImage;		// currentRenderImage before any changes for stereo rendering

	//--------------------------------------------------------
	
	idImage *			AllocImage( const char *name );
	idImage *			AllocStandaloneImage( const char *name );

	bool				ExcludePreloadImage( const char *name );

	idList<idImage*, TAG_IDLIB_LIST_IMAGE>	images;
	idHashIndex			imageHash;

	bool				insideLevelLoad;			// don't actually load images now
	bool				preloadingMapImages;		// unless this is set
};

extern idImageManager	*globalImages;		// pointer to global list for the rest of the system

/*
====================================================================

IMAGEPROCESS

FIXME: make an "imageBlock" type to hold byte*,width,height?
====================================================================
*/

byte *R_Dropsample( const byte *in, int inwidth, int inheight, int outwidth, int outheight );
byte *R_ResampleTexture( const byte *in, int inwidth, int inheight, int outwidth, int outheight );
byte *R_MipMapWithAlphaSpecularity( const byte *in, int width, int height );
byte *R_MipMapWithGamma( const byte *in, int width, int height );
byte *R_MipMap( const byte *in, int width, int height );

// these operate in-place on the provided pixels
void R_BlendOverTexture( byte *data, int pixelCount, const byte blend[4] );
void R_HorizontalFlip( byte *data, int width, int height );
void R_VerticalFlip( byte *data, int width, int height );
void R_RotatePic( byte *data, int width );

/*
====================================================================

IMAGEFILES

====================================================================
*/

void R_LoadImage( const char *name, byte **pic, int *width, int *height, ID_TIME_T *timestamp, bool makePowerOf2 );
// pic is in top to bottom raster format
bool R_LoadCubeImages( const char *cname, cubeFiles_t extensions, byte *pic[6], int *size, ID_TIME_T *timestamp );

/*
====================================================================

IMAGEPROGRAM

====================================================================
*/

void R_LoadImageProgram( const char *name, byte **pic, int *width, int *height, ID_TIME_T *timestamp, textureUsage_t * usage = NULL );
const char *R_ParsePastImageProgram( idLexer &src );

