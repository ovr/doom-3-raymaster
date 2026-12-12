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
#include "../../idlib/precompiled.h"


#include "../Game_local.h"

#include <algorithm>

#define	MAX_SECTOR_DEPTH				12
#define MAX_SECTORS						((1<<(MAX_SECTOR_DEPTH+1))-1)

typedef struct clipSector_s {
	int						axis;		// -1 = leaf node
	float					dist;
	struct clipSector_s *	children[2];
	struct clipLink_s *		clipLinks;
} clipSector_t;

typedef struct clipLink_s {
	idClipModel *			clipModel;
	struct clipSector_s *	sector;
	struct clipLink_s *		prevInSector;
	struct clipLink_s *		nextInSector;
	struct clipLink_s *		nextLink;
} clipLink_t;

typedef struct trmCache_s {
	idTraceModel			trm;
	int						refCount;
	float					volume;
	idVec3					centerOfMass;
	idMat3					inertiaTensor;
} trmCache_t;

idVec3 vec3_boxEpsilon( CM_BOX_EPSILON, CM_BOX_EPSILON, CM_BOX_EPSILON );

idBlockAlloc<clipLink_t, 1024>	clipLinkAllocator;

/*
===============================================================

	Query context

===============================================================
*/

thread_local clipQueryContext_t *clip_threadContext = nullptr;

bool clip_queryPhase = false;

struct clipThreadContextOwner_t {
	clipQueryContext_t *ctx = nullptr;
	~clipThreadContextOwner_t() {
		delete ctx;
	}
};

// The contexts that exist, and what the contexts of ended threads had left to say.
struct clipContextRegistry_t {
	idSysMutex						mutex;
	idList<clipQueryContext_t *>	contexts;
	idList<clipQueryMessage_t>		orphans;
	int								numOrphansDropped = 0;
	int								nextOrder = 0;
};

static clipContextRegistry_t &ClipContextRegistry() {
	static clipContextRegistry_t registry;
	return registry;
}

// per context and phase; an error is kept beyond it
const static int					MAX_QUERY_MESSAGES = 32;

/*
===============
ClipMessage

The game thread prints or raises it at once. A query of another thread, or of a job, keeps it in the context
of its thread for idClip::EndQueryPhase, and after an error the query goes on with nothing to trace.
===============
*/
static void ClipMessage( clipMessageType_t type, VERIFY_FORMAT_STRING const char *fmt, ... ) {
	va_list		argptr;
	char		text[MAX_STRING_CHARS];

	va_start( argptr, fmt );
	idStr::vsnPrintf( text, sizeof( text ), fmt, argptr );
	va_end( argptr );

	// the game thread inside a job of a batch says it like the job threads do: which thread ran the query is chance
	if ( idLib::IsGameThread() && !( clip_queryPhase && idParallelJobList::InJob() ) ) {
		switch ( type ) {
			case CLIP_MESSAGE_PRINT:	gameLocal.Printf( "%s", text ); break;
			case CLIP_MESSAGE_WARNING:	gameLocal.Warning( "%s", text ); break;
			case CLIP_MESSAGE_ERROR:	gameLocal.Error( "%s", text ); break;
		}
		return;
	}

	clipQueryContext_t &ctx = idClip::QueryContext();
	if ( type == CLIP_MESSAGE_ERROR ) {
		if ( ctx.hasError ) {
			return;
		}
		ctx.hasError = true;
	} else if ( ctx.messages.Num() >= MAX_QUERY_MESSAGES ) {
		ctx.numMessagesDropped++;
		return;
	}
	clipQueryMessage_t &message = ctx.messages.Alloc();
	message.type = type;
	message.order = ctx.order;
	message.text = text;
}

/*
===============
clipQueryContext_t::~clipQueryContext_t
===============
*/
clipQueryContext_t::~clipQueryContext_t() {
	clipContextRegistry_t &registry = ClipContextRegistry();
	{
		idScopedCriticalSection lock( registry.mutex );
		registry.contexts.Remove( this );
		for ( int i = 0; i < messages.Num(); i++ ) {
			registry.orphans.Append( messages[i] );
		}
		registry.numOrphansDropped += numMessagesDropped;
	}
	for ( auto &blocks : lists ) {
		for ( int i = 0; i < blocks.Num(); i++ ) {
			Mem_Free( blocks[i] );
		}
	}
}

/*
===============
clipQueryContext_t::AddList
===============
*/
void clipQueryContext_t::AddList( int wide ) {
	lists[wide].Append( Mem_Alloc( MAX_GENTITIES * ( wide ? CLIP_LIST_WIDE_SIZE : sizeof( void * ) ), TAG_PHYSICS_CLIP ) );
}

/*
===============
idClip::MakeQueryContext
===============
*/
clipQueryContext_t &idClip::MakeQueryContext() {
	static thread_local clipThreadContextOwner_t owner;
	owner.ctx = new (TAG_PHYSICS_CLIP) clipQueryContext_t;
	clip_threadContext = owner.ctx;

	clipContextRegistry_t &registry = ClipContextRegistry();
	idScopedCriticalSection lock( registry.mutex );
	owner.ctx->order = registry.nextOrder++;
	registry.contexts.Append( owner.ctx );
	return *owner.ctx;
}

/*
===============
idClip::BeginQueryPhase
===============
*/
/*
===============
idClip::RunQuery
===============
*/
void idClip::RunQuery( const clipQuery_t &query, clipQueryResult_t &result ) const {
	// given back also when the query raises an error
	struct skipScope_t {
		clipQueryContext_t &ctx;
		~skipScope_t() {
			ctx.skipModels = nullptr;
			ctx.numSkipModels = 0;
		}
	} skipScope{ QueryContext() };
	skipScope.ctx.skipModels = query.skipModels;
	skipScope.ctx.numSkipModels = query.numSkipModels;

	switch ( query.kind ) {
		case CLIP_QUERY_TRANSLATION:
			Translation( result.trace, query.start, query.end, query.mdl, query.trmAxis, query.contentMask, query.passEntity );
			break;
		case CLIP_QUERY_ROTATION:
			Rotation( result.trace, query.start, query.rotation, query.mdl, query.trmAxis, query.contentMask, query.passEntity );
			break;
		case CLIP_QUERY_CONTENTS:
			result.count = Contents( query.start, query.mdl, query.trmAxis, query.contentMask, query.passEntity );
			break;
		case CLIP_QUERY_CONTACTS:
			result.count = Contacts( query.contacts, query.maxContacts, query.start, query.dir, query.depth,
				query.mdl, query.trmAxis, query.contentMask, query.passEntity );
			break;
	}
}

static void ClipQueryChunkJob( clipQueryChunk_t *chunk ) {
	for ( int i = 0; i < chunk->num; i++ ) {
		chunk->clip->RunQuery( chunk->queries[i], chunk->results[i] );
	}
}
REGISTER_PARALLEL_JOB( ClipQueryChunkJob, "ClipQueryChunkJob" );

/*
===============
idClip::RunQueries
===============
*/
void idClip::RunQueries( std::span<const clipQuery_t> queries, std::span<clipQueryResult_t> results ) {
	// a job carries at least this many queries: in a batch of 11, jobs of 3 or 4 took the least time
	const int MIN_CHUNK_QUERIES = 4;

	const int num = static_cast<int>( queries.size() );
	assert( results.size() >= queries.size() );
	if ( num == 0 ) {
		return;
	}

	// the render world answers the game thread only
	const bool renderModels = std::any_of( queries.begin(), queries.end(), []( const clipQuery_t &query ) {
		return ( query.kind == CLIP_QUERY_TRANSLATION || query.kind == CLIP_QUERY_ROTATION ) && ( query.contentMask & CONTENTS_RENDERMODEL ) != 0;
	} );
	assert( !renderModels );

	idParallelJobList *jobList = common->GameJobList();
	const bool asJobs = g_parallelQueries.GetBool() && num >= g_parallelQueriesMin.GetInteger() && !renderModels && jobList != nullptr
		&& !clip_queryPhase && !idParallelJobList::InJob() && idLib::IsGameThread();

	clipQueryContext_t &ctx = QueryContext();
	ctx.numBatches[asJobs]++;
	ctx.numBatchQueries[asJobs] += num;
	ctx.maxBatchQueries[asJobs] = Max( ctx.maxBatchQueries[asJobs], num );

	if ( !asJobs ) {
		for ( int i = 0; i < num; i++ ) {
			RunQuery( queries[i], results[i] );
		}
		return;
	}

	const int chunkQueries = Max( MIN_CHUNK_QUERIES, ( num + MAX_QUERY_CHUNKS - 1 ) / MAX_QUERY_CHUNKS );
	BeginQueryPhase();
	try {
		int numChunks = 0;
		for ( int first = 0; first < num; first += chunkQueries ) {
			clipQueryChunk_t &chunk = queryChunks[numChunks++];
			chunk.clip = this;
			chunk.queries = &queries[first];
			chunk.results = &results[first];
			chunk.num = Min( chunkQueries, num - first );
			jobList->AddJob( (jobRun_t)ClipQueryChunkJob, &chunk );
		}
		jobList->Submit();
		jobList->Wait();
	} catch ( ... ) {
		// Wait made a fatal error of an error in a job: the phase does not stay open behind it
		clip_queryPhase = false;
		collisionModelManager->SetQueryPhase( false );
		throw;
	}
	EndQueryPhase();
}

