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

idVertexCache vertexCache;

idCVar r_showVertexCache( "r_showVertexCache", "0", CVAR_RENDERER | CVAR_BOOL, "Print stats about the vertex cache every frame" );
idCVar r_staticBufferMB( "r_staticBufferMB", "31", CVAR_RENDERER | CVAR_INTEGER,
	"MB the static vertex and the static index buffer start with at the next vid_restart; one written past its end doubles", 1, 256 );


/*
==============
ClearGeoBufferSet
==============
*/
static void ClearGeoBufferSet( geoBufferSet_t &gbs ) {
	gbs.indexMemUsed.SetValue( 0 );
	gbs.vertexMemUsed.SetValue( 0 );
	gbs.jointMemUsed.SetValue( 0 );
	gbs.allocations = 0;
	// a set cleared while it is mapped is written from its start again
	gbs.vertexMapStart = 0;
	gbs.indexMapStart = 0;
	gbs.jointMapStart = 0;
}

/*
==============
MapGeoBufferSet
==============
*/
static void MapGeoBufferSet( geoBufferSet_t &gbs ) {
	if ( gbs.mappedVertexBase == NULL ) {
		gbs.mappedVertexBase = (byte *)gbs.vertexBuffer.MapBuffer();
		gbs.vertexMapStart = gbs.vertexMemUsed.GetValue();
	}
	if ( gbs.mappedIndexBase == NULL ) {
		gbs.mappedIndexBase = (byte *)gbs.indexBuffer.MapBuffer();
		gbs.indexMapStart = gbs.indexMemUsed.GetValue();
	}
	if ( gbs.mappedJointBase == NULL && gbs.jointBuffer.GetSize() != 0 ) {
		gbs.mappedJointBase = (byte *)gbs.jointBuffer.MapBuffer();
		gbs.jointMapStart = gbs.jointMemUsed.GetValue();
	}
}

/*
==============
UnmapGeoBufferSet
==============
*/
// A static buffer written past its end and not grown yet (a shutdown before the next BeginBackEnd) uploads
// only what the buffer holds.
static void UnmapGeoBufferSet( geoBufferSet_t &gbs ) {
	if ( gbs.mappedVertexBase != NULL ) {
		const int used = Min( gbs.vertexMemUsed.GetValue(), gbs.vertexBuffer.GetSize() );
		gbs.vertexBuffer.UnmapBuffer( gbs.vertexMapStart, Max( 0, used - gbs.vertexMapStart ) );
		gbs.mappedVertexBase = NULL;
	}
	if ( gbs.mappedIndexBase != NULL ) {
		const int used = Min( gbs.indexMemUsed.GetValue(), gbs.indexBuffer.GetSize() );
		gbs.indexBuffer.UnmapBuffer( gbs.indexMapStart, Max( 0, used - gbs.indexMapStart ) );
		gbs.mappedIndexBase = NULL;
	}
	if ( gbs.mappedJointBase != NULL ) {
		gbs.jointBuffer.UnmapBuffer( gbs.jointMapStart, Max( 0, gbs.jointMemUsed.GetValue() - gbs.jointMapStart ) );
		gbs.mappedJointBase = NULL;
	}
}

/*
==============
AllocGeoBufferSet
==============
*/
static void AllocGeoBufferSet( geoBufferSet_t &gbs, const int vertexBytes, const int indexBytes, const int jointBytes, const bufferUsage_t usage,
							   const int vertexCapacity = 0, const int indexCapacity = 0 ) {
	bool allocated = gbs.vertexBuffer.AllocBufferObject( nullptr, vertexBytes, usage, vertexCapacity );
	allocated = gbs.indexBuffer.AllocBufferObject( nullptr, indexBytes, usage, indexCapacity ) && allocated;
	if ( jointBytes != 0 ) {
		// whole joints only
		const int jointSize = static_cast<int>( sizeof( idJointMat ) );
		allocated = gbs.jointBuffer.AllocBufferObject( nullptr, ( jointBytes / jointSize ) * jointSize, usage ) && allocated;
	}
	if ( !allocated ) {
		idLib::FatalError( "idVertexCache: the render backend could not allocate the vertex cache" );
	}
	ClearGeoBufferSet( gbs );
}

