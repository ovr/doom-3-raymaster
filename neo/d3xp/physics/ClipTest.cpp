// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../Game_local.h"

/*
===============================================================================

	testTraces <n> [seed] asks the clip world n pseudo-random queries of every
	kind in the running map and prints a hash of all the answers. The queries
	depend only on the seed and on the game state, so the same tic of the same
	demo gives the same hash: the reference for changes of the collision code.

	Most queries start near an entity, the rest anywhere in the world bounds.
	No query asks for render models (CONTENTS_RENDERMODEL): those go to the
	render world.

===============================================================================
*/

namespace {

enum traceTestKind_t {
	TT_POINT,
	TT_TRANSLATION,
	TT_ROTATION,
	TT_CONTENTS,
	TT_CONTACTS,
	TT_BOUNDS,
	TT_TOUCHING,
	TT_NUM_KINDS
};

const char * const kindNames[TT_NUM_KINDS] = { "point", "translation", "rotation", "contents", "contacts", "bounds", "touching" };

const int NUM_SHAPES = 4;
const int NUM_BOUNDS = 4;
const int MAX_TEST_CONTACTS = 8;
const int MAX_TEST_TOUCHING = 64;

struct traceTestQuery_t {
	int			kind;
	int			shape;
	int			contentMask;
	idVec3		start;
	idVec3		end;
	idMat3		axis;
	idVec3		rotationVec;
	float		rotationAngle;
	idBounds	bounds;
};

// a contact without its pointers
struct traceTestContact_t {
	int			type;
	idVec3		point;
	idVec3		normal;
	float		dist;
	int			contents;
	int			material;
	int			modelFeature;
	int			trmFeature;
	int			entityNum;
	int			id;
};

// what a query answered; the array of these is hashed, so every byte is set
struct traceTestResult_t {
	int					kind;
	int					count;			// contents, or the number of contacts or of clip models
	int					listHash;		// the contacts or the clip models, in the order they came
	float				fraction;
	idVec3				endpos;
	idMat3				endAxis;
	traceTestContact_t	contact;
};

void PackContact( const contactInfo_t & c, traceTestContact_t & packed ) {
	packed.type = c.type;
	packed.point = c.point;
	packed.normal = c.normal;
	packed.dist = c.dist;
	packed.contents = c.contents;
	packed.material = ( c.material != nullptr ) ? idStr::Hash( c.material->GetName() ) : 0;
	// the feature of a polygon is taken from its address
	packed.modelFeature = ( c.type == CONTACT_TRMVERTEX ) ? 0 : c.modelFeature;
	packed.trmFeature = c.trmFeature;
	packed.entityNum = c.entityNum;
	packed.id = c.id;
}

void PackTrace( const trace_t & trace, traceTestResult_t & result ) {
	result.fraction = trace.fraction;
	result.endpos = trace.endpos;
	result.endAxis = trace.endAxis;
	if ( trace.fraction < 1.0f ) {
		PackContact( trace.c, result.contact );
	}
}

idMat3 RandomAxis( idRandom2 & random ) {
	return idAngles( random.CRandomFloat() * 180.0f, random.CRandomFloat() * 180.0f, random.CRandomFloat() * 180.0f ).ToMat3();
}

idVec3 RandomDirection( idRandom2 & random ) {
	idVec3 dir( random.CRandomFloat(), random.CRandomFloat(), random.CRandomFloat() );
	if ( dir.Normalize() < 0.01f ) {
		dir.Set( 0.0f, 0.0f, -1.0f );
	}
	return dir;
}

void MakeQueries( idList<traceTestQuery_t> & queries, int num, unsigned long seed ) {
	static const int masks[] = { MASK_SOLID, MASK_PLAYERSOLID, MASK_MONSTERSOLID, MASK_SHOT_BOUNDINGBOX };
	static const float boundSizes[NUM_BOUNDS] = { 2.0f, 8.0f, 16.0f, 40.0f };

	idList<idVec3> origins;
	for ( idEntity * ent = gameLocal.spawnedEntities.Next(); ent != nullptr; ent = ent->spawnNode.Next() ) {
		origins.Append( ent->GetPhysics()->GetOrigin() );
	}
	const idBounds & world = gameLocal.clip.GetWorldBounds();

	idRandom2 random( seed );
	queries.SetNum( num );
	for ( int i = 0; i < num; i++ ) {
		traceTestQuery_t & q = queries[i];
		q.kind = i % TT_NUM_KINDS;
		q.shape = random.RandomInt( NUM_SHAPES - 1 );
		q.contentMask = masks[ random.RandomInt( 3 ) ];
		if ( origins.Num() > 0 && random.RandomInt( 3 ) != 0 ) {
			q.start = origins[ random.RandomInt( origins.Num() - 1 ) ] + RandomDirection( random ) * ( random.RandomFloat() * 192.0f );
		} else {
			for ( int axis = 0; axis < 3; axis++ ) {
				q.start[axis] = world[0][axis] + random.RandomFloat() * ( world[1][axis] - world[0][axis] );
			}
		}
		q.end = q.start + RandomDirection( random ) * ( 8.0f + random.RandomFloat() * 504.0f );
		q.axis = ( random.RandomInt( 1 ) != 0 ) ? RandomAxis( random ) : mat3_identity;
		q.rotationVec = RandomDirection( random );
		q.rotationAngle = random.CRandomFloat() * 120.0f;
		const float size = boundSizes[ random.RandomInt( NUM_BOUNDS - 1 ) ];
		q.bounds = idBounds( idVec3( -size, -size, -size ), idVec3( size, size, size ) );
	}
}

void RunQuery( const traceTestQuery_t & q, idClipModel * const * shapes, traceTestResult_t & result ) {
	idClip & clip = gameLocal.clip;
	const idClipModel * shape = shapes[q.shape];
	trace_t trace;

	result.kind = q.kind;
	switch ( q.kind ) {
		case TT_POINT:
			clip.TracePoint( trace, q.start, q.end, q.contentMask, nullptr );
			PackTrace( trace, result );
			break;
		case TT_TRANSLATION:
			clip.Translation( trace, q.start, q.end, shape, q.axis, q.contentMask, nullptr );
			PackTrace( trace, result );
			break;
		case TT_ROTATION: {
			const idRotation rotation( q.start + q.axis[0] * 12.0f, q.rotationVec, q.rotationAngle );
			clip.Rotation( trace, q.start, rotation, shape, q.axis, q.contentMask, nullptr );
			PackTrace( trace, result );
			break;
		}
		case TT_CONTENTS:
			result.count = clip.Contents( q.start, shape, q.axis, q.contentMask, nullptr );
			break;
		case TT_CONTACTS: {
			// dropped onto what is below, so that there is something to touch
			clip.Translation( trace, q.start, q.start - idVec3( 0.0f, 0.0f, 512.0f ), shape, q.axis, q.contentMask, nullptr );
			idVec6 dir;
			dir.SubVec3( 0 ).Set( 0.0f, 0.0f, -1.0f );
			dir.SubVec3( 1 ).Zero();
			contactInfo_t contacts[MAX_TEST_CONTACTS];
			traceTestContact_t packed[MAX_TEST_CONTACTS];
			memset( packed, 0, sizeof( packed ) );
			result.count = clip.Contacts( contacts, MAX_TEST_CONTACTS, trace.endpos, dir, CONTACT_EPSILON, shape, q.axis, q.contentMask, nullptr );
			for ( int i = 0; i < result.count; i++ ) {
				PackContact( contacts[i], packed[i] );
			}
			result.listHash = MD4_BlockChecksum( packed, sizeof( packed ) );
			result.endpos = trace.endpos;
			break;
		}
		case TT_BOUNDS:
			clip.TraceBounds( trace, q.start, q.end, q.bounds, q.contentMask, nullptr );
			PackTrace( trace, result );
			break;
		case TT_TOUCHING: {
			idClipModel * touching[MAX_TEST_TOUCHING];
			int ids[MAX_TEST_TOUCHING * 2];
			memset( ids, 0, sizeof( ids ) );
			result.count = clip.ClipModelsTouchingBounds( q.bounds.Translate( q.start ).Expand( 48.0f ), q.contentMask, touching, MAX_TEST_TOUCHING );
			for ( int i = 0; i < result.count; i++ ) {
				ids[i * 2 + 0] = ( touching[i]->GetEntity() != nullptr ) ? touching[i]->GetEntity()->entityNumber : -1;
				ids[i * 2 + 1] = touching[i]->GetId();
			}
			result.listHash = MD4_BlockChecksum( ids, sizeof( ids ) );
			break;
		}
	}
}

}	// namespace

