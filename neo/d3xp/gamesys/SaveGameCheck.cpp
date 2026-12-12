// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "../../idlib/precompiled.h"

#include <memory>

#include "../Game_local.h"

/*
===============================================================================

	Checks of the savegame code.

	testSaveGame saves, loads that save and saves again before the first tic: the
	two streams must be the same bytes. What differs is named by object and by the
	class whose Save wrote it.

	dumpSaveGame <name> writes the stream and its regions to sgtest/<name>.* in
	fs_savepath, for tools/gametest/compare_saves.py to compare two runs.

===============================================================================
*/

namespace {

std::unique_ptr<saveSnapshot_t> reference; // the save a running testSaveGame compares with
bool armed = false;

struct levelDiff_t {
	idStr level;
	int regions = 0;
	idStr first;
};

void Capture( saveSnapshot_t & snapshot ) {
	snapshot.save.SetGranularity( 1 << 20 );
	snapshot.strings.SetGranularity( 1 << 16 );
	snapshot.regions.SetGranularity( 1 << 12 );
	snapshot.fields.SetGranularity( 1 << 18 );
	gameLocal.WriteSaveState( &snapshot.save, &snapshot.strings, &snapshot );
}

int RegionEnd( const saveSnapshot_t & snapshot, int index ) {
	return ( index + 1 < snapshot.regions.Num() ) ? snapshot.regions[index + 1].offset : snapshot.save.Length();
}

// "File.cpp:123" of the Write call that wrote the byte at offset
idStr FieldAt( const saveSnapshot_t & snapshot, int offset ) {
	int low = 0;
	int high = snapshot.fields.Num() - 1;
	while ( low < high ) {
		const int mid = ( low + high + 1 ) / 2;
		if ( snapshot.fields[mid].offset <= offset ) {
			low = mid;
		} else {
			high = mid - 1;
		}
	}
	if ( high < 0 || snapshot.fields[low].offset > offset ) {
		return "?";
	}
	// the innermost Write, then the calls around it
	idStr text;
	int depth = snapshot.fields[low].depth + 1;
	for ( int i = low; i >= 0 && depth > 0; i-- ) {
		if ( snapshot.fields[i].depth < depth ) {
			depth = snapshot.fields[i].depth;
			idStr file = snapshot.fields[i].file;
			file.StripPath();
			text = va( "%s:%d%s%s", file.c_str(), snapshot.fields[i].line, text.IsEmpty() ? "" : " > ", text.c_str() );
		}
	}
	return text;
}

idStr HexBytes( const byte * data, int length ) {
	idStr text;
	for ( int i = 0; i < length; i++ ) {
		text += va( "%02x", data[i] );
	}
	return text;
}

// Returns the number of regions that differ and prints them grouped by class level.
int Compare( const char * title, const saveSnapshot_t & a, const saveSnapshot_t & b ) {
	constexpr int MAX_LINES = 60;
	constexpr int HEX_BYTES = 8;
	const byte * dataA = reinterpret_cast<const byte *>( a.save.GetDataPtr() );
	const byte * dataB = reinterpret_cast<const byte *>( b.save.GetDataPtr() );

	// a region of b by its object and class level
	idHashIndex index( 4096, b.regions.Num() );
	idList<bool> matched;
	matched.AssureSize( b.regions.Num(), false );
	for ( int i = 0; i < b.regions.Num(); i++ ) {
		index.Add( index.GenerateKey( b.regions[i].level.c_str(), false ) ^ b.regions[i].id, i );
	}

	idList<levelDiff_t> diffs;
	int differing = 0;
	int onlyFirst = 0;
	const int numRegions = a.regions.Num();
	for ( int i = 0; i < numRegions; i++ ) {
		const saveRegion_t & ra = a.regions[i];
		int other = -1;
		for ( int j = index.First( index.GenerateKey( ra.level.c_str(), false ) ^ ra.id ); j != -1; j = index.Next( j ) ) {
			if ( !matched[j] && b.regions[j].id == ra.id && b.regions[j].level == ra.level ) {
				other = j;
				break;
			}
		}
		if ( other < 0 ) {
			onlyFirst++;
			gameLocal.Printf( "  only in the first save: %s '%s' (%s)\n", ra.objectClass.c_str(), ra.name.c_str(), ra.level.c_str() );
			continue;
		}
		matched[other] = true;
		const saveRegion_t & rb = b.regions[other];
		const int lengthA = RegionEnd( a, i ) - ra.offset;
		const int lengthB = RegionEnd( b, other ) - rb.offset;
		const int common = Min( lengthA, lengthB );
		int at = 0;
		while ( at < common && dataA[ra.offset + at] == dataB[rb.offset + at] ) {
			at++;
		}
		if ( at == lengthA && at == lengthB ) {
			continue;
		}
		differing++;
		levelDiff_t * diff = nullptr;
		for ( int j = 0; j < diffs.Num(); j++ ) {
			if ( diffs[j].level == ra.level ) {
				diff = &diffs[j];
				break;
			}
		}
		if ( diff == nullptr ) {
			diff = &diffs.Alloc();
			diff->level = ra.level;
			const int shown = Min( HEX_BYTES, common - at );
			diff->first.Format( "%s '%s' at %s, +%d of %d/%d bytes: %s | %s", ra.objectClass.c_str(), ra.name.c_str(),
				FieldAt( a, ra.offset + at ).c_str(), at, lengthA, lengthB, HexBytes( dataA + ra.offset + at, shown ).c_str(),
				HexBytes( dataB + rb.offset + at, shown ).c_str() );
		}
		diff->regions++;
	}

	int onlySecond = 0;
	for ( int i = 0; i < b.regions.Num(); i++ ) {
		if ( !matched[i] ) {
			onlySecond++;
			const saveRegion_t & rb = b.regions[i];
			gameLocal.Printf( "  only in the second save: %s '%s' (%s)\n", rb.objectClass.c_str(), rb.name.c_str(), rb.level.c_str() );
		}
	}

	if ( differing == 0 && onlyFirst == 0 && onlySecond == 0 ) {
		gameLocal.Printf( "%s: PASS, %d bytes in %d regions are the same\n", title, a.save.Length(), a.regions.Num() );
		return 0;
	}
	gameLocal.Printf( "%s: FAIL, %d of %d regions differ in %d classes, %d only in the first save, %d only in the second\n", title,
		differing, numRegions, diffs.Num(), onlyFirst, onlySecond );
	for ( int i = 0; i < diffs.Num() && i < MAX_LINES; i++ ) {
		gameLocal.Printf( "  %s: %d, first %s\n", diffs[i].level.c_str(), diffs[i].regions, diffs[i].first.c_str() );
	}
	return differing + onlyFirst + onlySecond;
}

void WriteFile( const char * path, const void * data, int length ) {
	idFile * file = fileSystem->OpenFileWrite( path, "fs_savepath" );
	if ( file == nullptr ) {
		gameLocal.Warning( "can't write %s", path );
		return;
	}
	file->Write( data, length );
	fileSystem->CloseFile( file );
}

void Dump( const char * name, const saveSnapshot_t & snapshot ) {
	WriteFile( va( "sgtest/%s.save", name ), snapshot.save.GetDataPtr(), snapshot.save.Length() );
	WriteFile( va( "sgtest/%s.strings", name ), snapshot.strings.GetDataPtr(), snapshot.strings.Length() );
	if ( idFile * file = fileSystem->OpenFileWrite( va( "sgtest/%s.regions", name ), "fs_savepath" ) ) {
		for ( int i = 0; i < snapshot.regions.Num(); i++ ) {
			const saveRegion_t & region = snapshot.regions[i];
			file->Printf( "%d\t%d\t%s\t%s\t%s\n", region.offset, region.id, region.objectClass.c_str(), region.level.c_str(),
				region.name.c_str() );
		}
		fileSystem->CloseFile( file );
	}
	if ( idFile * file = fileSystem->OpenFileWrite( va( "sgtest/%s.fields", name ), "fs_savepath" ) ) {
		for ( int i = 0; i < snapshot.fields.Num(); i++ ) {
			idStr source = snapshot.fields[i].file;
			source.StripPath();
			file->Printf( "%d\t%s:%d\t%d\n", snapshot.fields[i].offset, source.c_str(), snapshot.fields[i].line, snapshot.fields[i].depth );
		}
		fileSystem->CloseFile( file );
	}
	gameLocal.Printf( "dumpSaveGame: sgtest/%s, %d bytes in %d regions\n", name, snapshot.save.Length(), snapshot.regions.Num() );
}

} // namespace

