// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QList>
#include <QString>
#include <QStringList>

#include "texgen/Runtime.h"

/*
	What the texture generator's user chooses, and the models there are to choose from.

	  texgen/models.json        the registry: every model the generator knows, with its task, how a
	                            picture goes through it, its licence and where its file comes from
	  <models folder>/*.onnx    the files that are installed (tools/texgen/install-texgen.ps1 -Models)
	  the settings              a device, a profile, and a model for each task where the user wants
	                            another than the profile's

	editor/texgenui/ is Qt and the generator's core, nothing of the engine: the editor's panel and
	the standalone tool share it.
*/
namespace texgenui {

// what a model is asked to do
enum class Task : int {
	UPSCALE_COLOR, // diffuse, specular and the grey maps
	UPSCALE_NORMAL,
	NORMAL, // a normal map from the colour
	ROUGHNESS,
	HEIGHT,
	COUNT
};

// "upscale-color" ...: the registry's and the settings' name of a task
[[nodiscard]] const char * TaskId( Task task );
[[nodiscard]] QString TaskTitle( Task task );

// The id of the choice that is no model but arithmetic on the material's other maps:
// a roughness from the specular map, a height from the normal map.
inline const QString CLASSIC_MODEL = QStringLiteral( "classic" );

struct ModelInfo {
	QString id;
	QString title;
	QList<Task> tasks; // a colour upscaler may also be offered for normal maps
	QString architecture;
	QString licence;
	QString page;
	QString note;
	QString fileName; // in the models folder
	bool installed = false;
	texgen::ModelDesc desc; // path is set when installed
};

class ModelRegistry {
public:
	// modelsFolder may be "": then no model is installed. false with the reason when the registry cannot be read.
	[[nodiscard]] bool Load( const QString & registryFile, const QString & modelsFolder, QString & error );

	[[nodiscard]] const QList<ModelInfo> & Models() const { return models; }
	[[nodiscard]] const ModelInfo * Find( const QString & id ) const;
	[[nodiscard]] QStringList Profiles() const { return profiles; }
	// the model a profile names for a task, "" when it names none
	[[nodiscard]] QString ProfileModel( const QString & profile, Task task ) const;

private:
	QList<ModelInfo> models;
	QStringList profiles;
	QList<QStringList> profileModels; // by profile, by task
};

enum class DeviceChoice : int {
	AUTO,
	GPU,
	CPU
};

struct Settings {
	DeviceChoice device = DeviceChoice::AUTO;
	int adapter = 0;
	QString profile = QStringLiteral( "quality" );
	QString models[static_cast<int>( Task::COUNT )]; // "" is the profile's
	int scale = 4;									 // 2 or 4
	int maxSize = 4096;
	int tile = 0; // 0 is the model's own
	bool keepLoaded = true;
	bool normalAsDetail = true; // a made normal map is laid over the material's own
	QString modelsFolder;		// "" is the default one

	void Load();
	void Save() const;

	// the model of a task: the user's, else the profile's; "" when neither names one
	[[nodiscard]] QString ModelFor( Task task, const ModelRegistry & registry ) const;
	[[nodiscard]] texgen::DeviceDesc Device() const;
};

// <the folder of this module>/texgen: onnxruntime.dll, DirectML.dll and models.json
[[nodiscard]] QString RuntimeFolder();
// models.json beside the runtime, else the repository's texgen/models.json above the module
[[nodiscard]] QString RegistryFile();
// the settings' folder, else <runtime folder>/models, else external/texgen-x64/models above the module
[[nodiscard]] QString ModelsFolder( const Settings & settings );

} // namespace texgenui
