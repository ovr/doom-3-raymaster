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

#ifndef __SAVEGAME_H__
#define __SAVEGAME_H__

#include <source_location>

/*

Save game related helper classes.

*/

// Where one part of the save stream starts: an object's class level, or a named section.
struct saveRegion_t {
	int						offset = 0;
	int						object = 0;		// index in the object list, 0 for a section
	int						id = 0;			// the same for one object in two saves: its entity or thread number
	idStr					objectClass;
	idStr					level;			// the class whose Save wrote it, or the section's name
	idStr					name;			// the entity or thread
};

// Where one Write call of the game code starts in the stream.
struct saveField_t {
	int						offset = 0;
	const char *			file = nullptr;
	int						line = 0;
	int						depth = 0;		// 0 for a call of the game code, more for a Write inside a Write
};

// A save kept in memory with its regions, to compare two of them (testSaveGame, dumpSaveGame).
struct saveSnapshot_t {
	idFile_Memory			save;
	idFile_Memory			strings;
	idList<saveRegion_t>	regions;
	idList<saveField_t>		fields;
};

// SaveGameCheck.cpp: the hooks of testSaveGame
void SaveGameCheck_AfterSave();
void SaveGameCheck_AfterRestore();

class idSaveGame {
public:
							idSaveGame( idFile *savefile, idFile *stringFile, int inVersion );
							~idSaveGame();

	void					Close();

	// Makes a stream to compare, not to load: regions are appended to the list as it is written, an
	// object is written as its entity or thread number and a string as a hash of its text, so one
	// more object or string does not move every reference after it.
	void					SetCheckLog( saveSnapshot_t * snapshot );
	bool					IsCheckSave() const { return regionLog != nullptr; }
	void					MarkSection( const char * name );

	void					WriteDecls();
	
	void					AddObject( const idClass *obj );
	void					Resize( const int count ) { objects.Resize( count ); }
	void					WriteObjectList();

	void					Write( const void *buffer, int len, const std::source_location & loc = std::source_location::current() );
	void					WriteInt( const int value, const std::source_location & loc = std::source_location::current() );
	// a handle of the render world: its number is another after a load, only "has one" is state
	void					WriteHandle( const int value, const std::source_location & loc = std::source_location::current() );
	void					WriteJoint( const jointHandle_t value, const std::source_location & loc = std::source_location::current() );
	void					WriteShort( const short value, const std::source_location & loc = std::source_location::current() );
	void					WriteByte( const byte value, const std::source_location & loc = std::source_location::current() );
	void					WriteSignedChar( const signed char value, const std::source_location & loc = std::source_location::current() );
	void					WriteFloat( const float value, const std::source_location & loc = std::source_location::current() );
	void					WriteBool( const bool value, const std::source_location & loc = std::source_location::current() );
	void					WriteString( const char *string, const std::source_location & loc = std::source_location::current() );
	void					WriteVec2( const idVec2 &vec, const std::source_location & loc = std::source_location::current() );
	void					WriteVec3( const idVec3 &vec, const std::source_location & loc = std::source_location::current() );
	void					WriteVec4( const idVec4 &vec, const std::source_location & loc = std::source_location::current() );
	void					WriteVec6( const idVec6 &vec, const std::source_location & loc = std::source_location::current() );
	void					WriteWinding( const idWinding &winding, const std::source_location & loc = std::source_location::current() );
	void					WriteBounds( const idBounds &bounds, const std::source_location & loc = std::source_location::current() );
	void					WriteMat3( const idMat3 &mat, const std::source_location & loc = std::source_location::current() );
	void					WriteAngles( const idAngles &angles, const std::source_location & loc = std::source_location::current() );
	void					WriteObject( const idClass *obj, const std::source_location & loc = std::source_location::current() );
	void					WriteStaticObject( const idClass &obj, const std::source_location & loc = std::source_location::current() );
	void					WriteDict( const idDict *dict, const std::source_location & loc = std::source_location::current() );
	void					WriteMaterial( const idMaterial *material, const std::source_location & loc = std::source_location::current() );
	void					WriteSkin( const idDeclSkin *skin, const std::source_location & loc = std::source_location::current() );
	void					WriteParticle( const idDeclParticle *particle, const std::source_location & loc = std::source_location::current() );
	void					WriteFX( const idDeclFX *fx, const std::source_location & loc = std::source_location::current() );
	void					WriteSoundShader( const idSoundShader *shader, const std::source_location & loc = std::source_location::current() );
	void					WriteModelDef( const class idDeclModelDef *modelDef, const std::source_location & loc = std::source_location::current() );
	void					WriteModel( const idRenderModel *model, const std::source_location & loc = std::source_location::current() );
	void					WriteUserInterface( const idUserInterface *ui, bool unique, const std::source_location & loc = std::source_location::current() );
	void					WriteRenderEntity( const renderEntity_t &renderEntity, const std::source_location & loc = std::source_location::current() );
	void					WriteRenderLight( const renderLight_t &renderLight, const std::source_location & loc = std::source_location::current() );
	void					WriteRefSound( const refSound_t &refSound, const std::source_location & loc = std::source_location::current() );
	void					WriteRenderView( const renderView_t &view, const std::source_location & loc = std::source_location::current() );
	void					WriteUsercmd( const usercmd_t &usercmd, const std::source_location & loc = std::source_location::current() );
	void					WriteContactInfo( const contactInfo_t &contactInfo, const std::source_location & loc = std::source_location::current() );
	void					WriteTrace( const trace_t &trace, const std::source_location & loc = std::source_location::current() );
	void					WriteTraceModel( const idTraceModel &trace, const std::source_location & loc = std::source_location::current() );
	void					WriteClipModel( const class idClipModel *clipModel, const std::source_location & loc = std::source_location::current() );
	void					WriteSoundCommands( const std::source_location & loc = std::source_location::current() );

