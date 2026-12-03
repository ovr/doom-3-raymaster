// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "TexGenWindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDir>
#include <QDirIterator>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMimeData>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QSplitter>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <span>
#include <vector>

#include "CompareView.h"
#include "TexGenSettingsDialog.h"
#include "texgen/Image.h"

namespace texgenui {

namespace {

const QStringList PICTURE_SUFFIXES = { QStringLiteral( "tga" ), QStringLiteral( "png" ), QStringLiteral( "jpg" ), QStringLiteral( "jpeg" ), QStringLiteral( "bmp" ) };
const QStringList NORMAL_ENDINGS = { QStringLiteral( "_local" ), QStringLiteral( "_n" ), QStringLiteral( "_nrm" ), QStringLiteral( "_normal" ), QStringLiteral( "_bump" ) };

struct operationName_t {
	const char * id; // of the command line
	const char * title;
	const char * suffix; // of the result's file name; the upscale's has the scale
};
constexpr operationName_t OPERATIONS[] = {
	{ "upscale", QT_TRANSLATE_NOOP( "texgenui::TexGenWindow", "Upscale" ), "_x" },
	{ "normal", QT_TRANSLATE_NOOP( "texgenui::TexGenWindow", "Normal map" ), "_normal" },
	{ "roughness", QT_TRANSLATE_NOOP( "texgenui::TexGenWindow", "Roughness" ), "_roughness" },
	{ "height", QT_TRANSLATE_NOOP( "texgenui::TexGenWindow", "Height" ), "_height" },
	{ "ao", QT_TRANSLATE_NOOP( "texgenui::TexGenWindow", "Occlusion" ), "_ao" },
	{ "metalness", QT_TRANSLATE_NOOP( "texgenui::TexGenWindow", "Metalness" ), "_metalness" }
};

[[nodiscard]] bool IsPicture( const QString & file ) {
	return PICTURE_SUFFIXES.contains( QFileInfo( file ).suffix().toLower() );
}

[[nodiscard]] bool IsNormalMap( const QString & file ) {
	const QString base = QFileInfo( file ).completeBaseName().toLower();
	for ( const QString & ending : NORMAL_ENDINGS ) {
		if ( base.endsWith( ending ) ) {
			return true;
		}
	}
	return false;
}

// wall_d.png -> wall_s.png, wall.tga -> wall_s.tga; "" when no such file lies beside it
[[nodiscard]] QString SpecularBeside( const QString & file ) {
	const QFileInfo info( file );
	QString stem = info.completeBaseName();
	if ( stem.endsWith( QLatin1String( "_d" ), Qt::CaseInsensitive ) ) {
		stem.chop( 2 );
	}
	QStringList suffixes = { info.suffix() };
	suffixes.append( PICTURE_SUFFIXES );
	for ( const QString & suffix : suffixes ) {
		const QString candidate = info.dir().filePath( stem + QStringLiteral( "_s." ) + suffix );
		if ( QFileInfo::exists( candidate ) ) {
			return candidate;
		}
	}
	return QString();
}

[[nodiscard]] QImage LoadPicture( const QString & file ) {
	return ( QFileInfo( file ).suffix().compare( QLatin1String( "tga" ), Qt::CaseInsensitive ) == 0 ) ? LoadTga( file ) : QImage( file );
}

[[nodiscard]] std::string Native( const QString & path ) {
	return QDir::toNativeSeparators( path ).toStdString();
}

} // namespace

TexGenWindow::TexGenWindow( QWidget * parent ) : QMainWindow( parent ) {
	setObjectName( QStringLiteral( "texGenWindow" ) );
	setWindowTitle( tr( "Texture Generator" ) );
	setAcceptDrops( true );
	resize( 980, 640 );

	files = new QListWidget( this );
	files->setObjectName( QStringLiteral( "texGenFiles" ) );
	files->setSelectionMode( QAbstractItemView::ExtendedSelection );
	// the name is the end of a path
	files->setTextElideMode( Qt::ElideLeft );
	files->setHorizontalScrollBarPolicy( Qt::ScrollBarAlwaysOff );
	files->setToolTip( tr( "Drop picture files or folders here" ) );
	auto * const addFiles = new QPushButton( tr( "Add Files..." ), this );
	auto * const addFolder = new QPushButton( tr( "Add Folder..." ), this );
	auto * const removeFiles = new QPushButton( tr( "Remove" ), this );
	auto * const clearFiles = new QPushButton( tr( "Clear" ), this );
	auto * const fileButtons = new QHBoxLayout;
	fileButtons->addWidget( addFiles );
	fileButtons->addWidget( addFolder );
	fileButtons->addWidget( removeFiles );
	fileButtons->addWidget( clearFiles );
	fileButtons->addStretch( 1 );
	auto * const filesBox = new QGroupBox( tr( "Pictures: TGA, PNG, JPG, BMP" ), this );
	auto * const filesLayout = new QVBoxLayout( filesBox );
	filesLayout->addWidget( files, 1 );
	filesLayout->addLayout( fileButtons );

	auto * const makeBox = new QGroupBox( tr( "What to make of each" ), this );
	auto * const makeLayout = new QGridLayout;
	for ( int op = 0; op < OP_COUNT; op++ ) {
		checks[op] = new QCheckBox( tr( OPERATIONS[op].title ), this );
		checks[op]->setObjectName( QStringLiteral( "texGenCheck_" ) + QLatin1String( OPERATIONS[op].id ) );
		makeLayout->addWidget( checks[op], op / 2, op % 2 );
	}
	checks[OP_UPSCALE]->setChecked( true );
	checks[OP_NORMAL]->setToolTip( tr( "A normal map from a colour map" ) );
	checks[OP_ROUGHNESS]->setToolTip( tr( "From the colour map with a model; from the specular map beside it (<name>_s) with 'From the specular map' in the settings" ) );
	checks[OP_HEIGHT]->setToolTip( tr( "From the colour map with a model; from a normal map with 'From the normal map' in the settings" ) );
	checks[OP_OCCLUSION]->setToolTip( tr( "Ambient occlusion from the height" ) );
	checks[OP_METALNESS]->setToolTip( tr( "From the colour map and the specular map beside it (<name>_s)" ) );
	outputFolder = new QLineEdit( this );
	outputFolder->setObjectName( QStringLiteral( "texGenOutputFolder" ) );
	outputFolder->setPlaceholderText( tr( "beside each picture" ) );
	auto * const browse = new QPushButton( tr( "Browse..." ), this );
	auto * const folderRow = new QHBoxLayout;
	folderRow->addWidget( new QLabel( tr( "Output folder" ), this ) );
	folderRow->addWidget( outputFolder, 1 );
	folderRow->addWidget( browse );
	startButton = new QPushButton( tr( "Start" ), this );
	startButton->setObjectName( QStringLiteral( "texGenStart" ) );
	startButton->setDefault( true );
	cancelButton = new QPushButton( tr( "Cancel" ), this );
	cancelButton->setObjectName( QStringLiteral( "texGenCancel" ) );
	auto * const settingsButton = new QPushButton( tr( "Texture AI..." ), this );
	settingsButton->setToolTip( tr( "The device, the models and the size of the results" ) );
	auto * const runRow = new QHBoxLayout;
	runRow->addWidget( startButton );
	runRow->addWidget( cancelButton );
	runRow->addStretch( 1 );
	runRow->addWidget( settingsButton );
	auto * const makeOuter = new QVBoxLayout( makeBox );
	makeOuter->addLayout( makeLayout );
	makeOuter->addLayout( folderRow );
	makeOuter->addStretch( 1 );
	makeOuter->addLayout( runRow );

	jobList = new QTreeWidget( this );
	jobList->setObjectName( QStringLiteral( "texGenJobs" ) );
	jobList->setRootIsDecorated( false );
	jobList->setHeaderLabels( { tr( "Picture" ), tr( "Made" ), tr( "Result" ) } );
	jobList->header()->setStretchLastSection( true );
	jobList->setColumnWidth( 0, 260 );
	jobList->setColumnWidth( 1, 120 );
	jobList->setToolTip( tr( "A double click on a finished job shows before and after" ) );

	progress = new QProgressBar( this );
	progress->setRange( 0, 100 );
	progress->setVisible( false );
	status = new QLabel( this );
	status->setObjectName( QStringLiteral( "texGenStatus" ) );
	status->setWordWrap( true );

	auto * const top = new QSplitter( Qt::Horizontal, this );
	top->addWidget( filesBox );
	top->addWidget( makeBox );
	top->setStretchFactor( 0, 3 );
	top->setStretchFactor( 1, 2 );
	auto * const split = new QSplitter( Qt::Vertical, this );
	split->addWidget( top );
	split->addWidget( jobList );
	split->setStretchFactor( 0, 1 );
	split->setStretchFactor( 1, 1 );
	auto * const central = new QWidget( this );
	auto * const layout = new QVBoxLayout( central );
	layout->addWidget( split, 1 );
	layout->addWidget( progress );
	layout->addWidget( status );
	setCentralWidget( central );

	connect( addFiles, &QPushButton::clicked, this, [this] {
		AddPaths( QFileDialog::getOpenFileNames( this, tr( "Add Pictures" ), QString(), tr( "Pictures (*.tga *.png *.jpg *.jpeg *.bmp)" ) ) );
	} );
	connect( addFolder, &QPushButton::clicked, this, [this] {
		const QString folder = QFileDialog::getExistingDirectory( this, tr( "Add a Folder of Pictures" ) );
		if ( !folder.isEmpty() ) {
			AddPaths( { folder } );
		}
	} );
	connect( removeFiles, &QPushButton::clicked, this, [this] {
		qDeleteAll( files->selectedItems() );
		UpdateButtons();
	} );
	connect( clearFiles, &QPushButton::clicked, this, [this] {
		files->clear();
		UpdateButtons();
	} );
	connect( browse, &QPushButton::clicked, this, [this] {
		const QString folder = QFileDialog::getExistingDirectory( this, tr( "Output Folder" ), outputFolder->text() );
		if ( !folder.isEmpty() ) {
			outputFolder->setText( folder );
		}
	} );
	connect( startButton, &QPushButton::clicked, this, &TexGenWindow::Start );
	connect( cancelButton, &QPushButton::clicked, this, [this] { queue.CancelAll(); } );
	connect( settingsButton, &QPushButton::clicked, this, [this] {
		SettingsDialog dialog( this );
		if ( dialog.exec() == QDialog::Accepted ) {
			settings = dialog.Result();
			Configure();
		}
	} );
	connect( jobList, &QTreeWidget::itemDoubleClicked, this, [this]( QTreeWidgetItem * row ) { ShowJob( row ); } );
	connect( &queue, &JobQueue::jobStarted, this, [this]( int id ) {
		// a job that makes another's input has no row
		if ( const auto found = jobs.constFind( id ); found != jobs.constEnd() && found->row != nullptr ) {
			found->row->setText( 2, tr( "running..." ) );
			jobList->scrollToItem( found->row );
		}
		progress->setValue( 0 );
	} );
	connect( &queue, &JobQueue::jobProgress, this, [this]( int, float fraction, const QString & stage ) {
		progress->setValue( static_cast<int>( fraction * 100.0f ) );
		progress->setFormat( stage == QLatin1String( "model" ) ? tr( "loading the model" ) : QStringLiteral( "%p%" ) );
	} );
	connect( &queue, &JobQueue::jobFinished, this, &TexGenWindow::Finished );

	settings.Load();
	Configure();
	UpdateButtons();
}

TexGenWindow::~TexGenWindow() {
	queue.Stop();
}

void TexGenWindow::Configure() {
	QString error;
	if ( !registry.Load( RegistryFile(), ModelsFolder( settings ), error ) ) {
		status->setText( error );
	}
	queue.Configure( settings.Device(), settings.keepLoaded, RuntimeFolder() );
}

void TexGenWindow::UpdateButtons() {
	const bool busy = !jobs.isEmpty();
	startButton->setEnabled( !busy && files->count() > 0 );
	cancelButton->setEnabled( busy );
	progress->setVisible( busy );
}

void TexGenWindow::AddPaths( const QStringList & paths ) {
	QStringList have;
	for ( int i = 0; i < files->count(); i++ ) {
		have.append( files->item( i )->text() );
	}
	// root: the added folder the file was found under, "" for a file added by itself
	const auto add = [&]( const QString & file, const QString & root ) {
		const QString clean = QDir::cleanPath( QFileInfo( file ).absoluteFilePath() );
		if ( IsPicture( clean ) && !have.contains( clean, Qt::CaseInsensitive ) ) {
			have.append( clean );
			files->addItem( clean );
			files->item( files->count() - 1 )->setData( Qt::UserRole, root );
		}
	};
	for ( const QString & path : paths ) {
		if ( QFileInfo( path ).isDir() ) {
			const QString root = QDir::cleanPath( QFileInfo( path ).absoluteFilePath() );
			QDirIterator it( path, QDir::Files, QDirIterator::Subdirectories );
			while ( it.hasNext() ) {
				add( it.next(), root );
			}
		} else {
			add( path, QString() );
		}
	}
	UpdateButtons();
}

void TexGenWindow::SetOperations( const QString & list ) {
	const QStringList wanted = list.split( QLatin1Char( ',' ), Qt::SkipEmptyParts );
	for ( int op = 0; op < OP_COUNT; op++ ) {
		checks[op]->setChecked( wanted.contains( QLatin1String( OPERATIONS[op].id ) ) );
	}
}

void TexGenWindow::SetOutputFolder( const QString & folder ) {
	outputFolder->setText( folder );
}

void TexGenWindow::RunAndQuit( const QString & logFile ) {
	quitLog = logFile;
	// from the event loop: leaving it works only inside it
	QTimer::singleShot( 0, this, [this] {
		Start();
		if ( jobs.isEmpty() ) {
			// nothing was queued: the skips are all there is to say
			Finished( 0, false, QString(), texgen::JobResult() );
		}
	} );
}

void TexGenWindow::dragEnterEvent( QDragEnterEvent * event ) {
	if ( event->mimeData()->hasUrls() ) {
		event->acceptProposedAction();
	}
}

void TexGenWindow::dropEvent( QDropEvent * event ) {
	QStringList paths;
	for ( const QUrl & url : event->mimeData()->urls() ) {
		if ( url.isLocalFile() ) {
			paths.append( url.toLocalFile() );
		}
	}
	AddPaths( paths );
	event->acceptProposedAction();
}

void TexGenWindow::closeEvent( QCloseEvent * event ) {
	queue.Stop();
	event->accept();
}

QString TexGenWindow::AsTga( const QString & file, QString & error ) {
	if ( QFileInfo( file ).suffix().compare( QLatin1String( "tga" ), Qt::CaseInsensitive ) == 0 ) {
		return file;
	}
	QImage picture( file );
	if ( picture.isNull() ) {
		error = tr( "the picture cannot be read" );
		return QString();
	}
	// the alpha first: a grey picture with a cutout is grey by its colours too
	const int channels = picture.hasAlphaChannel() ? 4 : picture.isGrayscale() ? 1
																			   : 3;
	picture = picture.convertToFormat( ( channels == 1 ) ? QImage::Format_Grayscale8 : ( channels == 4 ) ? QImage::Format_RGBA8888
																										 : QImage::Format_RGB888 );
	// a row of a QImage is padded to four bytes
	const size_t rowBytes = static_cast<size_t>( picture.width() ) * channels;
	std::vector<uint8_t> bytes( rowBytes * picture.height() );
	for ( int y = 0; y < picture.height(); y++ ) {
		std::copy_n( picture.constScanLine( y ), rowBytes, bytes.data() + rowBytes * y );
	}
	const QString path = temp.filePath( QStringLiteral( "in%1.tga" ).arg( ++tempCounter ) );
	std::string reason;
	if ( !texgen::SaveTGA( Native( path ), texgen::FromBytes( bytes, picture.width(), picture.height(), channels ), reason ) ) {
		error = QString::fromStdString( reason );
		return QString();
	}
	return path;
}

bool TexGenWindow::ModelFor( Task task, texgen::ModelDesc & desc, QString & error ) const {
	const QString id = settings.ModelFor( task, registry );
	const ModelInfo * const model = registry.Find( id );
	if ( model == nullptr || !model->installed ) {
		error = tr( "the model for '%1' (%2) is not installed: see Texture AI..." ).arg( TaskTitle( task ), id.isEmpty() ? tr( "none chosen" ) : id );
		return false;
	}
	desc = model->desc;
	if ( settings.tile > 0 && !desc.fixedTile ) {
		desc.tile = qMax( settings.tile / qMax( desc.multiple, 1 ) * qMax( desc.multiple, 1 ), desc.multiple );
	}
	return true;
}

QString TexGenWindow::OutputBase( const QString & file, const QString & root ) const {
	const QFileInfo info( file );
	const QString folder = outputFolder->text().trimmed();
	if ( folder.isEmpty() ) {
		return info.dir().filePath( info.completeBaseName() );
	}
	// under the output folder as under the added one: its subfolders may hold the same names
	const QString sub = root.isEmpty() ? QString() : QDir( root ).relativeFilePath( info.absolutePath() );
	return QDir::cleanPath( QDir( folder ).filePath( sub + QLatin1Char( '/' ) + info.completeBaseName() ) );
}

void TexGenWindow::Skip( const QString & file, const QString & operation, const QString & reason ) {
	auto * const row = new QTreeWidgetItem( jobList, { QFileInfo( file ).fileName(), operation, tr( "skipped: %1" ).arg( reason ) } );
	row->setToolTip( 2, reason );
	log.append( QStringLiteral( "SKIP %1 %2: %3" ).arg( QFileInfo( file ).fileName(), operation, reason ) );
}

void TexGenWindow::Queue( const texgen::Job & job, const QString & input, const QString & operation, const QString & output, bool temporary ) {
	Pending pending;
	pending.input = input;
	pending.tga = QDir::fromNativeSeparators( QString::fromStdString( job.output ) );
	pending.output = output;
	pending.temporary = temporary;
	if ( !temporary ) {
		pending.row = new QTreeWidgetItem( jobList, { QFileInfo( input ).fileName(), operation, tr( "waiting" ) } );
	}
	jobs.insert( queue.Add( job ), pending );
}

void TexGenWindow::Start() {
	if ( !jobs.isEmpty() || !temp.isValid() ) {
		return;
	}
	jobList->clear();
	log.clear();
	failures = 0;
	QSet<QString> taken; // the results' names without the operation's ending, lower case
	for ( int i = 0; i < files->count(); i++ ) {
		const QString file = files->item( i )->text();
		const bool normalMap = IsNormalMap( file );
		QString error;
		const QString tga = AsTga( file, error );
		if ( tga.isEmpty() ) {
			Skip( file, tr( "all" ), error );
			failures++;
			continue;
		}
		// a JPG would spoil a normal map: its results are PNG
		QString suffix = QFileInfo( file ).suffix().toLower();
		if ( suffix != QLatin1String( "tga" ) && suffix != QLatin1String( "png" ) && suffix != QLatin1String( "bmp" ) ) {
			suffix = QStringLiteral( "png" );
		}
		// two pictures whose results would be one file (wall.jpg and wall.png, the same name dropped
		// from two folders): the later one gets a number
		const QString plainBase = OutputBase( file, files->item( i )->data( Qt::UserRole ).toString() );
		QString base = plainBase;
		for ( int n = 2; taken.contains( ( base + QLatin1Char( '.' ) + suffix ).toLower() ); n++ ) {
			base = plainBase + QStringLiteral( "_%1" ).arg( n );
		}
		taken.insert( ( base + QLatin1Char( '.' ) + suffix ).toLower() );
		QDir().mkpath( QFileInfo( base ).absolutePath() );
		texgen::Job proto;
		proto.maxSize = settings.maxSize;
		// the job writes a TGA: the result itself, or the source of the picture in the input's format
		const auto add = [&]( texgen::Job job, int op, const QString & ending, bool temporary ) {
			const QString output = base + ending + QLatin1Char( '.' ) + suffix;
			const QString written = ( temporary || suffix != QLatin1String( "tga" ) ) ? temp.filePath( QStringLiteral( "out%1.tga" ).arg( ++tempCounter ) ) : output;
			job.output = Native( written );
			Queue( job, file, tr( OPERATIONS[op].title ), output, temporary );
			return written;
		};
		const auto title = [&]( int op ) { return tr( OPERATIONS[op].title ); };
		QString specular;
		const auto needSpecular = [&]( int op ) {
			const QString beside = SpecularBeside( file );
			specular = beside.isEmpty() ? QString() : AsTga( beside, error );
			if ( specular.isEmpty() ) {
				Skip( file, title( op ), beside.isEmpty() ? tr( "no specular map (<name>_s) lies beside it" ) : error );
			}
			return !specular.isEmpty();
		};

		if ( checks[OP_UPSCALE]->isChecked() ) {
			texgen::Job job = proto;
			job.kind = normalMap ? texgen::MapKind::NORMAL : texgen::MapKind::COLOR;
			job.scale = settings.scale;
			job.input = Native( tga );
			if ( ModelFor( normalMap ? Task::UPSCALE_NORMAL : Task::UPSCALE_COLOR, job.model, error ) ) {
				static_cast<void>( add( job, OP_UPSCALE, QStringLiteral( "_x%1" ).arg( settings.scale ), false ) );
			} else {
				Skip( file, title( OP_UPSCALE ), error );
			}
		}
		QString normalTga = normalMap ? tga : QString();
		if ( checks[OP_NORMAL]->isChecked() ) {
			texgen::Job job = proto;
			job.kind = texgen::MapKind::NORMAL;
			job.scale = 1;
			job.input = Native( tga );
			if ( normalMap ) {
				Skip( file, title( OP_NORMAL ), tr( "it is a normal map by its name" ) );
			} else if ( ModelFor( Task::NORMAL, job.model, error ) ) {
				normalTga = add( job, OP_NORMAL, QLatin1String( OPERATIONS[OP_NORMAL].suffix ), false );
			} else {
				Skip( file, title( OP_NORMAL ), error );
			}
		}
		if ( checks[OP_ROUGHNESS]->isChecked() ) {
			texgen::Job job = proto;
			job.kind = texgen::MapKind::MASK;
			job.scale = 1;
			job.input = Native( tga );
			bool ready = false;
			if ( normalMap ) {
				Skip( file, title( OP_ROUGHNESS ), tr( "it is a normal map by its name" ) );
			} else if ( settings.ModelFor( Task::ROUGHNESS, registry ) == CLASSIC_MODEL ) {
				job.operation = texgen::Operation::ROUGHNESS_FROM_SPECULAR;
				ready = needSpecular( OP_ROUGHNESS );
				job.input = Native( specular );
			} else if ( !( ready = ModelFor( Task::ROUGHNESS, job.model, error ) ) ) {
				Skip( file, title( OP_ROUGHNESS ), error );
			}
			if ( ready ) {
				static_cast<void>( add( job, OP_ROUGHNESS, QLatin1String( OPERATIONS[OP_ROUGHNESS].suffix ), false ) );
			}
		}
		if ( checks[OP_HEIGHT]->isChecked() || checks[OP_OCCLUSION]->isChecked() ) {
			// the occlusion is made of a height: the one asked for, or one for it alone
			const int forOp = checks[OP_HEIGHT]->isChecked() ? OP_HEIGHT : OP_OCCLUSION;
			texgen::Job job = proto;
			job.kind = texgen::MapKind::MASK;
			job.scale = 1;
			job.input = Native( tga );
			bool ready = false;
			if ( normalMap || settings.ModelFor( Task::HEIGHT, registry ) == CLASSIC_MODEL ) {
				job.operation = texgen::Operation::HEIGHT_FROM_NORMAL;
				job.input = Native( normalTga );
				ready = !normalTga.isEmpty();
				if ( !ready ) {
					Skip( file, title( forOp ), tr( "the height is set to come from a normal map: check Normal map too, or choose a height model" ) );
				}
			} else if ( !( ready = ModelFor( Task::HEIGHT, job.model, error ) ) ) {
				Skip( file, title( forOp ), error );
			}
			if ( ready ) {
				const QString heightTga = add( job, OP_HEIGHT, QLatin1String( OPERATIONS[OP_HEIGHT].suffix ), !checks[OP_HEIGHT]->isChecked() );
				if ( checks[OP_OCCLUSION]->isChecked() ) {
					texgen::Job occlusion = proto;
					occlusion.operation = texgen::Operation::OCCLUSION_FROM_HEIGHT;
					occlusion.kind = texgen::MapKind::MASK;
					occlusion.input = Native( heightTga );
					static_cast<void>( add( occlusion, OP_OCCLUSION, QLatin1String( OPERATIONS[OP_OCCLUSION].suffix ), false ) );
				}
			}
		}
		if ( checks[OP_METALNESS]->isChecked() ) {
			if ( normalMap ) {
				Skip( file, title( OP_METALNESS ), tr( "it is a normal map by its name" ) );
			} else if ( needSpecular( OP_METALNESS ) ) {
				texgen::Job job = proto;
				job.operation = texgen::Operation::METALNESS_FROM_SPECULAR;
				job.kind = texgen::MapKind::MASK;
				job.input = Native( tga );
				job.second = Native( specular );
				static_cast<void>( add( job, OP_METALNESS, QLatin1String( OPERATIONS[OP_METALNESS].suffix ), false ) );
			}
		}
	}
	status->setText( jobs.isEmpty() ? tr( "Nothing to do." ) : tr( "%n jobs queued.", nullptr, static_cast<int>( jobs.size() ) ) );
	UpdateButtons();
}

void TexGenWindow::Finished( int id, bool ok, const QString & error, const texgen::JobResult & result ) {
	if ( const auto found = jobs.find( id ); found != jobs.end() ) {
		const Pending job = found.value();
		jobs.erase( found );
		QString reason = error;
		if ( ok && !job.temporary && job.output != job.tga ) {
			// the TGA stays in the temporary folder: a later job may read it
			QDir().mkpath( QFileInfo( job.output ).absolutePath() );
			if ( !LoadTga( job.tga ).save( job.output ) ) {
				ok = false;
				reason = tr( "%1 cannot be written" ).arg( job.output );
			}
		}
		if ( !ok ) {
			failures++;
		}
		if ( job.row != nullptr ) {
			const QString name = QFileInfo( job.output ).fileName();
			job.row->setText( 2, ok ? tr( "%1, %2 x %3, %4 s%5" ).arg( name ).arg( result.width ).arg( result.height ).arg( result.seconds, 0, 'f', 1 ).arg( result.device.empty() ? QString() : tr( " on %1" ).arg( QString::fromStdString( result.device ) ) ) : tr( "failed: %1" ).arg( reason ) );
			job.row->setToolTip( 2, ok ? job.output : reason );
			if ( ok ) {
				job.row->setData( 0, Qt::UserRole, job.input );
				job.row->setData( 1, Qt::UserRole, job.tga );
			}
			log.append( ok ? QStringLiteral( "DONE %1 %2 %3x%4" ).arg( job.row->text( 0 ), name ).arg( result.width ).arg( result.height )
						   : QStringLiteral( "FAIL %1 %2: %3" ).arg( job.row->text( 0 ), name, reason ) );
		}
	}
	if ( !jobs.isEmpty() ) {
		return;
	}
	status->setText( failures == 0 ? tr( "Done." ) : tr( "Done, %n failed or skipped.", nullptr, failures ) );
	UpdateButtons();
	if ( !quitLog.isEmpty() ) {
		log.append( QStringLiteral( "texgengui: %1 failed" ).arg( failures ) );
		QFile file( quitLog );
		if ( file.open( QIODevice::WriteOnly | QIODevice::Truncate ) ) {
			file.write( log.join( QLatin1Char( '\n' ) ).toUtf8() );
			file.write( "\n" );
		}
		queue.Stop();
		QApplication::exit( qMin( failures, 100 ) );
	}
}

void TexGenWindow::ShowJob( QTreeWidgetItem * row ) {
	const QString input = row->data( 0, Qt::UserRole ).toString();
	const QString tga = row->data( 1, Qt::UserRole ).toString();
	if ( input.isEmpty() || tga.isEmpty() ) {
		return;
	}
	const QImage before = LoadPicture( input );
	const QImage after = LoadTga( tga );
	if ( after.isNull() ) {
		status->setText( tr( "%1 is no longer there." ).arg( tga ) );
		return;
	}
	if ( compare == nullptr ) {
		compare = new CompareDialog( this );
	}
	compare->Show( tr( "%1: %2" ).arg( row->text( 0 ), row->text( 1 ) ), before, after,
		QStringLiteral( "%1, %2 x %3" ).arg( row->text( 0 ) ).arg( before.width() ).arg( before.height() ),
		QStringLiteral( "%1 x %2" ).arg( after.width() ).arg( after.height() ) );
}

} // namespace texgenui
