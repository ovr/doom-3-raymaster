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
#ifndef __VERTEXCACHE2_H__
#define __VERTEXCACHE2_H__

// twice the vertex memory: an index is 4 bytes, and the frame held 31 MB of 2-byte ones
const int VERTCACHE_INDEX_MEMORY_PER_FRAME = 62 * 1024 * 1024;
const int VERTCACHE_VERTEX_MEMORY_PER_FRAME = 31 * 1024 * 1024;
// The editor draws every skinned model of a map at once: the 256 KB of the game ran out
// at about 70 of them, and that error ends the process.
const int VERTCACHE_JOINT_MEMORY_PER_FRAME = 8 * 1024 * 1024;

// the set the front end writes, the one the back end records and the one the GPU may still draw: Present
// waits only for the frame before the one it shows (r_d3d12FramesInFlight 2)
const int VERTCACHE_NUM_FRAMES = 3;

// The static buffers start with r_staticBufferMB. One written past its end doubles at the next BeginBackEnd,
// up to its capacity, which has to fit in VERTCACHE_OFFSET_MASK; the offsets handed out stay as they are.
const int STATIC_INDEX_CAPACITY = 256 * 1024 * 1024;
const int STATIC_VERTEX_CAPACITY = 256 * 1024 * 1024;

// vertCacheHandle_t packs size, offset, and frame number into 64 bits
typedef uint64 vertCacheHandle_t;
const int VERTCACHE_STATIC = 1;					// in the static set, not the per-frame set
const int VERTCACHE_SIZE_SHIFT = 1;
const int VERTCACHE_SIZE_MASK = 0xfffff;		// in units of VERTCACHE_SIZE_UNIT: 16 megs
const int VERTCACHE_SIZE_UNIT = 16;				// every allocation is a multiple of it
const int VERTCACHE_OFFSET_SHIFT = 21;
const int VERTCACHE_OFFSET_MASK = 0xfffffff;	// bytes: 256 megs
const int VERTCACHE_FRAME_SHIFT = 49;
const int VERTCACHE_FRAME_MASK = 0x7fff;		// 15 bits = 32k frames to wrap around

const int VERTEX_CACHE_ALIGN		= 32;
const int INDEX_CACHE_ALIGN			= 16;

enum cacheType_t {
	CACHE_VERTEX,
	CACHE_INDEX,
	CACHE_JOINT
};

struct geoBufferSet_t {
	idIndexBuffer			indexBuffer;
	idVertexBuffer			vertexBuffer;
	idJointBuffer			jointBuffer;
	byte *					mappedVertexBase;
	byte *					mappedIndexBase;
	byte *					mappedJointBase;
	int						vertexMapStart;	// the first byte written since MapBuffer: what UnmapBuffer reports
	int						indexMapStart;
	int						jointMapStart;
	idSysInterlockedInteger	indexMemUsed;
	idSysInterlockedInteger	vertexMemUsed;
	idSysInterlockedInteger	jointMemUsed;
	int						allocations;	// number of index and vertex allocations combined
};

class idVertexCache {
public:
	void			Init();
	void			Shutdown();
	void			PurgeAll();

	// call on loading a new map
	void			FreeStaticData();

	// this data is only valid for one frame of rendering
	vertCacheHandle_t	AllocVertex( const void * data, int bytes ) {
		return ActuallyAlloc( frameData[listNum], data, bytes, CACHE_VERTEX );
	}
	vertCacheHandle_t	AllocIndex( const void * data, int bytes ) {
		return ActuallyAlloc( frameData[listNum], data, bytes, CACHE_INDEX );
	}
	vertCacheHandle_t	AllocJoint( const void * data, int bytes ) {
		return ActuallyAlloc( frameData[listNum], data, bytes, CACHE_JOINT );
	}

	// this data is valid until the next map load
	vertCacheHandle_t	AllocStaticVertex( const void * data, int bytes ) {
		if ( staticData.vertexMemUsed.GetValue() + bytes > STATIC_VERTEX_CAPACITY ) {
			idLib::FatalError( "AllocStaticVertex failed, increase STATIC_VERTEX_CAPACITY" );
		}
		return ActuallyAlloc( staticData, data, bytes, CACHE_VERTEX );
	}
	vertCacheHandle_t	AllocStaticIndex( const void * data, int bytes ) {
		if ( staticData.indexMemUsed.GetValue() + bytes > STATIC_INDEX_CAPACITY ) {
			idLib::FatalError( "AllocStaticIndex failed, increase STATIC_INDEX_CAPACITY" );
		}
		return ActuallyAlloc( staticData, data, bytes, CACHE_INDEX );
	}

