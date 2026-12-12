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

#ifndef __CLIP_H__
#define __CLIP_H__

/*
===============================================================================

  Handles collision detection with the world and between physics objects.

===============================================================================
*/

#define CLIPMODEL_ID_TO_JOINT_HANDLE( id )	( ( id ) >= 0 ? INVALID_JOINT : ((jointHandle_t) ( -1 - id )) )
#define JOINT_HANDLE_TO_CLIPMODEL_ID( id )	( -1 - id )

class idClip;
class idClipModel;
class idEntity;
struct clipQueryContext_t;

// true between idClip::BeginQueryPhase and EndQueryPhase: the clip world is only read
extern bool clip_queryPhase;

//===============================================================
//
//	idClipModel
//
//===============================================================

class idClipModel {

	friend class idClip;

public:
							idClipModel();
							explicit idClipModel( const char *name );
							explicit idClipModel( const idTraceModel &trm );
							explicit idClipModel( const idTraceModel &trm, bool persistantThroughSave );
							explicit idClipModel( const int renderModelHandle );
							explicit idClipModel( const idClipModel *model );
							idClipModel( const idClipModel & ) = delete;
	idClipModel &			operator=( const idClipModel & ) = delete;
							~idClipModel();

	bool					LoadModel( const char *name );
	void					LoadModel( const idTraceModel &trm, bool persistantThroughSave = true );
	void					LoadModel( const int renderModelHandle );

	void					Save( idSaveGame *savefile ) const;
	void					Restore( idRestoreGame *savefile );

	void					Link( idClip &clp );				// must have been linked with an entity and id before
	void					Link( idClip &clp, idEntity *ent, int newId, const idVec3 &newOrigin, const idMat3 &newAxis, int renderModelHandle = -1 );
	void					Unlink();						// unlink from sectors
	void					SetPosition( const idVec3 &newOrigin, const idMat3 &newAxis );	// unlinks the clip model
	void					Translate( const idVec3 &translation );							// unlinks the clip model
	void					Rotate( const idRotation &rotation );							// unlinks the clip model
	void					Enable();						// enable for clipping
	void					Disable();					// keep linked but disable for clipping
	void					SetMaterial( const idMaterial *m );
	const idMaterial *		GetMaterial() const;
	void					SetContents( int newContents );		// override contents
	int						GetContents() const;
	void					SetEntity( idEntity *newEntity );
	idEntity *				GetEntity() const;
	void					SetId( int newId );
	int						GetId() const;
	void					SetOwner( idEntity *newOwner );
	idEntity *				GetOwner() const;
	const idBounds &		GetBounds() const;
	const idBounds &		GetAbsBounds() const;
	const idVec3 &			GetOrigin() const;
	const idMat3 &			GetAxis() const;
	bool					IsTraceModel() const;			// returns true if this is a trace model
	bool					IsRenderModel() const;		// returns true if this is a render model
	bool					IsLinked() const;				// returns true if the clip model is linked
	bool					IsEnabled() const;			// returns true if enabled for collision detection
	bool					IsEqual( const idTraceModel &trm ) const;
	cmHandle_t				Handle() const;				// handle of a collision model; a trace model has none
	void					DebugDraw( const idVec3 &viewOrigin, const float radius ) const;
	const idTraceModel *	GetTraceModel() const;
	void					GetMassProperties( const float density, float &mass, idVec3 &centerOfMass, idMat3 &inertiaTensor ) const;

	static cmHandle_t		CheckModel( const char *name );
	static void				ClearTraceModelCache();
	static int				TraceModelCacheSize();

