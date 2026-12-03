// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "TexGenSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace texgenui {

namespace {

constexpr int TASK_COUNT = static_cast<int>( Task::COUNT );
const char * const TASK_IDS[TASK_COUNT] = { "upscale-color", "upscale-normal", "normal", "roughness", "height" };

[[nodiscard]] QSettings Store() {
	return QSettings( QSettings::IniFormat, QSettings::UserScope, QStringLiteral( "Doom3Raymaster" ), QStringLiteral( "TexGen" ) );
}

// the folder of the module this code is linked into: the editor's UI DLL or the standalone tool
[[nodiscard]] QString ModuleFolder() {
	HMODULE module = nullptr;
	wchar_t path[MAX_PATH] = {};
	if ( GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			 reinterpret_cast<LPCWSTR>( &ModuleFolder ), &module )
		&& GetModuleFileNameW( module, path, MAX_PATH ) > 0 ) {
		return QFileInfo( QString::fromWCharArray( path ) ).absolutePath();
	}
	return QCoreApplication::applicationDirPath();
}

// relative in the module's folder or in one above it: a build tree lies inside the repository
[[nodiscard]] QString FindAbove( const QString & relative ) {
	QDir dir( ModuleFolder() );
	for ( int depth = 0; depth < 8; depth++ ) {
		if ( QFileInfo::exists( dir.filePath( relative ) ) ) {
			return QDir::cleanPath( dir.filePath( relative ) );
		}
		if ( !dir.cdUp() ) {
			break;
		}
	}
	return QString();
}

} // namespace

const char * TaskId( Task task ) {
	return TASK_IDS[static_cast<int>( task )];
}

QString TaskTitle( Task task ) {
	switch ( task ) {
		case Task::UPSCALE_COLOR:  return QCoreApplication::translate( "texgenui", "Upscale colour and grey maps" );
		case Task::UPSCALE_NORMAL: return QCoreApplication::translate( "texgenui", "Upscale normal maps" );
		case Task::NORMAL:		   return QCoreApplication::translate( "texgenui", "Normal map from colour" );
		case Task::ROUGHNESS:	   return QCoreApplication::translate( "texgenui", "Roughness" );
		case Task::HEIGHT:		   return QCoreApplication::translate( "texgenui", "Height" );
		default:				   return QString();
	}
}

bool ModelRegistry::Load( const QString & registryFile, const QString & modelsFolder, QString & error ) {
	models.clear();
	profiles.clear();
	profileModels.clear();
	QFile file( registryFile );
	if ( registryFile.isEmpty() || !file.open( QIODevice::ReadOnly ) ) {
		error = QCoreApplication::translate( "texgenui", "The model registry (models.json) was not found." );
		return false;
	}
	QJsonParseError parseError;
	const QJsonDocument document = QJsonDocument::fromJson( file.readAll(), &parseError );
	if ( !document.isObject() ) {
		error = QCoreApplication::translate( "texgenui", "%1: %2" ).arg( registryFile, parseError.errorString() );
		return false;
	}
	const QJsonObject root = document.object();

	const QJsonObject profileObjects = root.value( QLatin1String( "profiles" ) ).toObject();
	for ( auto it = profileObjects.begin(); it != profileObjects.end(); ++it ) {
		const QJsonObject profile = it.value().toObject();
		QStringList byTask;
		for ( const char * const id : TASK_IDS ) {
			byTask.append( profile.value( QLatin1String( id ) ).toString() );
		}
		profiles.append( it.key() );
		profileModels.append( byTask );
	}

	for ( const QJsonValue & value : root.value( QLatin1String( "models" ) ).toArray() ) {
		const QJsonObject object = value.toObject();
		ModelInfo model;
		model.id = object.value( QLatin1String( "id" ) ).toString();
		model.title = object.value( QLatin1String( "title" ) ).toString( model.id );
		model.architecture = object.value( QLatin1String( "architecture" ) ).toString();
		model.licence = object.value( QLatin1String( "licence" ) ).toString();
		model.page = object.value( QLatin1String( "page" ) ).toString();
		model.note = object.value( QLatin1String( "note" ) ).toString();
		model.fileName = object.value( QLatin1String( "file" ) ).toString();
		for ( const QJsonValue & taskValue : object.value( QLatin1String( "tasks" ) ).toArray() ) {
			for ( int task = 0; task < TASK_COUNT; task++ ) {
				if ( taskValue.toString() == QLatin1String( TASK_IDS[task] ) ) {
					model.tasks.append( static_cast<Task>( task ) );
				}
			}
		}
		if ( model.id.isEmpty() || model.fileName.isEmpty() || model.tasks.isEmpty() ) {
			continue;
		}
		model.desc.id = model.id.toStdString();
		model.desc.scale = object.value( QLatin1String( "scale" ) ).toInt( 1 );
		model.desc.inputChannels = object.value( QLatin1String( "channels" ) ).toInt( 3 );
		model.desc.tile = object.value( QLatin1String( "tile" ) ).toInt( 256 );
		model.desc.overlap = object.value( QLatin1String( "overlap" ) ).toInt( 16 );
		model.desc.multiple = object.value( QLatin1String( "multiple" ) ).toInt( 1 );
		model.desc.fixedTile = object.value( QLatin1String( "fixedTile" ) ).toBool();
		model.desc.zeroBlue = object.value( QLatin1String( "zeroBlue" ) ).toBool();
		model.desc.flipGreen = object.value( QLatin1String( "flipGreen" ) ).toBool();
		const QString path = modelsFolder.isEmpty() ? QString() : QDir( modelsFolder ).filePath( model.fileName );
		model.installed = !path.isEmpty() && QFileInfo::exists( path );
		if ( model.installed ) {
			model.desc.path = QDir::toNativeSeparators( path ).toStdString();
		}
		models.append( model );
	}
	return true;
}