	byte *			MappedVertexBuffer( vertCacheHandle_t handle ) {
		release_assert( !CacheIsStatic( handle ) );
		const uint64 offset = (int)( handle >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
		const uint64 frameNum = (int)( handle >> VERTCACHE_FRAME_SHIFT ) & VERTCACHE_FRAME_MASK;
		release_assert( frameNum == ( currentFrame & VERTCACHE_FRAME_MASK ) );
		return frameData[ listNum ].mappedVertexBase + offset;
	}

	byte *			MappedIndexBuffer( vertCacheHandle_t handle ) {
		release_assert( !CacheIsStatic( handle ) );
		const uint64 offset = (int)( handle >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
		const uint64 frameNum = (int)( handle >> VERTCACHE_FRAME_SHIFT ) & VERTCACHE_FRAME_MASK;
		release_assert( frameNum == ( currentFrame & VERTCACHE_FRAME_MASK ) );
		return frameData[ listNum ].mappedIndexBase + offset;
	}

	// Returns false if it's been purged
	// This can only be called by the front end, the back end should only be looking at
	// vertCacheHandle_t that are already validated.
	bool			CacheIsCurrent( const vertCacheHandle_t handle ) {
		return CacheIsStatic( handle ) || HandleOfFrame( handle, currentFrame );
	}

	// A per-frame handle of that frame. 0, a surface never uploaded, is none: its frame field matches every
	// 32768th frame, where a surface made anew would otherwise skip its upload and draw the frame's first bytes.
	static bool		HandleOfFrame( const vertCacheHandle_t handle, const int frame ) {
		return handle != 0 && ( ( handle >> VERTCACHE_FRAME_SHIFT ) & VERTCACHE_FRAME_MASK ) == static_cast<uint64>( frame & VERTCACHE_FRAME_MASK );
	}

	static bool		CacheIsStatic( const vertCacheHandle_t handle ) {
		return ( handle & VERTCACHE_STATIC ) != 0;
	}
	// what the allocation asked, a multiple of VERTCACHE_SIZE_UNIT
	static int		CacheBytes( const vertCacheHandle_t handle ) {
		return ( (int)( handle >> VERTCACHE_SIZE_SHIFT ) & VERTCACHE_SIZE_MASK ) * VERTCACHE_SIZE_UNIT;
	}
	// The byte offset in its set, of any frame: the front end's own handles do not resolve until drawn.
	static int		CacheOffset( const vertCacheHandle_t handle ) {
		return (int)( handle >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
	}
	// What the frame being written has left, in bytes.
	[[nodiscard]] int	FrameVertexRoom() const { return frameData[listNum].vertexBuffer.GetCapacity() - frameData[listNum].vertexMemUsed.GetValue(); }
	[[nodiscard]] int	FrameIndexRoom() const { return frameData[listNum].indexBuffer.GetCapacity() - frameData[listNum].indexMemUsed.GetValue(); }

	// The buffer and the byte offset the back end draws a handle from: the static set, or the set
	// of the frame being drawn. False when the handle is from another frame.
	bool			ResolveVertex( vertCacheHandle_t handle, bufferHandle_t & buffer, int & offset ) const {
		offset = (int)( handle >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
		if ( CacheIsStatic( handle ) ) {
			buffer = staticData.vertexBuffer.GetHandle();
			return true;
		}
		if ( !IsDrawnFrame( handle ) ) {
			return false;
		}
		buffer = frameData[drawListNum].vertexBuffer.GetHandle();
		return true;
	}
	bool			ResolveIndex( vertCacheHandle_t handle, bufferHandle_t & buffer, int & offset ) const {
		offset = (int)( handle >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
		if ( CacheIsStatic( handle ) ) {
			buffer = staticData.indexBuffer.GetHandle();
			return true;
		}
		if ( !IsDrawnFrame( handle ) ) {
			return false;
		}
		buffer = frameData[drawListNum].indexBuffer.GetHandle();
		return true;
	}
	bool			ResolveJoint( vertCacheHandle_t handle, bufferHandle_t & buffer, int & offset, int & numJoints ) const {
		offset = (int)( handle >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
		numJoints = ( (int)( handle >> VERTCACHE_SIZE_SHIFT ) & VERTCACHE_SIZE_MASK ) * VERTCACHE_SIZE_UNIT / static_cast<int>( sizeof( idJointMat ) );
		if ( CacheIsStatic( handle ) ) {
			buffer = staticData.jointBuffer.GetHandle();
			return true;
		}
		if ( !IsDrawnFrame( handle ) ) {
			return false;
		}
		buffer = frameData[drawListNum].jointBuffer.GetHandle();
		return true;
	}

	void			BeginBackEnd();

	// Bumped by Init and FreeStaticData: static offsets of an older generation point at nothing (the GPU scene).
	[[nodiscard]] int	StaticGeneration() const { return staticGeneration; }
	[[nodiscard]] bufferHandle_t	StaticVertexBuffer() const { return staticData.vertexBuffer.GetHandle(); }
	[[nodiscard]] bufferHandle_t	StaticIndexBuffer() const { return staticData.indexBuffer.GetHandle(); }
	// The set of the frame the back end draws, which the GPU scene's records may name (R27).
	[[nodiscard]] bufferHandle_t	DrawnVertexBuffer() const { return frameData[drawListNum].vertexBuffer.GetHandle(); }
	[[nodiscard]] bufferHandle_t	DrawnIndexBuffer() const { return frameData[drawListNum].indexBuffer.GetHandle(); }

public:
	int				currentFrame;	// for determining the active buffers
	int				listNum;		// currentFrame % VERTCACHE_NUM_FRAMES
	int				drawListNum;	// (currentFrame-1) % VERTCACHE_NUM_FRAMES

	geoBufferSet_t	staticData;
	geoBufferSet_t	frameData[VERTCACHE_NUM_FRAMES];

	// High water marks for the per-frame buffers
	int				mostUsedVertex;
	int				mostUsedIndex;
	int				mostUsedJoint;

	// BeginBackEnd: the static buffers written past their end grow to hold it
	void			GrowStaticData();

	// Try to make room for <bytes> bytes
	vertCacheHandle_t	ActuallyAlloc( geoBufferSet_t & vcs, const void * data, int bytes, cacheType_t type );

private:
	int				staticGeneration = 0;

	// the back end draws the frame before the one being written
	bool			IsDrawnFrame( const vertCacheHandle_t handle ) const {
		return HandleOfFrame( handle, currentFrame - 1 );
	}
};

// platform specific code to memcpy into vertex buffers efficiently
// 16 byte alignment is guaranteed
void CopyBuffer( byte * dst, const byte * src, int numBytes );

extern	idVertexCache	vertexCache;

#endif // __VERTEXCACHE2_H__