	void					WriteBuildNumber( const int value, const std::source_location & loc = std::source_location::current() );

	int						GetBuildNumber() const { return version; }

	int						GetCurrentSaveSize() const { return file->Length(); }

private:
	idFile *				file;
	idFile *				stringFile;
	idCompressor *			compressor;

	idList<const idClass *>	objects;
	int						version;
	idList<saveRegion_t> *	regionLog = nullptr;
	idList<saveField_t> *	fieldLog = nullptr;
	int						fieldDepth = 0;		// of nested Write calls

	struct fieldScope_t {
							fieldScope_t( idSaveGame & owner, const std::source_location & loc );
							~fieldScope_t() { owner.fieldDepth--; }
		idSaveGame &		owner;
	};

	void					CallSave_r( const idTypeInfo *cls, const idClass *obj, int objectIndex );

	struct stringTableIndex_s {
		idStr		string;
		int			offset;
	};

	idHashIndex						stringHash;
	idList< stringTableIndex_s >	stringTable;
	int								curStringTableOffset;

};

class idRestoreGame {
public:
							idRestoreGame( idFile * savefile, idFile * stringTableFile, int saveVersion );
							~idRestoreGame();

	void					ReadDecls();

	void					CreateObjects();
	void					RestoreObjects();
	void					DeleteObjects();

	void					Error( VERIFY_FORMAT_STRING const char *fmt, ... );

	void					Read( void *buffer, int len );
	void					ReadInt( int &value );
	void					ReadJoint( jointHandle_t &value );
	void					ReadShort( short &value );
	void					ReadByte( byte &value );
	void					ReadSignedChar( signed char &value );
	void					ReadFloat( float &value );
	void					ReadBool( bool &value );
	void					ReadString( idStr &string );
	void					ReadVec2( idVec2 &vec );
	void					ReadVec3( idVec3 &vec );
	void					ReadVec4( idVec4 &vec );
	void					ReadVec6( idVec6 &vec );
	void					ReadWinding( idWinding &winding );
	void					ReadBounds( idBounds &bounds );
	void					ReadMat3( idMat3 &mat );
	void					ReadAngles( idAngles &angles );
	void					ReadObject( idClass *&obj );
	void					ReadStaticObject( idClass &obj );
	void					ReadDict( idDict *dict );
	void					ReadMaterial( const idMaterial *&material );
	void					ReadSkin( const idDeclSkin *&skin );
	void					ReadParticle( const idDeclParticle *&particle );
	void					ReadFX( const idDeclFX *&fx );
	void					ReadSoundShader( const idSoundShader *&shader );
	void					ReadModelDef( const idDeclModelDef *&modelDef );
	void					ReadModel( idRenderModel *&model );
	void					ReadUserInterface( idUserInterface *&ui );
	void					ReadRenderEntity( renderEntity_t &renderEntity );
	void					ReadRenderLight( renderLight_t &renderLight );
	void					ReadRefSound( refSound_t &refSound );
	void					ReadRenderView( renderView_t &view );
	void					ReadUsercmd( usercmd_t &usercmd );
	void					ReadContactInfo( contactInfo_t &contactInfo );
	void					ReadTrace( trace_t &trace );
	void					ReadTraceModel( idTraceModel &trace );
	void					ReadClipModel( idClipModel *&clipModel );
	void					ReadSoundCommands();

	//						Used to retrieve the saved game buildNumber from within class Restore methods
	int						GetBuildNumber() const { return version; }

private:
	idFile *		file;
	idFile *		stringFile;
	idList<idClass *, TAG_SAVEGAMES>		objects;
	int						version;
	int						stringTableOffset;

	void					CallRestore_r( const idTypeInfo *cls, idClass *obj );
};

#endif /* !__SAVEGAME_H__*/