	static void				SaveTraceModels( idSaveGame *savefile );
	static void				RestoreTraceModels( idRestoreGame *savefile );

private:
	bool					enabled;				// true if this clip model is used for clipping
	idEntity *				entity;					// entity using this clip model
	int						id;						// id for entities that use multiple clip models
	idEntity *				owner;					// owner of the entity that owns this clip model
	idVec3					origin;					// origin of clip model
	idMat3					axis;					// orientation of clip model
	idBounds				bounds;					// bounds
	idBounds				absBounds;				// absolute bounds
	const idMaterial *		material;				// material for trace models
	int						contents;				// all contents ored together
	cmHandle_t				collisionModelHandle;	// handle to collision model
	int						traceModelIndex;		// trace model used for collision detection
	int						renderModelHandle;		// render model def handle

	struct clipLink_s *		clipLinks;				// links into sectors
	int						index;					// among the clip models that exist: names its touch mark

	void					Init();			// initialize
	void					Link_r( struct clipSector_s *node );

	static int				AllocTraceModel( const idTraceModel &trm, bool persistantThroughSaves = true );
	static void				FreeTraceModel( int traceModelIndex );
	static idTraceModel *	GetCachedTraceModel( int traceModelIndex );
	static int				GetTraceModelHashKey( const idTraceModel &trm );
	static struct trmCache_s *		GetTraceModelEntry( int traceModelIndex );
	static int				AllocIndex();
	static void				FreeIndex( int index );
	static int				NumIndexes();
};


ID_INLINE void idClipModel::Translate( const idVec3 &translation ) {
	Unlink();
	origin += translation;
}

ID_INLINE void idClipModel::Rotate( const idRotation &rotation ) {
	Unlink();
	origin *= rotation;
	axis *= rotation.ToMat3();
}

ID_INLINE void idClipModel::Enable() {
	assert( !clip_queryPhase );
	enabled = true;
}

ID_INLINE void idClipModel::Disable() {
	assert( !clip_queryPhase );
	enabled = false;
}

ID_INLINE void idClipModel::SetMaterial( const idMaterial *m ) {
	assert( !clip_queryPhase );
	material = m;
}

ID_INLINE const idMaterial * idClipModel::GetMaterial() const {
	return material;
}

ID_INLINE void idClipModel::SetContents( int newContents ) {
	assert( !clip_queryPhase );
	contents = newContents;
}

ID_INLINE int idClipModel::GetContents() const {
	return contents;
}

ID_INLINE void idClipModel::SetEntity( idEntity *newEntity ) {
	assert( !clip_queryPhase );
	entity = newEntity;
}

ID_INLINE idEntity *idClipModel::GetEntity() const {
	return entity;
}

ID_INLINE void idClipModel::SetId( int newId ) {
	assert( !clip_queryPhase );
	id = newId;
}

ID_INLINE int idClipModel::GetId() const {
	return id;
}

ID_INLINE void idClipModel::SetOwner( idEntity *newOwner ) {
	assert( !clip_queryPhase );
	owner = newOwner;
}

ID_INLINE idEntity *idClipModel::GetOwner() const {
	return owner;
}

ID_INLINE const idBounds &idClipModel::GetBounds() const {
	return bounds;
}

ID_INLINE const idBounds &idClipModel::GetAbsBounds() const {
	return absBounds;
}

ID_INLINE const idVec3 &idClipModel::GetOrigin() const {
	return origin;
}

ID_INLINE const idMat3 &idClipModel::GetAxis() const {
	return axis;
}

ID_INLINE bool idClipModel::IsRenderModel() const {
	return ( renderModelHandle != -1 );
}

ID_INLINE bool idClipModel::IsTraceModel() const {
	return ( traceModelIndex != -1 );
}

ID_INLINE bool idClipModel::IsLinked() const {
	return ( clipLinks != NULL );
}

ID_INLINE bool idClipModel::IsEnabled() const {
	return enabled;
}

ID_INLINE bool idClipModel::IsEqual( const idTraceModel &trm ) const {
	return ( traceModelIndex != -1 && *GetCachedTraceModel( traceModelIndex ) == trm );
}

ID_INLINE const idTraceModel *idClipModel::GetTraceModel() const {
	if ( !IsTraceModel() ) {
		return NULL;
	}
	return idClipModel::GetCachedTraceModel( traceModelIndex );
}