/*
===============
idClip::BeginQueryPhase
===============
*/
void idClip::BeginQueryPhase() {
	assert( !clip_queryPhase );
	assert( idLib::IsGameThread() );
	clip_queryPhase = true;
	collisionModelManager->SetQueryPhase( true );
}

/*
===============
idClip::EndQueryPhase
===============
*/
void idClip::EndQueryPhase() {
	assert( clip_queryPhase );
	assert( idLib::IsGameThread() );
	clip_queryPhase = false;
	collisionModelManager->SetQueryPhase( false );

	idList<clipQueryMessage_t> messages;
	int numDropped = 0;
	{
		clipContextRegistry_t &registry = ClipContextRegistry();
		idScopedCriticalSection lock( registry.mutex );
		messages = registry.orphans;
		numDropped = registry.numOrphansDropped;
		registry.orphans.Clear();
		registry.numOrphansDropped = 0;
		for ( int i = 0; i < registry.contexts.Num(); i++ ) {
			clipQueryContext_t &ctx = *registry.contexts[i];
			for ( int j = 0; j < ctx.messages.Num(); j++ ) {
				messages.Append( ctx.messages[j] );
			}
			numDropped += ctx.numMessagesDropped;
			ctx.messages.Clear();
			ctx.numMessagesDropped = 0;
			ctx.hasError = false;
		}
	}
	if ( messages.Num() == 0 ) {
		return;
	}
	std::stable_sort( messages.Ptr(), messages.Ptr() + messages.Num(),
		[]( const clipQueryMessage_t &a, const clipQueryMessage_t &b ) { return a.order < b.order; } );

	// common's Warning drops what is not said on the main thread: there the game thread prints the same line
	const clipQueryMessage_t *error = nullptr;
	for ( int i = 0; i < messages.Num(); i++ ) {
		const clipQueryMessage_t &message = messages[i];
		if ( message.type == CLIP_MESSAGE_PRINT ) {
			gameLocal.Printf( "%s", message.text.c_str() );
		} else if ( message.type == CLIP_MESSAGE_ERROR ) {
			if ( error == nullptr ) {
				error = &message;
			}
		} else if ( idLib::IsMainThread() ) {
			gameLocal.Warning( "%s", message.text.c_str() );
		} else {
			gameLocal.Printf( S_COLOR_YELLOW "WARNING: " S_COLOR_RED "%s\n", message.text.c_str() );
		}
	}
	if ( numDropped > 0 ) {
		gameLocal.Printf( "idClip::EndQueryPhase: %d more messages of queries were not kept\n", numDropped );
	}
	if ( error != nullptr ) {
		gameLocal.Error( "%s", error->text.c_str() );
	}
}

/*
===============================================================

	idClipModel indexes

===============================================================
*/

// The indexes of the clip models that exist. A function static, because clip models are made
// before main; only the game thread makes and frees clip models.
struct clipModelIndexes_t {
	idList<int>				free;
	int						num = 0;
};

static clipModelIndexes_t &ClipModelIndexes() {
	static clipModelIndexes_t indexes;
	return indexes;
}

/*
===============
idClipModel::AllocIndex
===============
*/
int idClipModel::AllocIndex() {
	assert( !clip_queryPhase );
	clipModelIndexes_t &indexes = ClipModelIndexes();
	const int numFree = indexes.free.Num();
	if ( numFree > 0 ) {
		const int index = indexes.free[numFree - 1];
		indexes.free.SetNum( numFree - 1 );
		return index;
	}
	return indexes.num++;
}

/*
===============
idClipModel::FreeIndex
===============
*/
void idClipModel::FreeIndex( int index ) {
	assert( !clip_queryPhase );
	ClipModelIndexes().free.Append( index );
}

/*
===============
idClipModel::NumIndexes
===============
*/
int idClipModel::NumIndexes() {
	return ClipModelIndexes().num;
}


/*
===============================================================

	idClipModel trace model cache

===============================================================
*/

static idList<trmCache_s*>		traceModelCache;
static idList<trmCache_s*>		traceModelCache_Unsaved;
static idHashIndex				traceModelHash;
static idHashIndex				traceModelHash_Unsaved;
const static int				TRACE_MODEL_SAVED = BIT( 16 );


/*
===============
idClipModel::ClearTraceModelCache
===============
*/
void idClipModel::ClearTraceModelCache() {
	assert( !clip_queryPhase );
	traceModelCache.DeleteContents( true );
	traceModelCache_Unsaved.DeleteContents( true );
	traceModelHash.Free();
	traceModelHash_Unsaved.Free();
}

/*
===============
idClipModel::TraceModelCacheSize
===============
*/
int idClipModel::TraceModelCacheSize() {
	return traceModelCache.Num() * sizeof( idTraceModel );
}

/*
===============
idClipModel::AllocTraceModel
===============
*/
int idClipModel::AllocTraceModel( const idTraceModel &trm, bool persistantThroughSaves ) {
	assert( !clip_queryPhase );
	int i, hashKey, traceModelIndex;
	trmCache_t *entry;

	hashKey = GetTraceModelHashKey( trm );

	if( persistantThroughSaves ) {
		// Look Inside the saved list.
		for ( i = traceModelHash.First( hashKey ); i >= 0; i = traceModelHash.Next( i ) ) {
			if ( traceModelCache[i]->trm == trm ) {
				traceModelCache[i]->refCount++;
				int flagged_index = i | TRACE_MODEL_SAVED;
				return flagged_index;
			}
		}
	} else {

		// Look inside the unsaved list.
		for ( i = traceModelHash_Unsaved.First( hashKey ); i >= 0; i = traceModelHash_Unsaved.Next( i ) ) {
			if ( traceModelCache_Unsaved[i]->trm == trm ) {
				traceModelCache_Unsaved[i]->refCount++;
				return i;
			}
		}
	}


	entry = new (TAG_PHYSICS_CLIP) trmCache_t;
	entry->trm = trm;
	entry->trm.GetMassProperties( 1.0f, entry->volume, entry->centerOfMass, entry->inertiaTensor );
	entry->refCount = 1;

	if( persistantThroughSaves ) {
		traceModelIndex = traceModelCache.Append( entry );
		traceModelHash.Add( hashKey, traceModelIndex );

		// Set the saved bit.
		traceModelIndex |= TRACE_MODEL_SAVED;

	} else {
		traceModelIndex = traceModelCache_Unsaved.Append( entry );
		traceModelHash_Unsaved.Add( hashKey, traceModelIndex );

		// remove the saved bit
		traceModelIndex &= ~TRACE_MODEL_SAVED;

	}

	return traceModelIndex;
}

/*
===============
idClipModel::FreeTraceModel
===============
*/
void idClipModel::FreeTraceModel( int traceModelIndex ) {
	assert( !clip_queryPhase );

	int realTraceModelIndex = traceModelIndex & ~TRACE_MODEL_SAVED;

	// Check which cache we are using.
	if( traceModelIndex & TRACE_MODEL_SAVED ) {

		if ( realTraceModelIndex < 0 || realTraceModelIndex >= traceModelCache.Num() || traceModelCache[realTraceModelIndex]->refCount <= 0 ) {
			gameLocal.Warning( "idClipModel::FreeTraceModel: tried to free uncached trace model" );
			return;
		}
		traceModelCache[realTraceModelIndex]->refCount--;

	} else {

		if ( realTraceModelIndex < 0 || realTraceModelIndex >= traceModelCache_Unsaved.Num() || traceModelCache_Unsaved[realTraceModelIndex]->refCount <= 0 ) {
			gameLocal.Warning( "idClipModel::FreeTraceModel: tried to free uncached trace model" );
			return;
		}
		traceModelCache_Unsaved[realTraceModelIndex]->refCount--;

	}
}

/*
===============
idClipModel::GetCachedTraceModel
===============
*/
idTraceModel *idClipModel::GetCachedTraceModel( int traceModelIndex ) {
	int realTraceModelIndex = traceModelIndex & ~TRACE_MODEL_SAVED;

	if( traceModelIndex & TRACE_MODEL_SAVED ) {
		return &traceModelCache[realTraceModelIndex]->trm;
	} else {
		return &traceModelCache_Unsaved[realTraceModelIndex]->trm;
	}
}

/*
===============
idClipModel::GetCachedTraceModel
===============
*/
trmCache_t * idClipModel::GetTraceModelEntry( int traceModelIndex ) {

	int realTraceModelIndex = traceModelIndex & ~TRACE_MODEL_SAVED;

	if( traceModelIndex & TRACE_MODEL_SAVED ) {
		return traceModelCache[realTraceModelIndex];
	} else {
		return traceModelCache_Unsaved[realTraceModelIndex];
	}
}

