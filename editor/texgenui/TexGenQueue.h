// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <atomic>

#include <QList>
#include <QMutex>
#include <QString>
#include <QThread>
#include <QWaitCondition>

#include "texgen/Job.h"

/*
	The generator's jobs, run one after another on a thread of their own, inside the process.

	  the UI thread                         the queue's thread
	  Add( job ) ── the list ──────────────► texgen::Runner::Run: reads files, runs the model,
	  Cancel( id )   (a mutex)               writes one file
	  jobStarted / jobProgress / jobFinished ◄── signals, queued into the UI thread

	A job touches files only, never the engine: whoever adds it exports the input before and
	makes the engine read the output after. The models stay loaded while jobs wait and for a
	minute after the last one. A crash of a driver inside a model takes the process with it;
	that is the price of no second process.
*/
namespace texgenui {

class JobQueue final : public QThread {
	Q_OBJECT

public:
	explicit JobQueue( QObject * parent = nullptr );
	// cancels what runs and waits for the thread
	~JobQueue() override;

	// for the jobs added from now on; runtimeFolder holds onnxruntime.dll and DirectML.dll
	void Configure( const texgen::DeviceDesc & device, bool keepLoaded, const QString & runtimeFolder );
	// the job's id, which the signals carry
	int Add( const texgen::Job & job );
	// a waiting job ends at once, a running one at its next tile; both with jobFinished( id, false, "cancelled" )
	void Cancel( int id );
	void CancelAll();
	// ends the thread: nothing runs after it. The engine ends the process itself, before the destructors
	void Stop();
	// waiting and running
	[[nodiscard]] int Pending() const;
	// the ids of the models that are in memory now
	[[nodiscard]] QStringList LoadedModels();

signals:
	void jobStarted( int id );
	// stage: "model" while it loads, "tiles", "finish"
	void jobProgress( int id, float fraction, const QString & stage );
	void jobFinished( int id, bool ok, const QString & error, const texgen::JobResult & result );

protected:
	void run() override;

private:
	struct Entry {
		int id = 0;
		texgen::Job job;
	};

	mutable QMutex mutex;
	QWaitCondition wake;
	QList<Entry> waiting;
	int runningId = 0; // 0: none
	// the running job was cancelled; Run itself forgets a cancel that came before it started
	std::atomic<bool> cancelRunning = false;
	int nextId = 1;
	bool quit = false;
	bool reconfigure = false;
	texgen::DeviceDesc device;
	bool keepLoaded = true;
	QString runtimeFolder;
	texgen::Runner runner;
};

} // namespace texgenui

Q_DECLARE_METATYPE( texgen::JobResult )