/*
==============
FreeGeoBufferSet

A buffer is unmapped before it is freed: the set must not keep a pointer into it.
==============
*/
static void FreeGeoBufferSet( geoBufferSet_t &gbs ) {
	UnmapGeoBufferSet( gbs );
	gbs.vertexBuffer.FreeBufferObject();
	gbs.indexBuffer.FreeBufferObject();
	gbs.jointBuffer.FreeBufferObject();
}

/*
==============
idVertexCache::Init
==============
*/
void idVertexCache::Init() {
	currentFrame = 0;
	listNum = 0;

	mostUsedVertex = 0;
	mostUsedIndex = 0;
	mostUsedJoint = 0;

	for ( int i = 0; i < VERTCACHE_NUM_FRAMES; i++ ) {
		AllocGeoBufferSet( frameData[i], VERTCACHE_VERTEX_MEMORY_PER_FRAME, VERTCACHE_INDEX_MEMORY_PER_FRAME, VERTCACHE_JOINT_MEMORY_PER_FRAME, bufferUsage_t::FRAME );
	}
	const int staticBytes = idMath::ClampInt( 1, 256, r_staticBufferMB.GetInteger() ) << 20;
	AllocGeoBufferSet( staticData, Min( staticBytes, STATIC_VERTEX_CAPACITY ), Min( staticBytes, STATIC_INDEX_CAPACITY ), 0, bufferUsage_t::STATIC,
		STATIC_VERTEX_CAPACITY, STATIC_INDEX_CAPACITY );
	staticGeneration++;

	MapGeoBufferSet( frameData[listNum] );
}

/*
==============
idVertexCache::Shutdown
==============
*/
void idVertexCache::Shutdown() {
	for ( int i = 0; i < VERTCACHE_NUM_FRAMES; i++ ) {
		FreeGeoBufferSet( frameData[i] );
	}
	FreeGeoBufferSet( staticData );
}

/*
==============
idVertexCache::PurgeAll
==============
*/
void idVertexCache::PurgeAll() {
	Shutdown();
	Init();
}

/*
==============
idVertexCache::FreeStaticData

call on loading a new map
==============
*/
void idVertexCache::FreeStaticData() {
	ClearGeoBufferSet( staticData );
	staticGeneration++;
	mostUsedVertex = 0;
	mostUsedIndex = 0;
	mostUsedJoint = 0;
}

/*
==============
idVertexCache::ActuallyAlloc
==============
*/
vertCacheHandle_t idVertexCache::ActuallyAlloc( geoBufferSet_t & vcs, const void * data, int bytes, cacheType_t type ) {
	if ( bytes == 0 ) {
		return (vertCacheHandle_t)0;
	}

	assert( ( ((UINT_PTR)(data)) & 15 ) == 0 );
	assert( ( bytes & ( VERTCACHE_SIZE_UNIT - 1 ) ) == 0 );

	// thread safe interlocked adds
	byte ** base = NULL;
	int * mapStart = NULL;
	int	endPos = 0;
	if ( type == CACHE_INDEX ) {
		base = &vcs.mappedIndexBase;
		mapStart = &vcs.indexMapStart;
		endPos = vcs.indexMemUsed.Add( bytes );
		if ( endPos > vcs.indexBuffer.GetCapacity() ) {
			idLib::Error( "Out of index cache" );
		}
	} else if ( type == CACHE_VERTEX ) {
		base = &vcs.mappedVertexBase;
		mapStart = &vcs.vertexMapStart;
		endPos = vcs.vertexMemUsed.Add( bytes );
		if ( endPos > vcs.vertexBuffer.GetCapacity() ) {
			idLib::Error( "Out of vertex cache" );
		}
	} else if ( type == CACHE_JOINT ) {
		base = &vcs.mappedJointBase;
		mapStart = &vcs.jointMapStart;
		endPos = vcs.jointMemUsed.Add( bytes );
		if ( endPos > vcs.jointBuffer.GetSize() ) {
			idLib::Error( "Out of joint buffer cache" );
		}
	} else {
		assert( false );
	}

	vcs.allocations++;

	int offset = endPos - bytes;

	// Actually perform the data transfer
	if ( data != NULL ) {
		MapGeoBufferSet( vcs );
		// a buffer mapped just now took its start after this allocation; the frame sets start at 0 and never write here
		if ( offset < *mapStart ) {
			*mapStart = offset;
		}
		CopyBuffer( *base + offset, (const byte *)data, bytes );
	}

	vertCacheHandle_t handle =	( (uint64)(currentFrame & VERTCACHE_FRAME_MASK ) << VERTCACHE_FRAME_SHIFT ) |
								( (uint64)(offset & VERTCACHE_OFFSET_MASK ) << VERTCACHE_OFFSET_SHIFT ) |
								( (uint64)( ( bytes / VERTCACHE_SIZE_UNIT ) & VERTCACHE_SIZE_MASK ) << VERTCACHE_SIZE_SHIFT );
	if ( &vcs == &staticData ) {
		handle |= VERTCACHE_STATIC;
	}
	return handle;
}


