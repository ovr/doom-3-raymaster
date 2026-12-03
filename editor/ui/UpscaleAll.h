// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QElapsedTimer>
#include <QList>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QThread>
#include <QTimer>
#include <QWaitCondition>
#include <QWidget>

#include "../mtr/MtrSlots.h"
#include "MaterialMaps.h"

class EngineClient;
class QHideEvent;
class QShowEvent;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTreeWidget;

// The generator's adapter sampled once a second on a thread of its own: Windows' counters and
// DXGI take milliseconds, which the thread of the panel owes to the engine's frames.
class GpuSampler final : public QThread {
	Q_OBJECT

public:
	~GpuSampler() override;
	// samples that adapter from now on
	void Start( int adapter );
	void Stop();

signals:
	// load: 0 .. 100, -1 not known yet; used: by every process, 0 not known
	void sampled( bool ok, const QString & name, float load, quint64 used, quint64 dedicated, quint64 processUsage );

protected:
	void run() override;

private:
	QMutex mutex;
	QWaitCondition wake;
	bool quit = false;
	int adapter = 0;
};

/*
	The maps of many materials upscaled in one run: every material of the game, the ones of its
	models, the ones the open map draws with or the ones of a chosen model, narrowed by a part
	of their names.

	  Scope [All materials | Model materials | The open map | The chosen model]   Filter [...]
	  Maps  [x] Diffuse [x] Normal [x] Specular [ ] Roughness ...   [x] Keep the upscaled ones
	  Create the missing  [ ] Roughness [ ] Metalness [ ] Occlusion [ ] Height
	  1204 materials, 2890 maps: 2500 to upscale, 390 upscaled already.
	  [Scan] [Start] [Pause] [Cancel] [Revert All...]              312 / 2500, about 40 min left
	  material                        map       result
	  textures/base_wall/lfwall13f3   diffuse   textures/base_wall/lfwall13f3_d_up4, 2048 x 2048

	The panel only chooses and counts. Every map is one MaterialMaps::RunBulk, so a result is the
	same files and the same Revert as a row of the Material Maps panel:

	  Scan    the texts of the materials, unparsed (no image is loaded) ──► the list of maps
	  Pump    feeds the list a few maps ahead of the generator's queue; mapFinished() takes the next
	  every few maps the images the run made the engine load are freed again
*/
class UpscaleAll final : public QWidget {
	Q_OBJECT
	// for the UI tests
	Q_PROPERTY( QString state READ State ) // "idle", "running", "paused"
	Q_PROPERTY( int materials READ Materials )
	Q_PROPERTY( int maps READ Maps )		 // of the last scan: the maps to do
	Q_PROPERTY( int upscaled READ Upscaled ) // of the last scan: the maps that are upscaled already
	Q_PROPERTY( int creates READ Creates )	 // of the last scan: the maps to create
	Q_PROPERTY( int missing READ Missing )	 // of the last scan: the maps whose texture the game does not have
	Q_PROPERTY( QString lastResult READ LastResult )

public:
	UpscaleAll( EngineClient * client, MaterialMaps * maps, QWidget * parent = nullptr );

	// The console's editorUpscaleAll. action: "scan", "start", "pause", "cancel", "revert";
	// scope: "all", "models", "map", "chosen" or "" for the panel's; filter is set when the scope is.
	// With "chosen" the filter is the materials, with ';' between them.
	void Command( const QString & action, const QString & scope, const QString & filter );
	// The materials of a model or a brush become the "chosen" scope, and are scanned. what: for the user.
	void Choose( const QStringList & materials, const QString & what );

	[[nodiscard]] QString State() const;
	[[nodiscard]] int Materials() const { return scannedMaterials; }
	[[nodiscard]] int Maps() const { return scannedMaps; }
	[[nodiscard]] int Upscaled() const { return scannedUpscaled; }
	[[nodiscard]] int Creates() const { return scannedCreates; }
	[[nodiscard]] int Missing() const { return scannedMissing; }
	[[nodiscard]] QString LastResult() const { return lastResult; }

signals:
	// a double click on a row of the results
	void materialActivated( const QString & name );

protected:
	void showEvent( QShowEvent * event ) override;
	void hideEvent( QHideEvent * event ) override;

private:
	// the line of the generator's adapter: its load, its memory, the models in memory
	void UpdateGpu();
	struct Item {
		QString material;
		int slot = 0;
		bool create = false; // a map the material lacks is made, not one it has upscaled
	};

	// the maps of the choice: the ones to upscale and to create, or with revert the ones that were
	[[nodiscard]] bool Scan( bool revert, QList<Item> & items, QString & error );
	void ShowScan();
	void Start( bool revert );
	void Pause( const QString & why );
	void Resume();
	void Cancel();
	void Pump();
	void Finish();
	void MapFinished( const QString & material, int slot, const QString & action, bool ok, const QString & message, bool bulk );
	void Record( const Item & item, MaterialMaps::Bulk outcome, const QString & message );
	void UpdateView();
	void SetStatus( const QString & text );
	// "" when every chosen map has an installed model
	[[nodiscard]] QString MissingModel() const;
	[[nodiscard]] QString ModelLine() const;
	[[nodiscard]] bool EngineBusy() const;

	EngineClient * client;
	MaterialMaps * maps;

	QComboBox * scope;
	QSet<QString> chosen; // lower case
	QLineEdit * filter;
	QCheckBox * slotChecks[mtr::SLOT_COUNT];
	QCheckBox * createChecks[mtr::SLOT_COUNT] = {}; // nullptr for the maps that are never created
	QCheckBox * keep;
	QLabel * summary;
	QLabel * status;
	QLabel * gpu;
	GpuSampler gpuSampler;
	QString gpuText; // of the last sample, without the models
	QTimer gpuTimer; // the models in memory change between two samples
	// the sampler follows the device of the generator's settings
	void WatchGpu();
	QPushButton * scanButton;
	QPushButton * startButton;
	QPushButton * pauseButton;
	QPushButton * cancelButton;
	QPushButton * revertButton;
	QPushButton * settingsButton;
	QProgressBar * progress;
	QTreeWidget * results;

	int scannedMaterials = 0;
	int scannedMaps = 0;
	int scannedUpscaled = 0;
	int scannedCreates = 0;
	int scannedMissing = 0;

	bool running = false;
	bool paused = false;
	bool pumping = false;
	QString action; // of the run: "upscale" or "revert"
	QList<Item> todo;
	QList<Item> inFlight; // jobs of the generator's queue
	int total = 0;
	int done = 0;
	int created = 0;
	int reused = 0;
	int skipped = 0;
	int failed = 0;
	int sincePurge = 0;
	// the time the run was not paused, for what is left
	QElapsedTimer clock;
	qint64 activeMsec = 0;
	QTimer retry;
	QString lastResult;
};
