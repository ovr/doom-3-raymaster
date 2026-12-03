// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "TexGenQueue.h"

#include <QDir>

#include <exception>
#include <new>

namespace texgenui {

namespace {

// how long a model stays loaded after the last job
constexpr unsigned long IDLE_UNLOAD_MSEC = 60 * 1000;

} // namespace

JobQueue::JobQueue( QObject * parent ) : QThread( parent ) {
	qRegisterMetaType<texgen::JobResult>();
}

JobQueue::~JobQueue() {
	Stop();
}

void JobQueue::Stop() {
	{
		const QMutexLocker lock( &mutex );
		quit = true;
		waiting.clear();
	}
	runner.Cancel();
	wake.wakeAll();
	wait();
}

void JobQueue::Configure( const texgen::DeviceDesc & newDevice, bool newKeepLoaded, const QString & newRuntimeFolder ) {
	const QMutexLocker lock( &mutex );
	device = newDevice;
	keepLoaded = newKeepLoaded;
	runtimeFolder = newRuntimeFolder;
	reconfigure = true;
}

int JobQueue::Add( const texgen::Job & job ) {
	int id = 0;
	{
		const QMutexLocker lock( &mutex );
		id = nextId++;
		waiting.append( { id, job } );
	}
	if ( !isRunning() ) {
		start();
	}
	wake.wakeAll();
	return id;
}

void JobQueue::Cancel( int id ) {
	bool wasWaiting = false;
	{
		const QMutexLocker lock( &mutex );
		for ( qsizetype i = 0; i < waiting.size(); i++ ) {
			if ( waiting[i].id == id ) {
				waiting.removeAt( i );
				wasWaiting = true;
				break;
			}
		}
		if ( !wasWaiting && runningId == id ) {
			cancelRunning = true;
			runner.Cancel();
		}
	}
	if ( wasWaiting ) {
		emit jobFinished( id, false, QStringLiteral( "cancelled" ), texgen::JobResult() );
	}
}

void JobQueue::CancelAll() {
	QList<Entry> dropped;
	{
		const QMutexLocker lock( &mutex );
		dropped.swap( waiting );
		if ( runningId != 0 ) {
			cancelRunning = true;
			runner.Cancel();
		}
	}
	for ( const Entry & entry : dropped ) {
		emit jobFinished( entry.id, false, QStringLiteral( "cancelled" ), texgen::JobResult() );
	}
}

int JobQueue::Pending() const {
	const QMutexLocker lock( &mutex );
	return static_cast<int>( waiting.size() ) + ( runningId != 0 ? 1 : 0 );
}

QStringList JobQueue::LoadedModels() {
	QStringList ids;
	for ( const std::string & id : runner.LoadedModels() ) {
		ids.append( QString::fromStdString( id ) );
	}
	return ids;
}

void JobQueue::run() {
	for ( ;; ) {
		Entry entry;
		QString folder;
		{
			QMutexLocker lock( &mutex );
			while ( waiting.isEmpty() && !quit ) {
				// nothing to do for a while: the model's memory goes back to the game
				if ( !wake.wait( &mutex, IDLE_UNLOAD_MSEC ) && waiting.isEmpty() ) {
					runner.Unload();
				}
			}
			if ( quit ) {
				// the sessions die here, on their thread, not with the module
				runner.Unload();
				return;
			}
			entry = waiting.takeFirst();
			runningId = entry.id;
			cancelRunning = false;
			if ( reconfigure ) {
				runner.SetDevice( device, keepLoaded );
				reconfigure = false;
			}
			folder = runtimeFolder;
		}
		emit jobStarted( entry.id );

		std::string error;
		texgen::JobResult result;
		bool ok = true;
		if ( entry.job.operation == texgen::Operation::MODEL && !texgen::RuntimeLoaded() ) {
			ok = texgen::LoadRuntime( QDir::toNativeSeparators( folder ).toStdString(), error );
		}
		if ( ok && cancelRunning ) {
			ok = false;
			error = "cancelled";
		}
		if ( ok ) {
			const int id = entry.id;
			const texgen::Progress progress = [this, id]( float fraction, const char * stage ) {
				if ( cancelRunning ) {
					runner.Cancel();
				}
				emit jobProgress( id, fraction, QString::fromLatin1( stage ) );
			};
			// an exception that leaves run() ends the process, the unsaved map with it
			try {
				ok = runner.Run( entry.job, progress, result, error );
			} catch ( const std::bad_alloc & ) {
				ok = false;
				error = "not enough memory for a picture of this size";
			} catch ( const std::exception & e ) {
				ok = false;
				error = e.what();
			}
		}
		{
			const QMutexLocker lock( &mutex );
			runningId = 0;
		}
		emit jobFinished( entry.id, ok, QString::fromStdString( error ), result );
	}
}

} // namespace texgenui