//===============================================================
//
//	idClip
//
//===============================================================

enum clipMessageType_t {
	CLIP_MESSAGE_PRINT,
	CLIP_MESSAGE_WARNING,
	CLIP_MESSAGE_ERROR
};

// What a query said on a thread that may not print: the game thread prints it when the query phase ends.
struct clipQueryMessage_t {
	clipMessageType_t		type;
	int						order;				// of the context it was raised in
	idStr					text;
};

// The working state of the clip queries of one thread.
struct clipQueryContext_t {
	int						touchCount = 0;		// the stamp of the last listing
	const idClipModel * const *	skipModels = nullptr;	// of the query of a batch that runs: taken as disabled
	int						numSkipModels = 0;
	idList<int>				touchMarks;			// by idClipModel::index: the stamp of the listing that took the model
							// the blocks of idTouchList by the size of an element ([1] the wide ones), kept for the next list
	idList<void *>			lists[2];
	int						numListsUsed[2] = {};
							// statistics
	int						numTranslations = 0;
	int						numRotations = 0;
	int						numMotions = 0;
	int						numRenderModelTraces = 0;
	int						numContents = 0;
	int						numContacts = 0;
							// of RunQueries: [0] on the calling thread, [1] as jobs
	int						numBatches[2] = {};
	int						numBatchQueries[2] = {};
	int						maxBatchQueries[2] = {};
							// kept for the game thread, in the order they were raised
	idList<clipQueryMessage_t>	messages;
	int						numMessagesDropped = 0;
	bool					hasError = false;
	int						order = 0;			// among the contexts, by the first query of their threads

							~clipQueryContext_t();
	void					AddList( int wide );
	void					ClearStatistics();
};

extern thread_local clipQueryContext_t *clip_threadContext;

ID_INLINE void clipQueryContext_t::ClearStatistics() {
	numRotations = numTranslations = numMotions = numRenderModelTraces = numContents = numContacts = 0;
	for ( int i = 0; i < 2; i++ ) {
		numBatches[i] = numBatchQueries[i] = maxBatchQueries[i] = 0;
	}
}

// A list for MAX_GENTITIES elements, from the query context of the thread, in place of an array on the stack.
// The lists are a stack: the one taken last is given back first. The elements are not initialized.
template< class type >
class idTouchList {
public:
							idTouchList();		// of the calling thread
	explicit				idTouchList( clipQueryContext_t &ctx );
							~idTouchList();
							idTouchList( const idTouchList & ) = delete;
	idTouchList &			operator=( const idTouchList & ) = delete;

							operator type *() const { return list; }

private:
	// a block holds MAX_GENTITIES elements of one pointer, a wide one of CLIP_LIST_WIDE_SIZE
	static constexpr int	WIDE = ( sizeof( type ) > sizeof( void * ) ) ? 1 : 0;

	clipQueryContext_t &	ctx;
	type *					list;
};

inline constexpr size_t CLIP_LIST_WIDE_SIZE = 3 * sizeof( void * );

using idClipModelList = idTouchList<idClipModel *>;
using idEntityList = idTouchList<idEntity *>;

template< class type >
ID_INLINE idTouchList<type>::idTouchList( clipQueryContext_t &ctx_ ) : ctx( ctx_ ) {
	static_assert( sizeof( type ) <= CLIP_LIST_WIDE_SIZE && alignof( type ) <= alignof( void * ) && std::is_trivially_destructible_v<type> );
	if ( ctx.numListsUsed[WIDE] == ctx.lists[WIDE].Num() ) {
		ctx.AddList( WIDE );
	}
	list = static_cast<type *>( ctx.lists[WIDE][ctx.numListsUsed[WIDE]++] );
}

template< class type >
ID_INLINE idTouchList<type>::~idTouchList() {
	assert( ctx.numListsUsed[WIDE] > 0 && ctx.lists[WIDE][ctx.numListsUsed[WIDE] - 1] == list );
	ctx.numListsUsed[WIDE]--;
}