/*
===============
idClipModel::GetTraceModelHashKey
===============
*/
int idClipModel::GetTraceModelHashKey( const idTraceModel &trm ) {
	const idVec3 &v = trm.bounds[0];
	return ( trm.type << 8 ) ^ ( trm.numVerts << 4 ) ^ ( trm.numEdges << 2 ) ^ ( trm.numPolys << 0 ) ^ idMath::FloatHash( v.ToFloatPtr(), v.GetDimension() );
}

/*
===============
idClipModel::SaveTraceModels
===============
*/
void idClipModel::SaveTraceModels( idSaveGame *savefile ) {
	int i;

	savefile->WriteInt( traceModelCache.Num() );
	for ( i = 0; i < traceModelCache.Num(); i++ ) {
		trmCache_t *entry = traceModelCache[i];
		
		savefile->WriteTraceModel( entry->trm );
		savefile->WriteFloat( entry->volume );
		savefile->WriteVec3( entry->centerOfMass );
		savefile->WriteMat3( entry->inertiaTensor );
	}
}

/*
===============
idClipModel::RestoreTraceModels
===============
*/
void idClipModel::RestoreTraceModels( idRestoreGame *savefile ) {
	assert( !clip_queryPhase );
	int i, num;

	ClearTraceModelCache();

	savefile->ReadInt( num );
	traceModelCache.SetNum( num );

	for ( i = 0; i < num; i++ ) {
		trmCache_t *entry = new (TAG_PHYSICS_CLIP) trmCache_t;
		
		savefile->ReadTraceModel( entry->trm );

		savefile->ReadFloat( entry->volume );
		savefile->ReadVec3( entry->centerOfMass );
		savefile->ReadMat3( entry->inertiaTensor );
		entry->refCount = 0;

		traceModelCache[i] = entry;
		traceModelHash.Add( GetTraceModelHashKey( entry->trm ), i );
	}
}


/*
===============================================================

	idClipModel

===============================================================
*/

/*
================
idClipModel::LoadModel
================
*/
bool idClipModel::LoadModel( const char *name ) {
	assert( !clip_queryPhase );
	renderModelHandle = -1;
	if ( traceModelIndex != -1 ) {
		FreeTraceModel( traceModelIndex );
		traceModelIndex = -1;
	}
	collisionModelHandle = collisionModelManager->LoadModel( name );
	if ( collisionModelHandle ) {
		collisionModelManager->GetModelBounds( collisionModelHandle, bounds );
		collisionModelManager->GetModelContents( collisionModelHandle, contents );
		return true;
	} else {
		bounds.Zero();
		return false;
	}
}

/*
================
idClipModel::LoadModel
================
*/
void idClipModel::LoadModel( const idTraceModel &trm, bool persistantThroughSave ) {
	assert( !clip_queryPhase );
	collisionModelHandle = 0;
	renderModelHandle = -1;
	if ( traceModelIndex != -1 ) {
		FreeTraceModel( traceModelIndex );
	}
	traceModelIndex = AllocTraceModel( trm, persistantThroughSave );
	bounds = trm.bounds;
}

/*
================
idClipModel::LoadModel
================
*/
void idClipModel::LoadModel( const int renderModelHandle ) {
	assert( !clip_queryPhase );
	collisionModelHandle = 0;
	this->renderModelHandle = renderModelHandle;
	if ( renderModelHandle != -1 ) {
		const renderEntity_t *renderEntity = gameRenderWorld->GetRenderEntity( renderModelHandle );
		if ( renderEntity ) {
			bounds = renderEntity->bounds;
		}
	}
	if ( traceModelIndex != -1 ) {
		FreeTraceModel( traceModelIndex );
		traceModelIndex = -1;
	}
}

/*
================
idClipModel::Init
================
*/
void idClipModel::Init() {
	enabled = true;
	entity = NULL;
	id = 0;
	owner = NULL;
	origin.Zero();
	axis.Identity();
	bounds.Zero();
	absBounds.Zero();
	material = NULL;
	contents = CONTENTS_BODY;
	collisionModelHandle = 0;
	renderModelHandle = -1;
	traceModelIndex = -1;
	clipLinks = NULL;
	index = AllocIndex();
}

/*
================
idClipModel::idClipModel
================
*/
idClipModel::idClipModel() {
	Init();
}

/*
================
idClipModel::idClipModel
================
*/
idClipModel::idClipModel( const char *name ) {
	Init();
	LoadModel( name );
}

/*
================
idClipModel::idClipModel
================
*/
idClipModel::idClipModel( const idTraceModel &trm ) {
	Init();
	LoadModel( trm, true );
}

/*
================
idClipModel::idClipModel
================
*/
idClipModel::idClipModel( const idTraceModel &trm, bool persistantThroughSave ) {
	Init();
	LoadModel( trm, persistantThroughSave );
}

/*
================
idClipModel::idClipModel
================
*/
idClipModel::idClipModel( const int renderModelHandle ) {
	Init();
	contents = CONTENTS_RENDERMODEL;
	LoadModel( renderModelHandle );
}

/*
================
idClipModel::idClipModel
================
*/
idClipModel::idClipModel( const idClipModel *model ) {
	enabled = model->enabled;
	entity = model->entity;
	id = model->id;
	owner = model->owner;
	origin = model->origin;
	axis = model->axis;
	bounds = model->bounds;
	absBounds = model->absBounds;
	material = model->material;
	contents = model->contents;
	collisionModelHandle = model->collisionModelHandle;
	traceModelIndex = -1;
	if ( model->traceModelIndex != -1 ) {
		LoadModel( *GetCachedTraceModel( model->traceModelIndex ) );
	}
	renderModelHandle = model->renderModelHandle;
	clipLinks = NULL;
	index = AllocIndex();
}

/*
================
idClipModel::~idClipModel
================
*/
idClipModel::~idClipModel() {
	// make sure the clip model is no longer linked
	Unlink();
	if ( traceModelIndex != -1 ) {
		FreeTraceModel( traceModelIndex );
	}
	FreeIndex( index );
}

/*
================
idClipModel::Save
================
*/
void idClipModel::Save( idSaveGame *savefile ) const {
	savefile->WriteBool( enabled );
	savefile->WriteObject( entity );
	savefile->WriteInt( id );
	savefile->WriteObject( owner );
	savefile->WriteVec3( origin );
	savefile->WriteMat3( axis );
	savefile->WriteBounds( bounds );
	savefile->WriteBounds( absBounds );
	savefile->WriteMaterial( material );
	savefile->WriteInt( contents );
	if ( collisionModelHandle >= 0 ) {
		savefile->WriteString( collisionModelManager->GetModelName( collisionModelHandle ) );
	} else {
		savefile->WriteString( "" );
	}
	savefile->WriteInt( traceModelIndex );
	// only a linked model's handle is state: an unlinked one keeps that of its last link
	savefile->WriteHandle( ( clipLinks != NULL ) ? renderModelHandle : -1 );
	savefile->WriteBool( clipLinks != NULL );
	// was the stamp of the last query that met the model: kept for the layout of the stream
	savefile->WriteInt( -1 );
}

/*
================
idClipModel::Restore
================
*/
void idClipModel::Restore( idRestoreGame *savefile ) {
	assert( !clip_queryPhase );
	idStr collisionModelName;
	bool linked;
	int unusedTouchCount;

	savefile->ReadBool( enabled );
	savefile->ReadObject( reinterpret_cast<idClass *&>( entity ) );
	savefile->ReadInt( id );
	savefile->ReadObject( reinterpret_cast<idClass *&>( owner ) );
	savefile->ReadVec3( origin );
	savefile->ReadMat3( axis );
	savefile->ReadBounds( bounds );
	savefile->ReadBounds( absBounds );
	savefile->ReadMaterial( material );
	savefile->ReadInt( contents );
	savefile->ReadString( collisionModelName );
	if ( collisionModelName.Length() ) {
		collisionModelHandle = collisionModelManager->LoadModel( collisionModelName );
	} else {
		collisionModelHandle = -1;
	}
	savefile->ReadInt( traceModelIndex );
	if ( traceModelIndex >= 0 ) {
		int realIndex = traceModelIndex & ~TRACE_MODEL_SAVED;
		traceModelCache[realIndex]->refCount++;
	}
	savefile->ReadInt( renderModelHandle );
	savefile->ReadBool( linked );
	savefile->ReadInt( unusedTouchCount );

	// the render model will be set when the clip model is linked
	renderModelHandle = -1;
	clipLinks = NULL;

	if ( linked ) {
		Link( gameLocal.clip, entity, id, origin, axis, renderModelHandle );
	}
}

/*
================
idClipModel::SetPosition
================
*/
void idClipModel::SetPosition( const idVec3 &newOrigin, const idMat3 &newAxis ) {
	assert( !clip_queryPhase );
	if ( clipLinks ) {
		Unlink();	// unlink from old position
	}
	origin = newOrigin;
	axis = newAxis;
}

