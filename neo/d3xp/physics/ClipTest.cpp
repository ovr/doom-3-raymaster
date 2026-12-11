// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include "../Game_local.h"

#include <atomic>

/*
===============================================================================

	testTraces <n> [seed] [threads] asks the clip world n pseudo-random queries
	of every kind in the running map and prints a hash of all the answers. The
	queries depend only on the seed and on the game state, so the same tic of
	the same demo gives the same hash: the reference for changes of the
	collision code.

	Most queries start near an entity, the rest anywhere in the world bounds.
	No query asks for render models (CONTENTS_RENDERMODEL): those go to the
	render world.

	The queries that idClip::RunQueries has a kind for are then asked through
	it, as jobs (g_parallelQueries 1) and on the calling thread (0), the others
	as before: every answer has to equal the one of the first pass byte for byte.

	With threads > 1 the same queries are then asked in a query phase by that
	many threads, twice: split among them (query i by thread i % threads), and
	all of them by every thread. Every answer has to equal the one of the game
	thread byte for byte. MSVC has no thread sanitizer: this and the asserts of
	the query phase are what guards the queries against shared state.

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

const int MAX_TEST_THREADS = 32;
// The stack asked for is that of a job thread; a test thread marks a part of it to see how deep its queries go.
const int TEST_THREAD_STACK = 1024 * 1024;
const int TEST_STACK_PROBE = 768 * 1024;
const byte TEST_STACK_FILL = 0xa5;

struct traceTestQuery_t {
	int kind;
	int shape;
	int contentMask;
	idVec3 start;
	idVec3 end;
	idMat3 axis;
	idVec3 rotationVec;
	float rotationAngle;
	idBounds bounds;
};

// a contact without its pointers
struct traceTestContact_t {
	int type;
	idVec3 point;
	idVec3 normal;
	float dist;
	int contents;
	int material;
	int modelFeature;
	int trmFeature;
	int entityNum;
	int id;
};

// what a query answered; the array of these is hashed, so every byte is set
struct traceTestResult_t {
	int kind;
	int count;	  // contents, or the number of contacts or of clip models
	int listHash; // the contacts or the clip models, in the order they came
	float fraction;
	idVec3 endpos;
	idMat3 endAxis;
	traceTestContact_t contact;
};

void PackContact( const contactInfo_t & c, traceTestContact_t & packed ) {
	packed.type = c.type;
	packed.point = c.point;
	packed.normal = c.normal;
	packed.dist = c.dist;
	packed.contents = c.contents;
	packed.material = ( c.material != nullptr ) ? idStr::Hash( c.material->GetName() ) : 0;
	packed.modelFeature = c.modelFeature;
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
		q.contentMask = masks[random.RandomInt( 3 )];
		if ( origins.Num() > 0 && random.RandomInt( 3 ) != 0 ) {
			q.start = origins[random.RandomInt( origins.Num() - 1 )] + RandomDirection( random ) * ( random.RandomFloat() * 192.0f );
		} else {
			for ( int axis = 0; axis < 3; axis++ ) {
				q.start[axis] = world[0][axis] + random.RandomFloat() * ( world[1][axis] - world[0][axis] );
			}
		}
		q.end = q.start + RandomDirection( random ) * ( 8.0f + random.RandomFloat() * 504.0f );
		q.axis = ( random.RandomInt( 1 ) != 0 ) ? RandomAxis( random ) : mat3_identity;
		q.rotationVec = RandomDirection( random );
		q.rotationAngle = random.CRandomFloat() * 120.0f;
		const float size = boundSizes[random.RandomInt( NUM_BOUNDS - 1 )];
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

// Marks the stack below the caller and returns where the marks begin: what is called next writes over them.
__declspec( noinline ) const byte * FillStack() {
	volatile byte * stack = static_cast<volatile byte *>( _alloca( TEST_STACK_PROBE ) );
	for ( int i = 0; i < TEST_STACK_PROBE; i++ ) {
		stack[i] = TEST_STACK_FILL;
	}
	return const_cast<const byte *>( stack );
}

int StackUsed( const byte * low, const byte * top ) {
	const byte * p = low;
	while ( p < top && *p == TEST_STACK_FILL ) {
		p++;
	}
	return static_cast<int>( top - p );
}

struct traceTestGate_t {
	std::atomic<int> ready = 0;
	std::atomic<int> go = 0;
	std::atomic<int> done = 0;
};

void WaitFor( std::atomic<int> & counter, int value ) {
	for ( int now = counter.load(); now < value; now = counter.load() ) {
		counter.wait( now );
	}
}

// Not a job: the test needs threads of its own, with the stack of the game thread.
class idTraceTestThread : public idSysThread {
public:
	const traceTestQuery_t * queries = nullptr;
	idClipModel * const * shapes = nullptr;
	traceTestResult_t * results = nullptr;
	int num = 0;
	int first = 0;
	int step = 1;
	traceTestGate_t * gate = nullptr;
	int stackUsed = 0;

private:
	int Run() override {
		byte top = 0;
		// before the next thread starts: the contexts are numbered in the order of the threads
		idClip::QueryContext();
		const byte * stackLow = FillStack();
		gate->ready++;
		gate->ready.notify_all();
		WaitFor( gate->go, 1 );
		for ( int i = first; i < num; i += step ) {
			RunQuery( queries[i], shapes, results[i] );
		}
		stackUsed = StackUsed( stackLow, &top );
		gate->done++;
		gate->done.notify_all();
		return 0;
	}
};

// Asks the queries on threads that start together: split, thread t asks the queries t, t + numThreads, ... into
// one array; else every thread asks all of them into an array of its own. Returns the microseconds until the last answer.
uint64 RunOnThreads( const idList<traceTestQuery_t> & queries, idClipModel * const * shapes, int numThreads, bool split, traceTestResult_t * results,
	int & stackUsed ) {
	traceTestGate_t gate;
	idTraceTestThread threads[MAX_TEST_THREADS];
	for ( int t = 0; t < numThreads; t++ ) {
		idTraceTestThread & thread = threads[t];
		thread.queries = queries.Ptr();
		thread.shapes = shapes;
		thread.num = queries.Num();
		thread.results = split ? results : results + t * queries.Num();
		thread.first = split ? t : 0;
		thread.step = split ? numThreads : 1;
		thread.gate = &gate;
		thread.StartThread( va( "testTraces_%d", t ), CORE_ANY, THREAD_NORMAL, TEST_THREAD_STACK );
		WaitFor( gate.ready, t + 1 );
	}
	const uint64 start = Sys_Microseconds();
	gate.go = 1;
	gate.go.notify_all();
	WaitFor( gate.done, numThreads );
	const uint64 elapsed = Sys_Microseconds() - start;
	for ( int t = 0; t < numThreads; t++ ) {
		threads[t].WaitForThread();
		stackUsed = Max( stackUsed, threads[t].stackUsed );
	}
	return elapsed;
}

// The queries as batches of idClip::RunQueries. A contacts query starts where its drop ended: the drops are in
// the first batch with the traces and the contents, the contacts in a second one.
struct traceTestBatch_t {
	idList<clipQuery_t> queries;
	idList<clipQueryResult_t> results;
	idList<int> indexes; // the test query of each
	idList<clipQuery_t> contactQueries;
	idList<clipQueryResult_t> contactResults;
	idList<int> contactIndexes;
	idList<contactInfo_t> contacts;
};

void MakeBatch( const idList<traceTestQuery_t> & queries, idClipModel * const * shapes, traceTestBatch_t & batch ) {
	for ( int i = 0; i < queries.Num(); i++ ) {
		const traceTestQuery_t & q = queries[i];
		if ( q.kind == TT_BOUNDS || q.kind == TT_TOUCHING ) {
			continue;
		}
		clipQuery_t query = {};
		query.contentMask = q.contentMask;
		query.mdl = ( q.kind == TT_POINT ) ? nullptr : shapes[q.shape];
		query.start = q.start;
		query.trmAxis = ( q.kind == TT_POINT ) ? mat3_identity : q.axis;
		switch ( q.kind ) {
			case TT_POINT:
			case TT_TRANSLATION:
				query.kind = CLIP_QUERY_TRANSLATION;
				query.end = q.end;
				break;
			case TT_ROTATION:
				query.kind = CLIP_QUERY_ROTATION;
				query.rotation = idRotation( q.start + q.axis[0] * 12.0f, q.rotationVec, q.rotationAngle );
				break;
			case TT_CONTENTS:
				query.kind = CLIP_QUERY_CONTENTS;
				break;
			case TT_CONTACTS: {
				query.kind = CLIP_QUERY_TRANSLATION;
				query.end = q.start - idVec3( 0.0f, 0.0f, 512.0f );
				clipQuery_t contacts = query;
				contacts.kind = CLIP_QUERY_CONTACTS;
				contacts.dir.SubVec3( 0 ).Set( 0.0f, 0.0f, -1.0f );
				contacts.dir.SubVec3( 1 ).Zero();
				contacts.depth = CONTACT_EPSILON;
				contacts.maxContacts = MAX_TEST_CONTACTS;
				batch.contactQueries.Append( contacts );
				batch.contactIndexes.Append( i );
				break;
			}
		}
		batch.queries.Append( query );
		batch.indexes.Append( i );
	}
	batch.results.SetNum( batch.queries.Num() );
	batch.contactResults.SetNum( batch.contactQueries.Num() );
	batch.contacts.SetNum( batch.contactQueries.Num() * MAX_TEST_CONTACTS );
	for ( int i = 0; i < batch.contactQueries.Num(); i++ ) {
		batch.contactQueries[i].contacts = batch.contacts.Ptr() + i * MAX_TEST_CONTACTS;
	}
}

// Fills the results as RunQuery does. Returns the microseconds inside idClip::RunQueries.
uint64 RunBatch( const idList<traceTestQuery_t> & queries, idClipModel * const * shapes, traceTestBatch_t & batch, traceTestResult_t * results ) {
	idClip & clip = gameLocal.clip;

	const uint64 start = Sys_Microseconds();
	clip.RunQueries( std::span( batch.queries.Ptr(), batch.queries.Num() ), std::span( batch.results.Ptr(), batch.results.Num() ) );
	uint64 elapsed = Sys_Microseconds() - start;

	int numDrops = 0;
	for ( int i = 0; i < batch.queries.Num(); i++ ) {
		const int kind = queries[batch.indexes[i]].kind;
		traceTestResult_t & result = results[batch.indexes[i]];
		result.kind = kind;
		if ( kind == TT_CONTACTS ) {
			batch.contactQueries[numDrops++].start = batch.results[i].trace.endpos;
		} else if ( kind == TT_CONTENTS ) {
			result.count = batch.results[i].count;
		} else {
			PackTrace( batch.results[i].trace, result );
		}
	}

	const uint64 contactsStart = Sys_Microseconds();
	clip.RunQueries( std::span( batch.contactQueries.Ptr(), batch.contactQueries.Num() ),
		std::span( batch.contactResults.Ptr(), batch.contactResults.Num() ) );
	elapsed += Sys_Microseconds() - contactsStart;

	for ( int i = 0; i < batch.contactQueries.Num(); i++ ) {
		traceTestResult_t & result = results[batch.contactIndexes[i]];
		traceTestContact_t packed[MAX_TEST_CONTACTS];
		memset( packed, 0, sizeof( packed ) );
		result.count = batch.contactResults[i].count;
		for ( int j = 0; j < result.count; j++ ) {
			PackContact( batch.contactQueries[i].contacts[j], packed[j] );
		}
		result.listHash = MD4_BlockChecksum( packed, sizeof( packed ) );
		result.endpos = batch.contactQueries[i].start;
	}

	for ( int i = 0; i < queries.Num(); i++ ) {
		if ( queries[i].kind == TT_BOUNDS || queries[i].kind == TT_TOUCHING ) {
			RunQuery( queries[i], shapes, results[i] );
		}
	}
	return elapsed;
}

int FirstDifference( const traceTestResult_t * a, const traceTestResult_t * b, int num ) {
	for ( int i = 0; i < num; i++ ) {
		if ( memcmp( &a[i], &b[i], sizeof( traceTestResult_t ) ) != 0 ) {
			return i;
		}
	}
	return -1;
}

} // namespace

CONSOLE_COMMAND( testTraces, "asks the clip world <n> pseudo-random queries and prints a hash of the answers; [threads] asks them on threads too", 0 ) {
	if ( args.Argc() < 2 || gameLocal.GameState() != GAMESTATE_ACTIVE ) {
		gameLocal.Printf( "usage: testTraces <n> [seed] [threads], with a map running\n" );
		return;
	}
	const int num = idMath::ClampInt( 1, 10000000, atoi( args.Argv( 1 ) ) );
	const unsigned long seed = ( args.Argc() > 2 ) ? strtoul( args.Argv( 2 ), nullptr, 10 ) : 1;
	const int numThreads = ( args.Argc() > 3 ) ? idMath::ClampInt( 1, MAX_TEST_THREADS, atoi( args.Argv( 3 ) ) ) : 1;

	// not kept through a save: the trace model cache of the game stays as it was
	idTraceModel trm;
	idClipModel * shapes[NUM_SHAPES];
	trm.SetupBox( 16.0f );
	shapes[0] = new ( TAG_PHYSICS_CLIP_ENTITY ) idClipModel( trm, false );
	trm.SetupBox( idBounds( idVec3( -16.0f, -16.0f, 0.0f ), idVec3( 16.0f, 16.0f, 74.0f ) ) );
	shapes[1] = new ( TAG_PHYSICS_CLIP_ENTITY ) idClipModel( trm, false );
	trm.SetupOctahedron( 24.0f );
	shapes[2] = new ( TAG_PHYSICS_CLIP_ENTITY ) idClipModel( trm, false );
	trm.SetupCylinder( 48.0f, 24.0f, 8 );
	shapes[3] = new ( TAG_PHYSICS_CLIP_ENTITY ) idClipModel( trm, false );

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

	// the batches: as jobs, then on this thread
	uint64 batchMicroseconds[2] = {};
	int batchDifference[2] = { -1, -1 };
	{
		traceTestBatch_t batch;
		MakeBatch( queries, shapes, batch );
		idList<traceTestResult_t> batched;
		batched.SetNum( num );
		const bool parallelQueries = g_parallelQueries.GetBool();
		for ( int pass = 0; pass < 2; pass++ ) {
			g_parallelQueries.SetBool( pass == 0 );
			memset( batched.Ptr(), 0, num * sizeof( traceTestResult_t ) );
			batchMicroseconds[pass] = RunBatch( queries, shapes, batch, batched.Ptr() );
			batchDifference[pass] = FirstDifference( results.Ptr(), batched.Ptr(), num );
		}
		g_parallelQueries.SetBool( parallelQueries );
	}

	// the shapes are made before the query phase and freed after it: both write
	uint64 splitMicroseconds = 0;
	uint64 allMicroseconds = 0;
	int splitDifference = -1;
	int allDifference = -1;
	int allDifferenceThread = 0;
	int stackUsed = 0;
	if ( numThreads > 1 ) {
		idList<traceTestResult_t> threaded;
		threaded.SetNum( num * numThreads );
		const size_t bytes = num * sizeof( traceTestResult_t );

		gameLocal.clip.BeginQueryPhase();
		memset( threaded.Ptr(), 0, bytes );
		splitMicroseconds = RunOnThreads( queries, shapes, numThreads, true, threaded.Ptr(), stackUsed );
		splitDifference = FirstDifference( results.Ptr(), threaded.Ptr(), num );

		memset( threaded.Ptr(), 0, bytes * numThreads );
		allMicroseconds = RunOnThreads( queries, shapes, numThreads, false, threaded.Ptr(), stackUsed );
		for ( int t = 0; t < numThreads && allDifference < 0; t++ ) {
			allDifference = FirstDifference( results.Ptr(), threaded.Ptr() + t * num, num );
			allDifferenceThread = t;
		}
		gameLocal.clip.EndQueryPhase();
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

	static const char * const batchNames[2] = { "jobs", "inline" };
	for ( int pass = 0; pass < 2; pass++ ) {
		if ( batchDifference[pass] >= 0 ) {
			gameLocal.Printf( "testTraces: batch: %s differs at query %d (%s)\n", batchNames[pass], batchDifference[pass],
				kindNames[queries[batchDifference[pass]].kind] );
		}
	}
	gameLocal.Printf( "testTraces: batch: jobs %s, inline %s; jobs %.2f ms, inline %.2f ms\n", batchDifference[0] < 0 ? "PASS" : "FAIL",
		batchDifference[1] < 0 ? "PASS" : "FAIL", batchMicroseconds[0] * 0.001f, batchMicroseconds[1] * 0.001f );

	if ( numThreads > 1 ) {
		gameLocal.Printf( "testTraces: threads %d: single %.2f ms, split %.2f ms, all %.2f ms; stack %d KB\n", numThreads, total * 0.001f,
			splitMicroseconds * 0.001f, allMicroseconds * 0.001f, ( stackUsed + 1023 ) / 1024 );
		if ( splitDifference >= 0 ) {
			gameLocal.Printf( "testTraces: threads %d: split differs at query %d (%s)\n", numThreads, splitDifference,
				kindNames[queries[splitDifference].kind] );
		}
		if ( allDifference >= 0 ) {
			gameLocal.Printf( "testTraces: threads %d: all differs at query %d (%s) of thread %d\n", numThreads, allDifference,
				kindNames[queries[allDifference].kind], allDifferenceThread );
		}
		gameLocal.Printf( "testTraces: threads %d: split %s, all %s\n", numThreads, splitDifference < 0 ? "PASS" : "FAIL",
			allDifference < 0 ? "PASS" : "FAIL" );
	}
}
