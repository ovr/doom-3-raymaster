// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QHash>
#include <QMainWindow>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include "TexGenQueue.h"
#include "TexGenSettings.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace texgenui {

class CompareDialog;

/*
	The standalone tool (TexGenGui.exe): the generator for picture files, without the engine.

	  ┌ files ──────────────┐  ┌ what to make ────────────────────────────┐
	  │ wall_d.png          │  │ [x] Upscale        [ ] Normal map        │
	  │ wall_local.tga      │  │ [ ] Roughness      [ ] Height            │
	  │ (drop files, folders)│  │ [ ] Occlusion      [ ] Metalness         │
	  └─────────────────────┘  │ Output folder [ beside each file      ]  │
	                            │ [Start] [Cancel] [Texture AI...]         │
	  ┌ jobs ───────────────────────────────────────────────────────────────┐
	  │ wall_d.png    upscale x4    wall_d_x4.png, 2048 x 2048, 0.9 s        │
	  └─────────────────────────────────────────────────────────────────────┘

	A file whose name ends in _local, _n, _nrm, _normal or _bump is a normal map: it is upscaled
	as one, and a height and an occlusion are made of it. Any other file is a colour map. The
	specular map of a colour map is the file beside it with _s in place of _d: the classic
	roughness and the metalness are made of it. A result is <name><suffix> in the format of the
	input, beside it or in the output folder, where a file of an added folder keeps its subfolder;
	a double click on a finished job shows before and after.
*/
class TexGenWindow final : public QMainWindow {
	Q_OBJECT

public:
	explicit TexGenWindow( QWidget * parent = nullptr );
	~TexGenWindow() override;

	void AddPaths( const QStringList & paths );
	// "upscale,normal,roughness,height,ao,metalness": checks those boxes and no other
	void SetOperations( const QString & list );
	void SetOutputFolder( const QString & folder );
	// starts; with a log file, writes it when every job has ended and leaves with the count of failures
	void RunAndQuit( const QString & logFile );

protected:
	void dragEnterEvent( QDragEnterEvent * event ) override;
	void dropEvent( QDropEvent * event ) override;
	void closeEvent( QCloseEvent * event ) override;

private:
	enum Operation : int {
		OP_UPSCALE,
		OP_NORMAL,
		OP_ROUGHNESS,
		OP_HEIGHT,
		OP_OCCLUSION,
		OP_METALNESS,
		OP_COUNT
	};
	// a job that waits or runs
	struct Pending {
		QTreeWidgetItem * row = nullptr;
		QString input;			// the file the user gave, for Show
		QString tga;			// what the job writes
		QString output;			// what the user gets; the tga itself, or a file of the input's format
		bool temporary = false; // another job's input only
	};

	void Start();
	void Configure();
	void UpdateButtons();
	void Finished( int id, bool ok, const QString & error, const texgen::JobResult & result );
	void ShowJob( QTreeWidgetItem * row );
	void Skip( const QString & file, const QString & operation, const QString & reason );
	// the input as a TGA the core reads: the file itself, or a copy in the temporary folder; "" with the reason
	[[nodiscard]] QString AsTga( const QString & file, QString & error );
	[[nodiscard]] bool ModelFor( Task task, texgen::ModelDesc & desc, QString & error ) const;
	// the result's path without ending and suffix; root is the added folder the file came with, or ""
	[[nodiscard]] QString OutputBase( const QString & file, const QString & root ) const;
	void Queue( const texgen::Job & job, const QString & input, const QString & operation, const QString & output, bool temporary );

	JobQueue queue;
	Settings settings;
	ModelRegistry registry;
	CompareDialog * compare = nullptr;
	QTemporaryDir temp;

	QListWidget * files;
	QCheckBox * checks[OP_COUNT];
	QLineEdit * outputFolder;
	QTreeWidget * jobList;
	QProgressBar * progress;
	QLabel * status;
	QPushButton * startButton;
	QPushButton * cancelButton;

	QHash<int, Pending> jobs;
	int tempCounter = 0;
	int failures = 0;
	QStringList log;
	QString quitLog; // not "": leave when the jobs are done
};

} // namespace texgenui