/*
================
idClipModel::Handle
================
*/
cmHandle_t idClipModel::Handle() const {
	assert( renderModelHandle == -1 );
	// a trace model has no handle: the queries of idClip pass it to the collision model manager as it is
	assert( collisionModelHandle != 0 || traceModelIndex == -1 );
	if ( collisionModelHandle ) {
		return collisionModelHandle;
	} else {
		// this happens in multiplayer on the combat models
		ClipMessage( CLIP_MESSAGE_WARNING, "idClipModel::Handle: clip model %d on '%s' (%x) is not a collision or trace model", id, entity->name.c_str(), entity->entityNumber );
		return 0;
	}
}

/*
================
idClipModel::DebugDraw

The trace model is laid out in the slot of the calling thread, as a debug tool may.
================
*/
void idClipModel::DebugDraw( const idVec3 &viewOrigin, const float radius ) const {
	cmHandle_t handle;
	if ( collisionModelHandle == 0 && traceModelIndex != -1 ) {
		handle = collisionModelManager->SetupTrmModel( *GetCachedTraceModel( traceModelIndex ), material );
	} else {
		handle = Handle();
	}
	collisionModelManager->DrawModel( handle, origin, axis, viewOrigin, radius );
}

/*
================
idClipModel::GetMassProperties
================
*/
void idClipModel::GetMassProperties( const float density, float &mass, idVec3 &centerOfMass, idMat3 &inertiaTensor ) const {
	if ( traceModelIndex == -1 ) {
		gameLocal.Error( "idClipModel::GetMassProperties: clip model %d on '%s' is not a trace model\n", id, entity->name.c_str() );
	}

	trmCache_t *entry = GetTraceModelEntry( traceModelIndex ); //traceModelCache[traceModelIndex];
	mass = entry->volume * density;
	centerOfMass = entry->centerOfMass;
	inertiaTensor = density * entry->inertiaTensor;
}

/*
===============
idClipModel::Unlink
===============
*/
void idClipModel::Unlink() {
	assert( !clip_queryPhase );
	clipLink_t *link;

	for ( link = clipLinks; link; link = clipLinks ) {
		clipLinks = link->nextLink;
		if ( link->prevInSector ) {
			link->prevInSector->nextInSector = link->nextInSector;
		} else {
			link->sector->clipLinks = link->nextInSector;
		}
		if ( link->nextInSector ) {
			link->nextInSector->prevInSector = link->prevInSector;
		}
		clipLinkAllocator.Free( link );
	}
}

/*
===============
idClipModel::Link_r
===============
*/
void idClipModel::Link_r( struct clipSector_s *node ) {
	clipLink_t *link;

	while( node->axis != -1 ) {
		if ( absBounds[0][node->axis] > node->dist ) {
			node = node->children[0];
		} else if ( absBounds[1][node->axis] < node->dist ) {
			node = node->children[1];
		} else {
			Link_r( node->children[0] );
			node = node->children[1];
		}
	}

	link = clipLinkAllocator.Alloc();
	link->clipModel = this;
	link->sector = node;
	link->nextInSector = node->clipLinks;
	link->prevInSector = NULL;
	if ( node->clipLinks ) {
		node->clipLinks->prevInSector = link;
	}
	node->clipLinks = link;
	link->nextLink = clipLinks;
	clipLinks = link;
}

/*
===============
idClipModel::Link
===============
*/
void idClipModel::Link( idClip &clp ) {
	assert( !clip_queryPhase );

	assert( idClipModel::entity );
	if ( !idClipModel::entity ) {
		return;
	}

	if ( clipLinks ) {
		Unlink();	// unlink from old position
	}

	if ( bounds.IsCleared() ) {
		return;
	}

	// set the abs box
	if ( axis.IsRotated() ) {
		// expand for rotation
		absBounds.FromTransformedBounds( bounds, origin, axis );
	} else {
		// normal
		absBounds[0] = bounds[0] + origin;
		absBounds[1] = bounds[1] + origin;
	}

	// because movement is clipped an epsilon away from an actual edge,
	// we must fully check even when bounding boxes don't quite touch
	absBounds[0] -= vec3_boxEpsilon;
	absBounds[1] += vec3_boxEpsilon;

	Link_r( clp.clipSectors );
}

/*
===============
idClipModel::Link
===============
*/
void idClipModel::Link( idClip &clp, idEntity *ent, int newId, const idVec3 &newOrigin, const idMat3 &newAxis, int renderModelHandle ) {
	assert( !clip_queryPhase );

	this->entity = ent;
	this->id = newId;
	this->origin = newOrigin;
	this->axis = newAxis;
	if ( renderModelHandle != -1 ) {
		this->renderModelHandle = renderModelHandle;
		const renderEntity_t *renderEntity = gameRenderWorld->GetRenderEntity( renderModelHandle );
		if ( renderEntity ) {
			this->bounds = renderEntity->bounds;
		}
	}
	this->Link( clp );
}

/*
============
idClipModel::CheckModel
============
*/
cmHandle_t idClipModel::CheckModel( const char *name ) {
	assert( !clip_queryPhase );
	return collisionModelManager->LoadModel( name );
}


/*
===============================================================

	idClip

===============================================================
*/

/*
===============
idClip::idClip
===============
*/
idClip::idClip() {
	numClipSectors = 0;
	clipSectors = NULL;
	worldBounds.Zero();
}

/*
===============
idClip::CreateClipSectors_r

Builds a uniformly subdivided tree for the given world size
===============
*/
clipSector_t *idClip::CreateClipSectors_r( const int depth, const idBounds &bounds, idVec3 &maxSector ) {
	int				i;
	clipSector_t	*anode;
	idVec3			size;
	idBounds		front, back;

	anode = &clipSectors[idClip::numClipSectors];
	idClip::numClipSectors++;

	if ( depth == MAX_SECTOR_DEPTH ) {
		anode->axis = -1;
		anode->children[0] = anode->children[1] = NULL;

		for ( i = 0; i < 3; i++ ) {
			if ( bounds[1][i] - bounds[0][i] > maxSector[i] ) {
				maxSector[i] = bounds[1][i] - bounds[0][i];
			}
		}
		return anode;
	}

	size = bounds[1] - bounds[0];
	if ( size[0] >= size[1] && size[0] >= size[2] ) {
		anode->axis = 0;
	} else if ( size[1] >= size[0] && size[1] >= size[2] ) {
		anode->axis = 1;
	} else {
		anode->axis = 2;
	}

	anode->dist = 0.5f * ( bounds[1][anode->axis] + bounds[0][anode->axis] );

	front = bounds;
	back = bounds;
	
	front[0][anode->axis] = back[1][anode->axis] = anode->dist;
	
	anode->children[0] = CreateClipSectors_r( depth+1, front, maxSector );
	anode->children[1] = CreateClipSectors_r( depth+1, back, maxSector );

	return anode;
}

/*
===============
idClip::Init
===============
*/
void idClip::Init() {
	cmHandle_t h;
	idVec3 size, maxSector = vec3_origin;

	// a phase that an error left open
	clip_queryPhase = false;
	collisionModelManager->SetQueryPhase( false );

	// clear clip sectors
	clipSectors = new (TAG_PHYSICS_CLIP) clipSector_t[MAX_SECTORS];
	memset( clipSectors, 0, MAX_SECTORS * sizeof( clipSector_t ) );
	numClipSectors = 0;
	// get world map bounds
	h = collisionModelManager->LoadModel( "worldMap" );
	collisionModelManager->GetModelBounds( h, worldBounds );
	// create world sectors
	CreateClipSectors_r( 0, worldBounds, maxSector );

	size = worldBounds[1] - worldBounds[0];
	gameLocal.Printf( "map bounds are (%1.1f, %1.1f, %1.1f)\n", size[0], size[1], size[2] );
	gameLocal.Printf( "max clip sector is (%1.1f, %1.1f, %1.1f)\n", maxSector[0], maxSector[1], maxSector[2] );

	// initialize a default clip model
	defaultClipModel.LoadModel( idTraceModel( idBounds( idVec3( 0, 0, 0 ) ).Expand( 8 ) ) );

	// set counters to zero
	QueryContext().ClearStatistics();
}

/*
===============
idClip::Shutdown
===============
*/
void idClip::Shutdown() {
	clip_queryPhase = false;
	collisionModelManager->SetQueryPhase( false );

	delete[] clipSectors;
	clipSectors = NULL;

	// free the trace model used for the defaultClipModel
	if ( defaultClipModel.traceModelIndex != -1 ) {
		idClipModel::FreeTraceModel( defaultClipModel.traceModelIndex );
		defaultClipModel.traceModelIndex = -1;
	}

	clipLinkAllocator.Shutdown();
}

/*
====================
idClip::ClipModelsTouchingBounds_r
====================
*/
typedef struct listParms_s {
	idBounds		bounds;
	int				contentMask;
	idClipModel	**	list;
	int				count;
	int				maxCount;
	int *			touchMarks;
	int				touchCount;
	const idClipModel * const *	skipModels;
	int				numSkipModels;
} listParms_t;

