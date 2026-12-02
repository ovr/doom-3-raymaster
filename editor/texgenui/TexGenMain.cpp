// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include <QApplication>
#include <QStringList>

#include "TexGenWindow.h"

/*
	TexGenGui.exe [<picture or folder> ...]
	TexGenGui.exe --run <upscale,normal,roughness,height,ao,metalness> [--out <folder>] [--log <file>] <picture or folder> ...

	The second form starts at once with the saved settings. With --log it is for scripts and tests:
	a DONE, FAIL or SKIP line a job goes into the log and the tool leaves with the count of the failures.
*/
int main( int argc, char ** argv ) {
	QApplication app( argc, argv );
	QApplication::setApplicationName( QStringLiteral( "Texture Generator" ) );

	QStringList paths;
	QString run;
	QString out;
	QString log;
	const QStringList args = QApplication::arguments();
	for ( qsizetype i = 1; i < args.size(); i++ ) {
		const bool hasValue = i + 1 < args.size();
		if ( args[i] == QLatin1String( "--run" ) && hasValue ) {
			run = args[++i];
		} else if ( args[i] == QLatin1String( "--out" ) && hasValue ) {
			out = args[++i];
		} else if ( args[i] == QLatin1String( "--log" ) && hasValue ) {
			log = args[++i];
		} else {
			paths.append( args[i] );
		}
	}

	texgenui::TexGenWindow window;
	window.AddPaths( paths );
	if ( !out.isEmpty() ) {
		window.SetOutputFolder( out );
	}
	window.show();
	if ( !run.isEmpty() ) {
		window.SetOperations( run );
		window.RunAndQuit( log );
	}
	return QApplication::exec();
}