CONSOLE_COMMAND( testTraces, "asks the clip world <n> pseudo-random queries and prints a hash of the answers", 0 ) {
	if ( args.Argc() < 2 || gameLocal.GameState() != GAMESTATE_ACTIVE ) {
		gameLocal.Printf( "usage: testTraces <n> [seed], with a map running\n" );
		return;
	}
	const int num = idMath::ClampInt( 1, 10000000, atoi( args.Argv( 1 ) ) );
	const unsigned long seed = ( args.Argc() > 2 ) ? strtoul( args.Argv( 2 ), nullptr, 10 ) : 1;

	// not kept through a save: the trace model cache of the game stays as it was
	idTraceModel trm;
	idClipModel * shapes[NUM_SHAPES];
	trm.SetupBox( 16.0f );
	shapes[0] = new (TAG_PHYSICS_CLIP_ENTITY) idClipModel( trm, false );
	trm.SetupBox( idBounds( idVec3( -16.0f, -16.0f, 0.0f ), idVec3( 16.0f, 16.0f, 74.0f ) ) );
	shapes[1] = new (TAG_PHYSICS_CLIP_ENTITY) idClipModel( trm, false );
	trm.SetupOctahedron( 24.0f );
	shapes[2] = new (TAG_PHYSICS_CLIP_ENTITY) idClipModel( trm, false );
	trm.SetupCylinder( 48.0f, 24.0f, 8 );
	shapes[3] = new (TAG_PHYSICS_CLIP_ENTITY) idClipModel( trm, false );

	idList<traceTestQuery_t> queries;
	MakeQueries( queries, num, seed );

	idList<traceTestResult_t> results;
	results.SetNum( num );
	memset( results.Ptr(), 0, num * sizeof( traceTestResult_t ) );

	uint64 microseconds[TT_NUM_KINDS] = {};
	int counts[TT_NUM_KINDS] = {};
	int hits[TT_NUM_KINDS] = {};
	for ( int i = 0; i < num; i++ ) {
		const uint64 start = Sys_Microseconds();
		RunQuery( queries[i], shapes, results[i] );
		const int kind = queries[i].kind;
		microseconds[kind] += Sys_Microseconds() - start;
		counts[kind]++;
		const bool counted = ( kind == TT_CONTENTS || kind == TT_CONTACTS || kind == TT_TOUCHING );
		hits[kind] += counted ? ( results[i].count != 0 ) : ( results[i].fraction < 1.0f );
	}

	for ( int i = 0; i < NUM_SHAPES; i++ ) {
		delete shapes[i];
	}

	gameLocal.Printf( "testTraces: %d queries, seed %lu, %s at time %d\n", num, seed, gameLocal.GetMapName(), gameLocal.time );
	uint64 total = 0;
	for ( int kind = 0; kind < TT_NUM_KINDS; kind++ ) {
		total += microseconds[kind];
		gameLocal.Printf( "  %-12s %8d  hit %8d  %8.2f ms  %6.2f us each\n", kindNames[kind], counts[kind], hits[kind],
			microseconds[kind] * 0.001f, counts[kind] > 0 ? static_cast<float>( microseconds[kind] ) / counts[kind] : 0.0f );
	}
	const unsigned long hash = MD4_BlockChecksum( results.Ptr(), num * sizeof( traceTestResult_t ) );
	gameLocal.Printf( "testTraces: hash %08lx of %d results, %.2f ms\n", hash, num, total * 0.001f );
}