void idClip::ClipModelsTouchingBounds_r( const struct clipSector_s *node, listParms_t &parms ) const {

	while( node->axis != -1 ) {
		if ( parms.bounds[0][node->axis] > node->dist ) {
			node = node->children[0];
		} else if ( parms.bounds[1][node->axis] < node->dist ) {
			node = node->children[1];
		} else {
			ClipModelsTouchingBounds_r( node->children[0], parms );
			node = node->children[1];
		}
	}

	for ( clipLink_t *link = node->clipLinks; link; link = link->nextInSector ) {
		idClipModel	*check = link->clipModel;

		// if the clip model is enabled
		if ( !check->enabled ) {
			continue;
		}

		// if the clip model does not have any contents we are looking for
		if ( !( check->contents & parms.contentMask ) ) {
			continue;
		}

		// if the bounds really do overlap
		if (	check->absBounds[0][0] > parms.bounds[1][0] ||
				check->absBounds[1][0] < parms.bounds[0][0] ||
				check->absBounds[0][1] > parms.bounds[1][1] ||
				check->absBounds[1][1] < parms.bounds[0][1] ||
				check->absBounds[0][2] > parms.bounds[1][2] ||
				check->absBounds[1][2] < parms.bounds[0][2] ) {
			continue;
		}

		// what the query of a batch takes as disabled
		if ( parms.numSkipModels > 0 && std::find( parms.skipModels, parms.skipModels + parms.numSkipModels, check ) != parms.skipModels + parms.numSkipModels ) {
			continue;
		}

		// avoid duplicates in the list
		if ( parms.touchMarks[check->index] == parms.touchCount ) {
			continue;
		}

		if ( parms.count >= parms.maxCount ) {
			ClipMessage( CLIP_MESSAGE_WARNING, "idClip::ClipModelsTouchingBounds_r: max count" );
			return;
		}

		parms.touchMarks[check->index] = parms.touchCount;
		parms.list[parms.count] = check;
		parms.count++;
	}
}

/*
================
idClip::ClipModelsTouchingBounds
================
*/
int idClip::ClipModelsTouchingBounds( const idBounds &bounds, int contentMask, idClipModel **clipModelList, int maxCount ) const {
	return ClipModelsTouchingBounds( QueryContext(), bounds, contentMask, clipModelList, maxCount );
}

int idClip::ClipModelsTouchingBounds( clipQueryContext_t &ctx, const idBounds &bounds, int contentMask, idClipModel **clipModelList, int maxCount ) const {
	listParms_t parms;

	if (	bounds[0][0] > bounds[1][0] ||
			bounds[0][1] > bounds[1][1] ||
			bounds[0][2] > bounds[1][2] ) {
		// we should not go through the tree for degenerate or backwards bounds
		assert( false );
		return 0;
	}

	parms.bounds[0] = bounds[0] - vec3_boxEpsilon;
	parms.bounds[1] = bounds[1] + vec3_boxEpsilon;
	parms.contentMask = contentMask;
	parms.list = clipModelList;
	parms.count = 0;
	parms.maxCount = maxCount;
	parms.skipModels = ctx.skipModels;
	parms.numSkipModels = ctx.numSkipModels;

	// a mark per clip model that exists; the mark that a freed model left never equals a later stamp
	const int numIndexes = idClipModel::NumIndexes();
	if ( ctx.touchMarks.Num() < numIndexes ) {
		const int oldNum = ctx.touchMarks.Num();
		ctx.touchMarks.SetNum( ( numIndexes + 1023 ) & ~1023 );
		memset( ctx.touchMarks.Ptr() + oldNum, 0, ( ctx.touchMarks.Num() - oldNum ) * sizeof( int ) );
	}
	parms.touchMarks = ctx.touchMarks.Ptr();
	parms.touchCount = ++ctx.touchCount;

	ClipModelsTouchingBounds_r( clipSectors, parms );

	return parms.count;
}

/*
================
idClip::EntitiesTouchingBounds
================
*/
int idClip::EntitiesTouchingBounds( const idBounds &bounds, int contentMask, idEntity **entityList, int maxCount ) const {
	clipQueryContext_t &ctx = QueryContext();
	idClipModelList clipModelList( ctx );
	int i, j, count, entCount;

	count = idClip::ClipModelsTouchingBounds( ctx, bounds, contentMask, clipModelList, MAX_GENTITIES );
	entCount = 0;
	for ( i = 0; i < count; i++ ) {
		// entity could already be in the list because an entity can use multiple clip models
		for ( j = 0; j < entCount; j++ ) {
			if ( entityList[j] == clipModelList[i]->entity ) {
				break;
			}
		}
		if ( j >= entCount ) {
			if ( entCount >= maxCount ) {
				ClipMessage( CLIP_MESSAGE_WARNING, "idClip::EntitiesTouchingBounds: max count" );
				return entCount;
			}
			entityList[entCount] = clipModelList[i]->entity;
			entCount++;
		}
	}

	return entCount;
}

/*
====================
idClip::GetTraceClipModels

  an ent will be excluded from testing if:
  cm->entity == passEntity ( don't clip against the pass entity )
  cm->entity == passOwner ( missiles don't clip with owner )
  cm->owner == passEntity ( don't interact with your own missiles )
  cm->owner == passOwner ( don't interact with other missiles from same owner )
====================
*/
int idClip::GetTraceClipModels( clipQueryContext_t &ctx, const idBounds &bounds, int contentMask, const idEntity *passEntity, idClipModel **clipModelList ) const {
	int i, num;
	idClipModel	*cm;
	idEntity *passOwner;

	num = ClipModelsTouchingBounds( ctx, bounds, contentMask, clipModelList, MAX_GENTITIES );

	if ( !passEntity ) {
		return num;
	}

	if ( passEntity->GetPhysics()->GetNumClipModels() > 0 ) {
		passOwner = passEntity->GetPhysics()->GetClipModel()->GetOwner();
	} else {
		passOwner = NULL;
	}

	for ( i = 0; i < num; i++ ) {

		cm = clipModelList[i];

		// check if we should ignore this entity
		if ( cm->entity == passEntity ) {
			clipModelList[i] = NULL;			// don't clip against the pass entity
		} else if ( cm->entity == passOwner ) {
			clipModelList[i] = NULL;			// missiles don't clip with their owner
		} else if ( cm->owner ) {
			if ( cm->owner == passEntity ) {
				clipModelList[i] = NULL;		// don't clip against own missiles
			} else if ( cm->owner == passOwner ) {
				clipModelList[i] = NULL;		// don't clip against other missiles from same owner
			}
		}
	}

	return num;
}

/*
============
idClip::TraceRenderModel
============
*/
void idClip::TraceRenderModel( trace_t &trace, const idVec3 &start, const idVec3 &end, const float radius, const idMat3 &axis, const idClipModel *touch ) const {
	// the render world answers the game thread only
	assert( !idParallelJobList::InJob() );

	trace.fraction = 1.0f;

	// if the trace is passing through the bounds
	if ( touch->absBounds.Expand( radius ).LineIntersection( start, end ) ) {
		modelTrace_t modelTrace;

		// test with exact render model and modify trace_t structure accordingly
		if ( gameRenderWorld->ModelTrace( modelTrace, touch->renderModelHandle, start, end, radius ) ) {
			trace.fraction = modelTrace.fraction;
			trace.endAxis = axis;
			trace.endpos = modelTrace.point;
			trace.c.normal = modelTrace.normal;
			trace.c.dist = modelTrace.point * modelTrace.normal;
			trace.c.point = modelTrace.point;
			trace.c.type = CONTACT_TRMVERTEX;
			trace.c.modelFeature = 0;
			trace.c.trmFeature = 0;
			trace.c.contents = modelTrace.material->GetContentFlags();
			trace.c.material = modelTrace.material;
			// the id of a render model contact is the joint number
			trace.c.id = JOINT_HANDLE_TO_CLIPMODEL_ID( modelTrace.jointNumber );
		}
	}
}

/*
============
idClip::TraceModelForClipModel
============
*/
const idTraceModel *idClip::TraceModelForClipModel( const idClipModel *mdl ) const {
	if ( !mdl ) {
		return NULL;
	} else {
		if ( !mdl->IsTraceModel() ) {
			if ( mdl->GetEntity() ) {
				ClipMessage( CLIP_MESSAGE_ERROR, "TraceModelForClipModel: clip model %d on '%s' is not a trace model\n", mdl->GetId(), mdl->GetEntity()->name.c_str() );
			} else {
				ClipMessage( CLIP_MESSAGE_ERROR, "TraceModelForClipModel: clip model %d is not a trace model\n", mdl->GetId() );
			}
			// only a thread that may not raise the error gets here
			return NULL;
		}
		return idClipModel::GetCachedTraceModel( mdl->traceModelIndex );
	}
}