// The buffer doubles until it holds what was written, and all of that is uploaded again.
static void GrowStaticBuffer( idBufferObject & buffer, const int used, byte *& mapped, int & mapStart, const char * name ) {
	if ( used <= buffer.GetSize() ) {
		return;
	}
	int size = buffer.GetSize();
	while ( size < used && size < buffer.GetCapacity() ) {
		size = Min( size * 2, buffer.GetCapacity() );
	}
	if ( size < used || !buffer.Resize( size ) ) {
		idLib::FatalError( "idVertexCache: the static %s buffer could not grow to %d bytes", name, used );
	}
	idLib::Printf( "idVertexCache: the static %s buffer grew to %d MB\n", name, size >> 20 );
	mapped = (byte *)buffer.MapBuffer();
	mapStart = 0;
}

// The game thread is parked, so nothing is being written. Offsets stay; the buffer handles change.
void idVertexCache::GrowStaticData() {
	GrowStaticBuffer( staticData.vertexBuffer, staticData.vertexMemUsed.GetValue(), staticData.mappedVertexBase, staticData.vertexMapStart, "vertex" );
	GrowStaticBuffer( staticData.indexBuffer, staticData.indexMemUsed.GetValue(), staticData.mappedIndexBase, staticData.indexMapStart, "index" );
}

/*
==============
idVertexCache::BeginBackEnd
==============
*/
void idVertexCache::BeginBackEnd() {
	mostUsedVertex = Max( mostUsedVertex, frameData[listNum].vertexMemUsed.GetValue() );
	mostUsedIndex = Max( mostUsedIndex, frameData[listNum].indexMemUsed.GetValue() );
	mostUsedJoint = Max( mostUsedJoint, frameData[listNum].jointMemUsed.GetValue() );

	if ( r_showVertexCache.GetBool() ) {
		idLib::Printf( "%08d: %d allocations, %dkB vertex, %dkB index, %dkB joint : %dkB vertex, %dkB index, %dkB joint\n", 
			currentFrame, frameData[listNum].allocations,
			frameData[listNum].vertexMemUsed.GetValue() / 1024,
			frameData[listNum].indexMemUsed.GetValue() / 1024,
			frameData[listNum].jointMemUsed.GetValue() / 1024,
			mostUsedVertex / 1024,
			mostUsedIndex / 1024,
			mostUsedJoint / 1024 );
	}

	// unmap the current frame so the GPU can read it
	const int startUnmap = Sys_Milliseconds();
	UnmapGeoBufferSet( frameData[listNum] );
	GrowStaticData();
	UnmapGeoBufferSet( staticData );
	const int endUnmap = Sys_Milliseconds();
	if ( endUnmap - startUnmap > 1 ) {
		idLib::PrintfIf( r_showVertexCache.GetBool(), "idVertexCache::unmap took %i msec\n", endUnmap - startUnmap );
	}
	drawListNum = listNum;

	// prepare the next frame for writing to by the CPU
	currentFrame++;

	listNum = currentFrame % VERTCACHE_NUM_FRAMES;
	const int startMap = Sys_Milliseconds();
	MapGeoBufferSet( frameData[listNum] );
	const int endMap = Sys_Milliseconds();
	if ( endMap - startMap > 1 ) {
		idLib::PrintfIf( r_showVertexCache.GetBool(), "idVertexCache::map took %i msec\n", endMap - startMap );
	}

	ClearGeoBufferSet( frameData[listNum] );
}