idCVar g_saveGameCheckDump( "g_saveGameCheckDump", "", CVAR_GAME, "a name: testSaveGame also writes its two saves to sgtest/<name>_before and _after" );

/*
================
SaveGameCheck_AfterSave
================
*/
void SaveGameCheck_AfterSave() {
	if ( !armed || reference != nullptr ) {
		return;
	}
	reference = std::make_unique<saveSnapshot_t>();
	Capture( *reference );
	// saving must not change what is saved
	saveSnapshot_t again;
	Capture( again );
	Compare( "testSaveGame: save twice", *reference, again );
}

/*
================
SaveGameCheck_AfterRestore
================
*/
void SaveGameCheck_AfterRestore() {
	if ( !armed || reference == nullptr ) {
		return;
	}
	saveSnapshot_t restored;
	Capture( restored );
	Compare( "testSaveGame: save, load, save", *reference, restored );
	if ( g_saveGameCheckDump.GetString()[0] != '\0' ) {
		const idStr name = g_saveGameCheckDump.GetString();
		Dump( name + "_before", *reference );
		Dump( name + "_after", restored );
	}
	reference.reset();
	armed = false;
}

CONSOLE_COMMAND( testSaveGame, "saves, loads the save and compares it with a second save", 0 ) {
	if ( gameLocal.GameState() != GAMESTATE_ACTIVE || gameLocal.GetLocalPlayer() == nullptr ) {
		gameLocal.Printf( "testSaveGame: no map is running\n" );
		return;
	}
	reference.reset();
	armed = true;
	// saved now, before the next tic; the finished save joins the list that loadGame reads a frame
	// or two later
	cmdSystem->BufferCommandText( CMD_EXEC_NOW, "saveGame sgtest\n" );
	cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "wait 5\nloadGame sgtest\n" );
}

CONSOLE_COMMAND( dumpSaveGame, "writes the save stream and its regions to sgtest/<name>", 0 ) {
	if ( args.Argc() < 2 || gameLocal.GetLocalPlayer() == nullptr ) {
		gameLocal.Printf( "usage: dumpSaveGame <name>, with a map running\n" );
		return;
	}
	saveSnapshot_t snapshot;
	Capture( snapshot );
	Dump( args.Argv( 1 ), snapshot );
}