/*
============
idClip::TranslationTouch, RotationTouch, ContactsTouch, ContentsTouch

A trace model goes to the collision model manager as it is: the query lays it out in the slot of its thread.
============
*/
void idClip::TranslationTouch( trace_t &trace, const idVec3 &start, const idVec3 &end,
						const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch ) {
	if ( touch->collisionModelHandle == 0 && touch->traceModelIndex != -1 ) {
		collisionModelManager->Translation( &trace, start, end, trm, trmAxis, contentMask,
								*idClipModel::GetCachedTraceModel( touch->traceModelIndex ), touch->material, touch->origin, touch->axis );
	} else {
		collisionModelManager->Translation( &trace, start, end, trm, trmAxis, contentMask,
								touch->Handle(), touch->origin, touch->axis );
	}
}

void idClip::RotationTouch( trace_t &trace, const idVec3 &start, const idRotation &rotation,
						const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch ) {
	if ( touch->collisionModelHandle == 0 && touch->traceModelIndex != -1 ) {
		collisionModelManager->Rotation( &trace, start, rotation, trm, trmAxis, contentMask,
								*idClipModel::GetCachedTraceModel( touch->traceModelIndex ), touch->material, touch->origin, touch->axis );
	} else {
		collisionModelManager->Rotation( &trace, start, rotation, trm, trmAxis, contentMask,
								touch->Handle(), touch->origin, touch->axis );
	}
}

int idClip::ContactsTouch( contactInfo_t *contacts, const int maxContacts, const idVec3 &start, const idVec6 &dir, const float depth,
						const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch ) {
	if ( touch->collisionModelHandle == 0 && touch->traceModelIndex != -1 ) {
		return collisionModelManager->Contacts( contacts, maxContacts, start, dir, depth, trm, trmAxis, contentMask,
								*idClipModel::GetCachedTraceModel( touch->traceModelIndex ), touch->material, touch->origin, touch->axis );
	} else {
		return collisionModelManager->Contacts( contacts, maxContacts, start, dir, depth, trm, trmAxis, contentMask,
								touch->Handle(), touch->origin, touch->axis );
	}
}

int idClip::ContentsTouch( const idVec3 &start,
						const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch ) {
	if ( touch->collisionModelHandle == 0 && touch->traceModelIndex != -1 ) {
		return collisionModelManager->Contents( start, trm, trmAxis, contentMask,
								*idClipModel::GetCachedTraceModel( touch->traceModelIndex ), touch->material, touch->origin, touch->axis );
	} else {
		return collisionModelManager->Contents( start, trm, trmAxis, contentMask,
								touch->Handle(), touch->origin, touch->axis );
	}
}

/*
============
idClip::TestHugeTranslation

mdl is NULL for the trace model of TraceBounds
============
*/
ID_INLINE bool TestHugeTranslation( trace_t &results, const bool hasTraceModel, const idClipModel *mdl, const idVec3 &start, const idVec3 &end, const idMat3 &trmAxis ) {
	if ( hasTraceModel && ( end - start ).LengthSqr() > Square( CM_MAX_TRACE_DIST ) ) {
#ifndef CTF
		// May be important: This occurs in CTF when a player connects and spawns
		// in the PVS of a player that has a flag that is spawning the idMoveableItem
		// "nuggets".  The error seems benign and the assert was getting in the way
		// of testing.  
		assert( 0 );
#endif

		results.fraction = 0.0f;
		results.endpos = start;
		results.endAxis = trmAxis;
		memset( &results.c, 0, sizeof( results.c ) );
		results.c.point = start;

		if ( mdl != NULL && mdl->GetEntity() ) {
			ClipMessage( CLIP_MESSAGE_PRINT, "huge translation for clip model %d on entity %d '%s'\n", mdl->GetId(), mdl->GetEntity()->entityNumber, mdl->GetEntity()->GetName() );
		} else {
			ClipMessage( CLIP_MESSAGE_PRINT, "huge translation for clip model %d\n", ( mdl != NULL ) ? mdl->GetId() : 0 );
		}
		return true;
	}
	return false;
}

/*
============
idClip::TranslationEntities
============
*/
void idClip::TranslationEntities( trace_t &results, const idVec3 &start, const idVec3 &end,
						const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	int i, num;
	idClipModel *touch;
	idBounds traceBounds;
	float radius;
	trace_t trace;
	const idTraceModel *trm;
	clipQueryContext_t &ctx = QueryContext();
	idClipModelList clipModelList( ctx );

	if ( TestHugeTranslation( results, mdl != NULL, mdl, start, end, trmAxis ) ) {
		return;
	}

	trm = TraceModelForClipModel( mdl );

	results.fraction = 1.0f;
	results.endpos = end;
	results.endAxis = trmAxis;

	if ( !trm ) {
		traceBounds.FromPointTranslation( start, end - start );
		radius = 0.0f;
	} else {
		traceBounds.FromBoundsTranslation( trm->bounds, start, trmAxis, end - start );
		radius = trm->bounds.GetRadius();
	}

	num = GetTraceClipModels( ctx, traceBounds, contentMask, passEntity, clipModelList );

	for ( i = 0; i < num; i++ ) {
		touch = clipModelList[i];

		if ( !touch ) {
			continue;
		}

		if ( touch->renderModelHandle != -1 ) {
			ctx.numRenderModelTraces++;
			TraceRenderModel( trace, start, end, radius, trmAxis, touch );
		} else {
			ctx.numTranslations++;
			TranslationTouch( trace, start, end, trm, trmAxis, contentMask, touch );
		}

		if ( trace.fraction < results.fraction ) {
			results = trace;
			results.c.entityNum = touch->entity->entityNumber;
			results.c.id = ( touch->renderModelHandle != -1 ) ? trace.c.id : touch->id;
			if ( results.fraction == 0.0f ) {
				break;
			}
		}
	}
}

/*
============
idClip::Translation
============
*/
bool idClip::Translation( trace_t &results, const idVec3 &start, const idVec3 &end,
						const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	if ( TestHugeTranslation( results, mdl != NULL, mdl, start, end, trmAxis ) ) {
		return true;
	}
	return TranslationTrm( QueryContext(), results, start, end, TraceModelForClipModel( mdl ), trmAxis, contentMask, passEntity );
}

/*
============
idClip::TraceBounds

The trace model is made as idClipModel::LoadModel made the one of the clip model that this used to load.
============
*/
bool idClip::TraceBounds( trace_t &results, const idVec3 &start, const idVec3 &end, const idBounds &bounds, int contentMask, const idEntity *passEntity ) const {
	const idTraceModel trm( bounds );
	if ( !TestHugeTranslation( results, true, NULL, start, end, mat3_identity ) ) {
		TranslationTrm( QueryContext(), results, start, end, &trm, mat3_identity, contentMask, passEntity );
	}
	return ( results.fraction < 1.0f );
}

/*
============
idClip::TranslationTrm
============
*/
bool idClip::TranslationTrm( clipQueryContext_t &ctx, trace_t &results, const idVec3 &start, const idVec3 &end,
						const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	int i, num;
	idClipModel *touch;
	idBounds traceBounds;
	float radius;
	trace_t trace;
	idClipModelList clipModelList( ctx );

	if ( !passEntity || passEntity->entityNumber != ENTITYNUM_WORLD ) {
		// test world
		ctx.numTranslations++;
		collisionModelManager->Translation( &results, start, end, trm, trmAxis, contentMask, 0, vec3_origin, mat3_default );
		results.c.entityNum = results.fraction != 1.0f ? ENTITYNUM_WORLD : ENTITYNUM_NONE;
		if ( results.fraction == 0.0f ) {
			return true;		// blocked immediately by the world
		}
	} else {
		memset( &results, 0, sizeof( results ) );
		results.fraction = 1.0f;
		results.endpos = end;
		results.endAxis = trmAxis;
	}

	if ( !trm ) {
		traceBounds.FromPointTranslation( start, results.endpos - start );
		radius = 0.0f;
	} else {
		traceBounds.FromBoundsTranslation( trm->bounds, start, trmAxis, results.endpos - start );
		radius = trm->bounds.GetRadius();
	}

	num = GetTraceClipModels( ctx, traceBounds, contentMask, passEntity, clipModelList );

	for ( i = 0; i < num; i++ ) {
		touch = clipModelList[i];

		if ( !touch ) {
			continue;
		}

		if ( touch->renderModelHandle != -1 ) {
			ctx.numRenderModelTraces++;
			TraceRenderModel( trace, start, end, radius, trmAxis, touch );
		} else {
			ctx.numTranslations++;
			TranslationTouch( trace, start, end, trm, trmAxis, contentMask, touch );
		}

		if ( trace.fraction < results.fraction ) {
			results = trace;
			results.c.entityNum = touch->entity->entityNumber;
			results.c.id = ( touch->renderModelHandle != -1 ) ? trace.c.id : touch->id;
			if ( results.fraction == 0.0f ) {
				break;
			}
		}
	}

	return ( results.fraction < 1.0f );
}