enum clipQueryKind_t {
	CLIP_QUERY_TRANSLATION,
	CLIP_QUERY_ROTATION,
	CLIP_QUERY_CONTENTS,
	CLIP_QUERY_CONTACTS
};

// One query of idClip::RunQueries: the arguments of idClip::Translation, Rotation, Contents or Contacts.
// What it points to is read on other threads: it stays as it is until RunQueries returns.
struct clipQuery_t {
	clipQueryKind_t			kind;
	int						contentMask;
	const idClipModel *		mdl;				// nullptr asks with a point
	const idEntity *		passEntity;
	idVec3					start;
	idVec3					end;				// translation
	idRotation				rotation;			// rotation
	idMat3					trmAxis;
	idVec6					dir;				// contacts
	float					depth;				// contacts
	contactInfo_t *			contacts;			// contacts: room for maxContacts, of this query alone
	int						maxContacts;
	const idClipModel * const *	skipModels;		// clip models this query takes as disabled, whatever they are
	int						numSkipModels;
};

struct clipQueryResult_t {
	trace_t					trace;				// translation, rotation
	int						count;				// the contents, or the number of contacts
};

struct clipQueryChunk_t {
	const idClip *			clip;
	const clipQuery_t *		queries;
	clipQueryResult_t *		results;
	int						num;
};

class idClip {

	friend class idClipModel;

public:
							idClip();

	void					Init();
	void					Shutdown();

	// Between Begin and End the clip world and the collision models are only read, and any thread may ask.
	// End prints what the queries of other threads said, by context and then in the order raised,
	// and raises the first of their errors. Both are for the game thread; phases do not nest.
	void					BeginQueryPhase();
	void					EndQueryPhase();
	static bool				InQueryPhase() { return clip_queryPhase; }

	// Asks queries that do not depend on each other; results[i] is the answer of queries[i]. With g_parallelQueries
	// a batch of g_parallelQueriesMin or more runs as jobs of the game's list in a query phase of its own, else,
	// and inside a job or a phase, on the calling thread. No translation or rotation may ask for render models.
	void					RunQueries( std::span<const clipQuery_t> queries, std::span<clipQueryResult_t> results );
	void					RunQuery( const clipQuery_t &query, clipQueryResult_t &result ) const;