const ModelInfo * ModelRegistry::Find( const QString & id ) const {
	for ( const ModelInfo & model : models ) {
		if ( model.id == id ) {
			return &model;
		}
	}
	return nullptr;
}

QString ModelRegistry::ProfileModel( const QString & profile, Task task ) const {
	const qsizetype index = profiles.indexOf( profile );
	return ( index < 0 ) ? QString() : profileModels[index][static_cast<int>( task )];
}

void Settings::Load() {
	QSettings store = Store();
	device = static_cast<DeviceChoice>( qBound( 0, store.value( QStringLiteral( "device" ), 0 ).toInt(), 2 ) );
	adapter = store.value( QStringLiteral( "adapter" ), 0 ).toInt();
	profile = store.value( QStringLiteral( "profile" ), QStringLiteral( "quality" ) ).toString();
	for ( int task = 0; task < TASK_COUNT; task++ ) {
		models[task] = store.value( QStringLiteral( "model/" ) + QLatin1String( TASK_IDS[task] ) ).toString();
	}
	scale = ( store.value( QStringLiteral( "scale" ), 4 ).toInt() == 2 ) ? 2 : 4;
	maxSize = qBound( 256, store.value( QStringLiteral( "maxSize" ), 4096 ).toInt(), 16384 );
	tile = qBound( 0, store.value( QStringLiteral( "tile" ), 0 ).toInt(), 2048 );
	keepLoaded = store.value( QStringLiteral( "keepLoaded" ), true ).toBool();
	normalAsDetail = store.value( QStringLiteral( "normalAsDetail" ), true ).toBool();
	modelsFolder = store.value( QStringLiteral( "modelsFolder" ) ).toString();
}

void Settings::Save() const {
	QSettings store = Store();
	store.setValue( QStringLiteral( "device" ), static_cast<int>( device ) );
	store.setValue( QStringLiteral( "adapter" ), adapter );
	store.setValue( QStringLiteral( "profile" ), profile );
	for ( int task = 0; task < TASK_COUNT; task++ ) {
		store.setValue( QStringLiteral( "model/" ) + QLatin1String( TASK_IDS[task] ), models[task] );
	}
	store.setValue( QStringLiteral( "scale" ), scale );
	store.setValue( QStringLiteral( "maxSize" ), maxSize );
	store.setValue( QStringLiteral( "tile" ), tile );
	store.setValue( QStringLiteral( "keepLoaded" ), keepLoaded );
	store.setValue( QStringLiteral( "normalAsDetail" ), normalAsDetail );
	store.setValue( QStringLiteral( "modelsFolder" ), modelsFolder );
}

QString Settings::ModelFor( Task task, const ModelRegistry & registry ) const {
	const QString & own = models[static_cast<int>( task )];
	return own.isEmpty() ? registry.ProfileModel( profile, task ) : own;
}

texgen::DeviceDesc Settings::Device() const {
	texgen::DeviceDesc desc;
	desc.kind = ( device == DeviceChoice::CPU ) ? texgen::DeviceKind::CPU : ( device == DeviceChoice::GPU ) ? texgen::DeviceKind::GPU
																											: texgen::DeviceKind::AUTO;
	desc.adapter = ( device == DeviceChoice::GPU ) ? adapter : 0;
	return desc;
}

QString RuntimeFolder() {
	return QDir( ModuleFolder() ).filePath( QStringLiteral( "texgen" ) );
}

QString RegistryFile() {
	const QString beside = QDir( RuntimeFolder() ).filePath( QStringLiteral( "models.json" ) );
	return QFileInfo::exists( beside ) ? beside : FindAbove( QStringLiteral( "texgen/models.json" ) );
}

QString ModelsFolder( const Settings & settings ) {
	if ( !settings.modelsFolder.isEmpty() ) {
		return settings.modelsFolder;
	}
	const QString beside = QDir( RuntimeFolder() ).filePath( QStringLiteral( "models" ) );
	if ( QFileInfo::exists( beside ) ) {
		return beside;
	}
	return FindAbove( QStringLiteral( "external/texgen-x64/models" ) );
}

} // namespace texgenui