/*
============
idClip::Rotation
============
*/
bool idClip::Rotation( trace_t &results, const idVec3 &start, const idRotation &rotation,
					const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	int i, num;
	idClipModel *touch;
	idBounds traceBounds;
	trace_t trace;
	const idTraceModel *trm;
	clipQueryContext_t &ctx = QueryContext();
	idClipModelList clipModelList( ctx );

	trm = TraceModelForClipModel( mdl );

	if ( !passEntity || passEntity->entityNumber != ENTITYNUM_WORLD ) {
		// test world
		ctx.numRotations++;
		collisionModelManager->Rotation( &results, start, rotation, trm, trmAxis, contentMask, 0, vec3_origin, mat3_default );
		results.c.entityNum = results.fraction != 1.0f ? ENTITYNUM_WORLD : ENTITYNUM_NONE;
		if ( results.fraction == 0.0f ) {
			return true;		// blocked immediately by the world
		}
	} else {
		memset( &results, 0, sizeof( results ) );
		results.fraction = 1.0f;
		results.endpos = start;
		results.endAxis = trmAxis * rotation.ToMat3();
	}

	if ( !trm ) {
		traceBounds.FromPointRotation( start, rotation );
	} else {
		traceBounds.FromBoundsRotation( trm->bounds, start, trmAxis, rotation );
	}

	num = GetTraceClipModels( ctx, traceBounds, contentMask, passEntity, clipModelList );

	for ( i = 0; i < num; i++ ) {
		touch = clipModelList[i];

		if ( !touch ) {
			continue;
		}

		// no rotational collision with render models
		if ( touch->renderModelHandle != -1 ) {
			continue;
		}

		ctx.numRotations++;
		RotationTouch( trace, start, rotation, trm, trmAxis, contentMask, touch );

		if ( trace.fraction < results.fraction ) {
			results = trace;
			results.c.entityNum = touch->entity->entityNumber;
			results.c.id = touch->id;
			if ( results.fraction == 0.0f ) {
				break;
			}
		}
	}

	return ( results.fraction < 1.0f );
}

/*
============
idClip::Motion
============
*/
bool idClip::Motion( trace_t &results, const idVec3 &start, const idVec3 &end, const idRotation &rotation,
					const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	int i, num;
	idClipModel *touch;
	idVec3 dir, endPosition;
	idBounds traceBounds;
	float radius;
	trace_t translationalTrace, rotationalTrace, trace;
	idRotation endRotation;
	const idTraceModel *trm;

	assert( rotation.GetOrigin() == start );

	if ( TestHugeTranslation( results, mdl != NULL, mdl, start, end, trmAxis ) ) {
		return true;
	}

	if ( mdl != NULL && rotation.GetAngle() != 0.0f && rotation.GetVec() != vec3_origin ) {
		// if no translation
		if ( start == end ) {
			// pure rotation
			return Rotation( results, start, rotation, mdl, trmAxis, contentMask, passEntity );
		}
	} else if ( start != end ) {
		// pure translation
		return Translation( results, start, end, mdl, trmAxis, contentMask, passEntity );
	} else {
		// no motion
		results.fraction = 1.0f;
		results.endpos = start;
		results.endAxis = trmAxis;
		return false;
	}

	trm = TraceModelForClipModel( mdl );

	clipQueryContext_t &ctx = QueryContext();
	idClipModelList clipModelList( ctx );

	radius = trm->bounds.GetRadius();

	if ( !passEntity || passEntity->entityNumber != ENTITYNUM_WORLD ) {
		// translational collision with world
		ctx.numTranslations++;
		collisionModelManager->Translation( &translationalTrace, start, end, trm, trmAxis, contentMask, 0, vec3_origin, mat3_default );
		translationalTrace.c.entityNum = translationalTrace.fraction != 1.0f ? ENTITYNUM_WORLD : ENTITYNUM_NONE;
	} else {
		memset( &translationalTrace, 0, sizeof( translationalTrace ) );
		translationalTrace.fraction = 1.0f;
		translationalTrace.endpos = end;
		translationalTrace.endAxis = trmAxis;
	}

	if ( translationalTrace.fraction != 0.0f ) {

		traceBounds.FromBoundsRotation( trm->bounds, start, trmAxis, rotation );
		dir = translationalTrace.endpos - start;
		for ( i = 0; i < 3; i++ ) {
			if ( dir[i] < 0.0f ) {
				traceBounds[0][i] += dir[i];
			}
			else {
				traceBounds[1][i] += dir[i];
			}
		}

		num = GetTraceClipModels( ctx, traceBounds, contentMask, passEntity, clipModelList );

		for ( i = 0; i < num; i++ ) {
			touch = clipModelList[i];

			if ( !touch ) {
				continue;
			}

			if ( touch->renderModelHandle != -1 ) {
				ctx.numRenderModelTraces++;
				TraceRenderModel( trace, start, end, radius, trmAxis, touch );
			} else {
				ctx.numTranslations++;
				TranslationTouch( trace, start, end, trm, trmAxis, contentMask, touch );
			}

			if ( trace.fraction < translationalTrace.fraction ) {
				translationalTrace = trace;
				translationalTrace.c.entityNum = touch->entity->entityNumber;
				translationalTrace.c.id = ( touch->renderModelHandle != -1 ) ? trace.c.id : touch->id;
				if ( translationalTrace.fraction == 0.0f ) {
					break;
				}
			}
		}
	} else {
		num = -1;
	}

	endPosition = translationalTrace.endpos;
	endRotation = rotation;
	endRotation.SetOrigin( endPosition );

	if ( !passEntity || passEntity->entityNumber != ENTITYNUM_WORLD ) {
		// rotational collision with world
		ctx.numRotations++;
		collisionModelManager->Rotation( &rotationalTrace, endPosition, endRotation, trm, trmAxis, contentMask, 0, vec3_origin, mat3_default );
		rotationalTrace.c.entityNum = rotationalTrace.fraction != 1.0f ? ENTITYNUM_WORLD : ENTITYNUM_NONE;
	} else {
		memset( &rotationalTrace, 0, sizeof( rotationalTrace ) );
		rotationalTrace.fraction = 1.0f;
		rotationalTrace.endpos = endPosition;
		rotationalTrace.endAxis = trmAxis * rotation.ToMat3();
	}

	if ( rotationalTrace.fraction != 0.0f ) {

		if ( num == -1 ) {
			traceBounds.FromBoundsRotation( trm->bounds, endPosition, trmAxis, endRotation );
			num = GetTraceClipModels( ctx, traceBounds, contentMask, passEntity, clipModelList );
		}

		for ( i = 0; i < num; i++ ) {
			touch = clipModelList[i];

			if ( !touch ) {
				continue;
			}

			// no rotational collision detection with render models
			if ( touch->renderModelHandle != -1 ) {
				continue;
			}

			ctx.numRotations++;
			RotationTouch( trace, endPosition, endRotation, trm, trmAxis, contentMask, touch );

			if ( trace.fraction < rotationalTrace.fraction ) {
				rotationalTrace = trace;
				rotationalTrace.c.entityNum = touch->entity->entityNumber;
				rotationalTrace.c.id = touch->id;
				if ( rotationalTrace.fraction == 0.0f ) {
					break;
				}
			}
		}
	}

	if ( rotationalTrace.fraction < 1.0f ) {
		results = rotationalTrace;
	} else {
		results = translationalTrace;
		results.endAxis = rotationalTrace.endAxis;
	}

	results.fraction = Max( translationalTrace.fraction, rotationalTrace.fraction );

	return ( translationalTrace.fraction < 1.0f || rotationalTrace.fraction < 1.0f );
}

/*
============
idClip::Contacts
============
*/
int idClip::Contacts( contactInfo_t *contacts, const int maxContacts, const idVec3 &start, const idVec6 &dir, const float depth,
					 const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	int i, j, num, n, numContacts;
	idClipModel *touch;
	idBounds traceBounds;
	const idTraceModel *trm;
	clipQueryContext_t &ctx = QueryContext();
	idClipModelList clipModelList( ctx );

	trm = TraceModelForClipModel( mdl );

	if ( !passEntity || passEntity->entityNumber != ENTITYNUM_WORLD ) {
		// test world
		ctx.numContacts++;
		numContacts = collisionModelManager->Contacts( contacts, maxContacts, start, dir, depth, trm, trmAxis, contentMask, 0, vec3_origin, mat3_default );
	} else {
		numContacts = 0;
	}

	for ( i = 0; i < numContacts; i++ ) {
		contacts[i].entityNum = ENTITYNUM_WORLD;
		contacts[i].id = 0;
	}

	if ( numContacts >= maxContacts ) {
		return numContacts;
	}

	if ( !trm ) {
		traceBounds = idBounds( start ).Expand( depth );
	} else {
		traceBounds.FromTransformedBounds( trm->bounds, start, trmAxis );
		traceBounds.ExpandSelf( depth );
	}

	num = GetTraceClipModels( ctx, traceBounds, contentMask, passEntity, clipModelList );

	for ( i = 0; i < num; i++ ) {
		touch = clipModelList[i];

		if ( !touch ) {
			continue;
		}

		// no contacts with render models
		if ( touch->renderModelHandle != -1 ) {
			continue;
		}

		ctx.numContacts++;
		n = ContactsTouch( contacts + numContacts, maxContacts - numContacts, start, dir, depth, trm, trmAxis, contentMask, touch );

		for ( j = 0; j < n; j++ ) {
			contacts[numContacts].entityNum = touch->entity->entityNumber;
			contacts[numContacts].id = touch->id;
			numContacts++;
		}

		if ( numContacts >= maxContacts ) {
			break;
		}
	}

	return numContacts;
}