	// clip versus the rest of the world
	bool					Translation( trace_t &results, const idVec3 &start, const idVec3 &end,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;
	bool					Rotation( trace_t &results, const idVec3 &start, const idRotation &rotation,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;
	bool					Motion( trace_t &results, const idVec3 &start, const idVec3 &end, const idRotation &rotation,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;
	int						Contacts( contactInfo_t *contacts, const int maxContacts, const idVec3 &start, const idVec6 &dir, const float depth,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;
	int						Contents( const idVec3 &start,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;

	// special case translations versus the rest of the world
	bool					TracePoint( trace_t &results, const idVec3 &start, const idVec3 &end,
								int contentMask, const idEntity *passEntity ) const;
	bool					TraceBounds( trace_t &results, const idVec3 &start, const idVec3 &end, const idBounds &bounds,
								int contentMask, const idEntity *passEntity ) const;

	// clip versus a specific clip model, at the place where it is
	void					TranslationModel( trace_t &results, const idVec3 &start, const idVec3 &end,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const;
	void					RotationModel( trace_t &results, const idVec3 &start, const idRotation &rotation,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const;
	int						ContactsModel( contactInfo_t *contacts, const int maxContacts, const idVec3 &start, const idVec6 &dir, const float depth,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const;
	int						ContentsModel( const idVec3 &start,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idClipModel *model ) const;

	// clip versus all entities but not the world
	void					TranslationEntities( trace_t &results, const idVec3 &start, const idVec3 &end,
								const idClipModel *mdl, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;

	// get a contact feature
	bool					GetModelContactFeature( const contactInfo_t &contact, const idClipModel *clipModel, idFixedWinding &winding ) const;

	// get entities/clip models within or touching the given bounds
	int						EntitiesTouchingBounds( const idBounds &bounds, int contentMask, idEntity **entityList, int maxCount ) const;
	int						ClipModelsTouchingBounds( const idBounds &bounds, int contentMask, idClipModel **clipModelList, int maxCount ) const;

	const idBounds &		GetWorldBounds() const;
	idClipModel *			DefaultClipModel();

							// stats and debug drawing: the statistics are those of the calling thread
	void					PrintStatistics() const;
	void					DrawClipModels( const idVec3 &eye, const float radius, const idEntity *passEntity ) const;
	bool					DrawModelContactFeature( const contactInfo_t &contact, const idClipModel *clipModel, int lifetime ) const;

							// the working state of the queries of the calling thread, made at its first query
	static clipQueryContext_t &	QueryContext();
	static clipQueryContext_t &	MakeQueryContext();

private:
	int						numClipSectors;
	struct clipSector_s *	clipSectors;
	idBounds				worldBounds;
	idClipModel				defaultClipModel;

	static const int		MAX_QUERY_CHUNKS = 32;
	clipQueryChunk_t		queryChunks[MAX_QUERY_CHUNKS];	// the jobs of RunQueries

private:
	struct clipSector_s *	CreateClipSectors_r( const int depth, const idBounds &bounds, idVec3 &maxSector );
	void					ClipModelsTouchingBounds_r( const struct clipSector_s *node, struct listParms_s &parms ) const;
	int						ClipModelsTouchingBounds( clipQueryContext_t &ctx, const idBounds &bounds, int contentMask, idClipModel **clipModelList, int maxCount ) const;
	const idTraceModel *	TraceModelForClipModel( const idClipModel *mdl ) const;
	int						GetTraceClipModels( clipQueryContext_t &ctx, const idBounds &bounds, int contentMask, const idEntity *passEntity, idClipModel **clipModelList ) const;
	void					TraceRenderModel( trace_t &trace, const idVec3 &start, const idVec3 &end, const float radius, const idMat3 &axis, const idClipModel *touch ) const;
	bool					TranslationTrm( clipQueryContext_t &ctx, trace_t &results, const idVec3 &start, const idVec3 &end,
								const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idEntity *passEntity ) const;

							// one query of the collision model manager against a clip model that is no render model
	static void				TranslationTouch( trace_t &trace, const idVec3 &start, const idVec3 &end,
								const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch );
	static void				RotationTouch( trace_t &trace, const idVec3 &start, const idRotation &rotation,
								const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch );
	static int				ContactsTouch( contactInfo_t *contacts, const int maxContacts, const idVec3 &start, const idVec6 &dir, const float depth,
								const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch );
	static int				ContentsTouch( const idVec3 &start,
								const idTraceModel *trm, const idMat3 &trmAxis, int contentMask, const idClipModel *touch );
};


ID_INLINE bool idClip::TracePoint( trace_t &results, const idVec3 &start, const idVec3 &end, int contentMask, const idEntity *passEntity ) const {
	Translation( results, start, end, NULL, mat3_identity, contentMask, passEntity );
	return ( results.fraction < 1.0f );
}

ID_INLINE clipQueryContext_t &idClip::QueryContext() {
	// outside a query phase only the game thread asks
	assert( clip_queryPhase || idLib::IsGameThread() );
	clipQueryContext_t *ctx = clip_threadContext;
	return ( ctx != nullptr ) ? *ctx : MakeQueryContext();
}

template< class type >
ID_INLINE idTouchList<type>::idTouchList() : idTouchList( idClip::QueryContext() ) {
}

ID_INLINE const idBounds & idClip::GetWorldBounds() const {
	return worldBounds;
}

ID_INLINE idClipModel *idClip::DefaultClipModel() {
	return &defaultClipModel;
}

#endif /* !__CLIP_H__ */
