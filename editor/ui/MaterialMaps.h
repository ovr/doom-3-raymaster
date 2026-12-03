// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QHash>
#include <QImage>
#include <QList>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "../mtr/MtrSlots.h"
#include "../texgenui/TexGenQueue.h"
#include "../texgenui/TexGenSettings.h"

class EngineClient;
class MaterialEditor;
class QCheckBox;
class QLabel;
class QProgressBar;
class QPushButton;
class ThumbnailCache;
struct editorImageInfo_t;

namespace texgenui {
class CompareDialog;
}

/*
	The maps of the material that is open in the Material Editor, one row each, and what the
	texture generator can do to each one alone:

	  [x] [picture]  Diffuse    textures/base_wall/lfwall13f3_d      [Upscale] [Create] [Revert] [Show]
	                            512 x 512, retail (compressed)
	  [x] [picture]  Normal     addnormals( ... )                    ...
	  [ ]            Roughness  none                                           [Create]

	A job goes

	  the engine exports the input (its .bimage decoded) ──► a TGA in <project>/texgen/cache
	  the queue's thread runs the model or the arithmetic ──► <project>/<image>.tga and a
	                                                          <image>.texgen.json beside it
	  the material's line is rewritten to the new image, applied and saved; Revert writes back
	  what the .texgen.json remembers

	Nothing of the game install changes: the files and the .mtr go into the project folder.

	The panel also runs the maps of others: the Content Browser's selection (RunBatch) and the
	Upscale All panel's run over many materials (RunBulk, mapFinished).
*/
class MaterialMaps final : public QWidget {
	Q_OBJECT
	// for the UI tests: how many jobs wait or run
	Q_PROPERTY( int pending READ Pending )
	Q_PROPERTY( QString lastResult READ LastResult )

public:
	MaterialMaps( EngineClient * client, MaterialEditor * editor, ThumbnailCache * thumbnails, QWidget * parent = nullptr );

	// action: "upscale", "generate", "revert"; false with the reason in the status line
	bool Run( const QString & material, int slot, const QString & action );
	// every map of the materials that is there (upscale) or is not (create), one material after another
	void RunBatch( const QStringList & materials, bool upscale, bool create );
	void CancelAll();
	void ShowSettings();
	[[nodiscard]] int Pending() const;
	[[nodiscard]] QString LastResult() const { return lastResult; }

	// how one map of a run over many materials went
	enum class Bulk {
		QUEUED,	 // a job runs: mapFinished() tells its end
		DONE,	 // without a job: a revert, or the result another material made of the same image
		SKIPPED, // nothing to do, the message says why
		LATER,	 // a job that runs makes the same file: ask again after a mapFinished()
		FAILED
	};
	// "upscale", "generate" or "revert" for a run over many materials. Not inside the engine's pumping.
	[[nodiscard]] Bulk RunBulk( const QString & material, int slot, const QString & action, QString & message );
	// the image is the result of an upscale
	[[nodiscard]] bool IsUpscaled( const QString & image ) const;
	// false: the game's data has no picture for the image a material names for the slot
	[[nodiscard]] bool ImageExists( const QString & image, int slot ) const;
	// the image is a map the generator created for a material that had none
	[[nodiscard]] bool IsCreated( const QString & image ) const;
	[[nodiscard]] const texgenui::Settings & GeneratorSettings() const { return settings; }
	[[nodiscard]] const texgenui::ModelRegistry & Models() const { return registry; }
	// the ids of the models the generator holds in memory now
	[[nodiscard]] QStringList LoadedModels() { return queue.LoadedModels(); }

signals:
	// the job of a material's map ended; not told for a job that only feeds another one
	// bulk: the job was RunBulk's. A row of the panel may run the same map of the same material.
	void mapFinished( const QString & material, int slot, const QString & action, bool ok, const QString & message, bool bulk );
	void settingsChanged();

private:
	struct Row {
		QCheckBox * check = nullptr;
		QLabel * picture = nullptr;
		QLabel * image = nullptr;
		QLabel * info = nullptr;
		QPushButton * upscale = nullptr;
		QPushButton * create = nullptr;
		QPushButton * revert = nullptr;
		QPushButton * show = nullptr;
		// what the row shows, so that a refresh exports a picture once
		QString shownImage;
		int width = 0;
		int height = 0;
		bool compressed = false;
		bool found = false;
		bool generated = false; // the image has a .texgen.json
	};
	// a job that runs or waits, and what to do with its result
	struct Job {
		QString material;
		int slot = 0;
		QString action;
		QString outputImage; // "": the file is another job's input, no line is rewritten
		QString outputFile;
		QString sourceImage; // what the result was made from, for Revert and Show
		QString model;
		int inputWidth = 0;	   // of an upscale's input, for the scale that came of it
		QStringList tempFiles; // deleted when the job ends
		bool bulk = false;	   // started by RunBulk: the run's, not a row's or a batch's
	};
	struct BatchItem {
		QString material;
		int slot = 0;
		QString action;
	};
	struct Document;

	void SetMaterial( const QString & name );
	void Refresh();
	void RefreshRow( int slot, const Document & document );
	void UpdateButtons();
	// bulk: a run over many materials, which takes a result that is there and skips what cannot grow
	[[nodiscard]] bool Start( const QString & material, int slot, const QString & action, QString & error, Bulk * bulk = nullptr );
	[[nodiscard]] bool Revert( const QString & material, int slot, QString & error );
	void Finished( int id, bool ok, const QString & error, const texgen::JobResult & result );
	[[nodiscard]] bool Complete( const Job & job, const texgen::JobResult & result, QString & message );
	void PumpBatch();
	void ShowMap( int slot );
	void Configure();
	void SetStatus( const QString & text );
	[[nodiscard]] bool ReadDocument( const QString & material, Document & document, QString & error ) const;
	[[nodiscard]] bool WriteDocument( const QString & material, const std::string & text, QString & error );
	[[nodiscard]] bool Export( const QString & image, int slot, const QString & relativeFile, QString & error, editorImageInfo_t * exported = nullptr ) const;
	[[nodiscard]] QString ProjectFile( const QString & relative ) const;

	EngineClient * client;
	MaterialEditor * editor;
	ThumbnailCache * thumbnails;
	texgenui::JobQueue queue;
	texgenui::Settings settings;
	texgenui::ModelRegistry registry;
	texgenui::CompareDialog * compare = nullptr;

	QLabel * title;
	QLabel * status;
	QProgressBar * progress;
	QPushButton * cancelButton;
	QPushButton * upscaleAllButton;
	QPushButton * createAllButton;
	Row rows[mtr::SLOT_COUNT];

	QString material;
	bool implicit = false;
	QHash<int, Job> jobs;
	QList<BatchItem> batch;
	int tempCounter = 0;
	QString lastResult;
};