/*
============
idClip::Contents
============
*/
int idClip::Contents( const idVec3 &start, const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const {
	int i, num, contents;
	idClipModel *touch;
	idBounds traceBounds;
	const idTraceModel *trm;
	clipQueryContext_t &ctx = QueryContext();
	idClipModelList clipModelList( ctx );

	trm = TraceModelForClipModel( mdl );

	if ( !passEntity || passEntity->entityNumber != ENTITYNUM_WORLD ) {
		// test world
		ctx.numContents++;
		contents = collisionModelManager->Contents( start, trm, trmAxis, contentMask, 0, vec3_origin, mat3_default );
	} else {
		contents = 0;
	}

	if ( !trm ) {
		traceBounds[0] = start;
		traceBounds[1] = start;
	} else if ( trmAxis.IsRotated() ) {
		traceBounds.FromTransformedBounds( trm->bounds, start, trmAxis );
	} else {
		traceBounds[0] = trm->bounds[0] + start;
		traceBounds[1] = trm->bounds[1] + start;
	}

	num = GetTraceClipModels( ctx, traceBounds, -1, passEntity, clipModelList );

	for ( i = 0; i < num; i++ ) {
		touch = clipModelList[i];

		if ( !touch ) {
			continue;
		}

		// no contents test with render models
		if ( touch->renderModelHandle != -1 ) {
			continue;
		}

		// if the entity does not have any contents we are looking for
		if ( ( touch->contents & contentMask ) == 0 ) {
			continue;
		}

		// if the entity has no new contents flags
		if ( ( touch->contents & contents ) == touch->contents ) {
			continue;
		}

		ctx.numContents++;
		if ( ContentsTouch( start, trm, trmAxis, contentMask, touch ) ) {
			contents |= ( touch->contents & contentMask );
		}
	}

	return contents;
}

/*
============
idClip::TranslationModel
============
*/
void idClip::TranslationModel( trace_t &results, const idVec3 &start, const idVec3 &end,
					const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const {
	const idTraceModel *trm = TraceModelForClipModel( mdl );
	QueryContext().numTranslations++;
	TranslationTouch( results, start, end, trm, trmAxis, contentMask, model );
}

/*
============
idClip::RotationModel
============
*/
void idClip::RotationModel( trace_t &results, const idVec3 &start, const idRotation &rotation,
					const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const {
	const idTraceModel *trm = TraceModelForClipModel( mdl );
	QueryContext().numRotations++;
	RotationTouch( results, start, rotation, trm, trmAxis, contentMask, model );
}

/*
============
idClip::ContactsModel
============
*/
int idClip::ContactsModel( contactInfo_t *contacts, const int maxContacts, const idVec3 &start, const idVec6 &dir, const float depth,
					const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const {
	const idTraceModel *trm = TraceModelForClipModel( mdl );
	QueryContext().numContacts++;
	return ContactsTouch( contacts, maxContacts, start, dir, depth, trm, trmAxis, contentMask, model );
}

/*
============
idClip::ContentsModel
============
*/
int idClip::ContentsModel( const idVec3 &start,
					const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const {
	const idTraceModel *trm = TraceModelForClipModel( mdl );
	QueryContext().numContents++;
	return ContentsTouch( start, trm, trmAxis, contentMask, model );
}

/*
============
idClip::GetModelContactFeature
============
*/
bool idClip::GetModelContactFeature( const contactInfo_t &contact, const idClipModel *clipModel, idFixedWinding &winding ) const {
	int i;
	cmHandle_t handle;
	idVec3 start, end;

	handle = -1;
	winding.Clear();

	if ( clipModel == NULL ) {
		handle = 0;
	} else {
		if ( clipModel->renderModelHandle != -1 ) {
			winding += contact.point;
			return true;
		} else if ( clipModel->traceModelIndex != -1 ) {
			handle = collisionModelManager->SetupTrmModel( *idClipModel::GetCachedTraceModel( clipModel->traceModelIndex ), clipModel->material );
		} else {
			handle = clipModel->collisionModelHandle;
		}
	}

	// if contact with a collision model
	if ( handle != -1 ) {
		switch( contact.type ) {
			case CONTACT_EDGE: {
				// the model contact feature is a collision model edge
				collisionModelManager->GetModelEdge( handle, contact.modelFeature, start, end );
				winding += start;
				winding += end;
				break;
			}
			case CONTACT_MODELVERTEX: {
				// the model contact feature is a collision model vertex
				collisionModelManager->GetModelVertex( handle, contact.modelFeature, start );
				winding += start;
				break;
			}
			case CONTACT_TRMVERTEX: {
				// the model contact feature is a collision model polygon
				collisionModelManager->GetModelPolygon( handle, contact.modelFeature, winding );
				break;
			}
		}
	}

	// transform the winding to world space
	if ( clipModel ) {
		for ( i = 0; i < winding.GetNumPoints(); i++ ) {
			winding[i].ToVec3() *= clipModel->axis;
			winding[i].ToVec3() += clipModel->origin;
		}
	}

	return true;
}

/*
============
idClip::PrintStatistics
============
*/
void idClip::PrintStatistics() const {
	clipQueryContext_t &ctx = QueryContext();
	gameLocal.Printf( "t = %-3d, r = %-3d, m = %-3d, render = %-3d, contents = %-3d, contacts = %-3d\n",
					ctx.numTranslations, ctx.numRotations, ctx.numMotions, ctx.numRenderModelTraces, ctx.numContents, ctx.numContacts );
	if ( ctx.numBatches[0] + ctx.numBatches[1] > 0 ) {
		// the queries that job threads ran are counted in the contexts of those threads, not above
		gameLocal.Printf( "batches: jobs %d (%d queries, largest %d), inline %d (%d queries, largest %d)\n",
						ctx.numBatches[1], ctx.numBatchQueries[1], ctx.maxBatchQueries[1], ctx.numBatches[0], ctx.numBatchQueries[0], ctx.maxBatchQueries[0] );
	}
	ctx.ClearStatistics();
}

/*
============
idClip::DrawClipModels
============
*/
void idClip::DrawClipModels( const idVec3 &eye, const float radius, const idEntity *passEntity ) const {
	int				i, num;
	idBounds		bounds;
	clipQueryContext_t &ctx = QueryContext();
	idClipModelList	clipModelList( ctx );
	idClipModel		*clipModel;

	bounds = idBounds( eye ).Expand( radius );

	num = idClip::ClipModelsTouchingBounds( ctx, bounds, -1, clipModelList, MAX_GENTITIES );

	for ( i = 0; i < num; i++ ) {
		clipModel = clipModelList[i];
		if ( clipModel->GetEntity() == passEntity ) {
			continue;
		}
		if ( clipModel->renderModelHandle != -1 ) {
			gameRenderWorld->DebugBounds( colorCyan, clipModel->GetAbsBounds() );
		} else {
			clipModel->DebugDraw( eye, radius );
		}
	}
}

/*
============
idClip::DrawModelContactFeature
============
*/
bool idClip::DrawModelContactFeature( const contactInfo_t &contact, const idClipModel *clipModel, int lifetime ) const {
	int i;
	idMat3 axis;
	idFixedWinding winding;

	if ( !GetModelContactFeature( contact, clipModel, winding ) ) {
		return false;
	}

	axis = contact.normal.ToMat3();

	if ( winding.GetNumPoints() == 1 ) {
		gameRenderWorld->DebugLine( colorCyan, winding[0].ToVec3(), winding[0].ToVec3() + 2.0f * axis[0], lifetime );
		gameRenderWorld->DebugLine( colorWhite, winding[0].ToVec3() - 1.0f * axis[1], winding[0].ToVec3() + 1.0f * axis[1], lifetime );
		gameRenderWorld->DebugLine( colorWhite, winding[0].ToVec3() - 1.0f * axis[2], winding[0].ToVec3() + 1.0f * axis[2], lifetime );
	} else {
		for ( i = 0; i < winding.GetNumPoints(); i++ ) {
			gameRenderWorld->DebugLine( colorCyan, winding[i].ToVec3(), winding[(i+1)%winding.GetNumPoints()].ToVec3(), lifetime );
		}
	}

	axis[0] = -axis[0];
	axis[2] = -axis[2];
	gameRenderWorld->DrawText( contact.material->GetName(), winding.GetCenter() - 4.0f * axis[2], 0.1f, colorWhite, axis, 1, 5000 );

	return true;
}
