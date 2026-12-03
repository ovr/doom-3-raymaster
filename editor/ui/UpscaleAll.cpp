// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "UpscaleAll.h"

#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QStorageInfo>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <string>
#include <utility>

#include "../api/EditorEngineApi.h"
#include "EngineClient.h"

namespace {

// the queue is fed this far ahead: every waiting job holds an exported input on the disk
constexpr int JOBS_AHEAD = 2;
// maps that need no job (a result that is there, a revert) between two passes of the event loop
constexpr int DIRECT_PER_PUMP = 8;
// maps between two frees of the images the run made the engine load
constexpr int PURGE_EVERY = 16;
constexpr int RETRY_MSEC = 50;
constexpr int BUSY_RETRY_MSEC = 1000;
constexpr int COMMAND_RETRY_MSEC = 50;
// a 2048 x 2048 result is 16 MB as a TGA, and the engine writes its compressed copy beside it
constexpr qint64 MIN_FREE_BYTES = 2LL * 1024 * 1024 * 1024;
// a time left is told once it rests on this many maps
constexpr int ETA_AFTER = 3;
constexpr int MSEC_PER_MINUTE = 60 * 1000;
// the adapter's load is a rate between two samples
constexpr int GPU_SAMPLE_MSEC = 1000;
constexpr double BYTES_PER_GB = 1024.0 * 1024.0 * 1024.0;

const char * const SLOT_TITLES[mtr::SLOT_COUNT] = {
	QT_TRANSLATE_NOOP( "UpscaleAll", "Diffuse" ),
	QT_TRANSLATE_NOOP( "UpscaleAll", "Normal" ),
	QT_TRANSLATE_NOOP( "UpscaleAll", "Specular" ),
	QT_TRANSLATE_NOOP( "UpscaleAll", "Roughness" ),
	QT_TRANSLATE_NOOP( "UpscaleAll", "Metalness" ),
	QT_TRANSLATE_NOOP( "UpscaleAll", "Occlusion" ),
	QT_TRANSLATE_NOOP( "UpscaleAll", "Height" )
};

// the maps a material may lack, in the order they are made: the occlusion takes the height
constexpr int CREATE_SLOTS[] = { mtr::SLOT_ROUGHNESS, mtr::SLOT_METALNESS, mtr::SLOT_HEIGHT, mtr::SLOT_OCCLUSION };

[[nodiscard]] texgenui::Task SlotTask( int slot ) {
	return ( slot == mtr::SLOT_NORMAL ) ? texgenui::Task::UPSCALE_NORMAL : texgenui::Task::UPSCALE_COLOR;
}

// an image the engine makes itself (_white, _flat): there is nothing to upscale
[[nodiscard]] bool IsBuiltIn( const QString & image ) {
	return image.startsWith( QLatin1Char( '_' ) ) && !image.contains( QLatin1Char( '(' ) );
}

[[nodiscard]] QString Duration( qint64 msec ) {
	const qint64 minutes = ( msec + MSEC_PER_MINUTE / 2 ) / MSEC_PER_MINUTE;
	if ( minutes < 1 ) {
		return QObject::tr( "less than a minute" );
	}
	return ( minutes < 60 ) ? QObject::tr( "%1 min" ).arg( minutes ) : QObject::tr( "%1 h %2 min" ).arg( minutes / 60 ).arg( minutes % 60 );
}

} // namespace

GpuSampler::~GpuSampler() {
	Stop();
}

void GpuSampler::Start( int index ) {
	{
		const QMutexLocker lock( &mutex );
		quit = false;
		adapter = index;
	}
	if ( !isRunning() ) {
		start();
	}
}

void GpuSampler::Stop() {
	{
		const QMutexLocker lock( &mutex );
		quit = true;
	}
	wake.wakeAll();
	wait();
}

void GpuSampler::run() {
	texgen::GpuMonitor monitor;
	for ( ;; ) {
		int index = 0;
		{
			const QMutexLocker lock( &mutex );
			if ( quit ) {
				return;
			}
			index = adapter;
		}
		texgen::GpuStatus now;
		const bool ok = monitor.Sample( index, now );
		emit sampled( ok, QString::fromStdString( now.name ), now.load, now.used, now.dedicated, now.processUsage );
		const QMutexLocker lock( &mutex );
		if ( !quit ) {
			wake.wait( &mutex, GPU_SAMPLE_MSEC );
		}
	}
}

UpscaleAll::UpscaleAll( EngineClient * engineClient, MaterialMaps * materialMaps, QWidget * parent )
	: QWidget( parent ), client( engineClient ), maps( materialMaps ) {
	scope = new QComboBox( this );
	scope->setObjectName( QStringLiteral( "upscaleAllScope" ) );
	scope->addItem( tr( "All materials" ), QStringLiteral( "all" ) );
	scope->addItem( tr( "Model materials" ), QStringLiteral( "models" ) );
	scope->addItem( tr( "The open map" ), QStringLiteral( "map" ) );
	scope->addItem( tr( "The chosen model" ), QStringLiteral( "chosen" ) );
	scope->setToolTip( tr( "Every material of the game; the ones of its models (models/...); the ones the open map's brushes, patches and models are drawn with; "
						   "or the ones of a model chosen with Upscale Textures in its menu" ) );
	filter = new QLineEdit( this );
	filter->setObjectName( QStringLiteral( "upscaleAllFilter" ) );
	filter->setPlaceholderText( tr( "A part of the materials' names: textures/base_wall" ) );
	filter->setClearButtonEnabled( true );
	settingsButton = new QPushButton( tr( "Texture AI..." ), this );
	settingsButton->setObjectName( QStringLiteral( "upscaleAllSettings" ) );
	settingsButton->setToolTip( tr( "The device, the models, the scale and the size of the results" ) );

	auto * const top = new QHBoxLayout;
	top->addWidget( new QLabel( tr( "Scope" ), this ) );
	top->addWidget( scope );
	top->addWidget( filter, 1 );
	top->addWidget( settingsButton );

	auto * const options = new QHBoxLayout;
	options->addWidget( new QLabel( tr( "Maps" ), this ) );
	for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
		slotChecks[slot] = new QCheckBox( tr( SLOT_TITLES[slot] ), this );
		slotChecks[slot]->setObjectName( QStringLiteral( "upscaleAll_%1_check" ).arg( QLatin1String( mtr::SLOT_NAMES[slot].id ) ) );
		// the maps the game draws; the others exist only where they were created
		slotChecks[slot]->setChecked( slot == mtr::SLOT_DIFFUSE || slot == mtr::SLOT_NORMAL || slot == mtr::SLOT_SPECULAR );
		options->addWidget( slotChecks[slot] );
	}
	options->addSpacing( 16 );
	keep = new QCheckBox( tr( "Keep the upscaled ones" ), this );
	keep->setObjectName( QStringLiteral( "upscaleAllKeep" ) );
	keep->setChecked( true );
	keep->setToolTip( tr( "On: a map that is upscaled already is left as it is. Off: one made with another model or scale is made again." ) );
	options->addWidget( keep );
	options->addStretch( 1 );

	auto * const creates = new QHBoxLayout;
	creates->addWidget( new QLabel( tr( "Create the missing" ), this ) );
	for ( const int slot : { mtr::SLOT_ROUGHNESS, mtr::SLOT_METALNESS, mtr::SLOT_OCCLUSION, mtr::SLOT_HEIGHT } ) {
		createChecks[slot] = new QCheckBox( tr( SLOT_TITLES[slot] ), this );
		createChecks[slot]->setObjectName( QStringLiteral( "upscaleAll_%1_create" ).arg( QLatin1String( mtr::SLOT_NAMES[slot].id ) ) );
		createChecks[slot]->setToolTip( tr( "A material without this map gets one, made from its other maps as Create does in the Material Maps panel" ) );
		creates->addWidget( createChecks[slot] );
	}
	creates->addStretch( 1 );

	summary = new QLabel( tr( "Scan counts the maps of the choice; Start upscales and creates them one after another." ), this );
	summary->setObjectName( QStringLiteral( "upscaleAllSummary" ) );
	summary->setWordWrap( true );

	scanButton = new QPushButton( tr( "Scan" ), this );
	scanButton->setObjectName( QStringLiteral( "upscaleAllScan" ) );
	startButton = new QPushButton( tr( "Start" ), this );
	startButton->setObjectName( QStringLiteral( "upscaleAllStart" ) );
	pauseButton = new QPushButton( tr( "Pause" ), this );
	pauseButton->setObjectName( QStringLiteral( "upscaleAllPause" ) );
	pauseButton->setToolTip( tr( "The map that runs is finished, no other one starts" ) );
	cancelButton = new QPushButton( tr( "Cancel" ), this );
	cancelButton->setObjectName( QStringLiteral( "upscaleAllCancel" ) );
	cancelButton->setToolTip( tr( "Ends the run; the maps that are made stay" ) );
	revertButton = new QPushButton( tr( "Revert All..." ), this );
	revertButton->setObjectName( QStringLiteral( "upscaleAllRevert" ) );
	revertButton->setToolTip( tr( "The upscaled maps of the choice name the images they had before again; the files stay" ) );
	progress = new QProgressBar( this );
	progress->setObjectName( QStringLiteral( "upscaleAllProgress" ) );
	progress->setVisible( false );

	auto * const buttons = new QHBoxLayout;
	for ( QPushButton * const button : { scanButton, startButton, pauseButton, cancelButton, revertButton } ) {
		buttons->addWidget( button );
	}
	buttons->addWidget( progress, 1 );
	buttons->addStretch( 0 );

	results = new QTreeWidget( this );
	results->setObjectName( QStringLiteral( "upscaleAllResults" ) );
	results->setHeaderLabels( { tr( "Material" ), tr( "Map" ), tr( "Result" ) } );
	results->setRootIsDecorated( false );
	results->setUniformRowHeights( true );
	results->setAlternatingRowColors( true );
	results->header()->setStretchLastSection( true );
	results->setColumnWidth( 0, 360 );
	results->setColumnWidth( 1, 90 );
	results->setToolTip( tr( "A double click opens the material in the Material Editor" ) );

	status = new QLabel( this );
	status->setObjectName( QStringLiteral( "upscaleAllStatus" ) );
	status->setWordWrap( true );
	status->setTextInteractionFlags( Qt::TextSelectableByMouse );

	gpu = new QLabel( this );
	gpu->setObjectName( QStringLiteral( "upscaleAllGpu" ) );
	gpu->setWordWrap( true );
	gpu->setToolTip( tr( "The adapter the models run on: how busy it is, its video memory with every program's share and the editor's own, "
						 "and the models the generator holds in memory. They stay while 3 GB of video memory are free beside them, four at most." ) );

	auto * const layout = new QVBoxLayout( this );
	layout->setContentsMargins( 4, 4, 4, 4 );
	layout->setSpacing( 4 );
	layout->addLayout( top );
	layout->addLayout( options );
	layout->addLayout( creates );
	layout->addWidget( summary );
	layout->addLayout( buttons );
	layout->addWidget( results, 1 );
	layout->addWidget( status );
	layout->addWidget( gpu );

	gpuTimer.setInterval( GPU_SAMPLE_MSEC );
	connect( &gpuTimer, &QTimer::timeout, this, &UpscaleAll::UpdateGpu );
	retry.setSingleShot( true );
	connect( &retry, &QTimer::timeout, this, &UpscaleAll::Pump );
	connect( scanButton, &QPushButton::clicked, this, &UpscaleAll::ShowScan );
	connect( startButton, &QPushButton::clicked, this, [this] { Start( false ); } );
	connect( pauseButton, &QPushButton::clicked, this, [this] {
		if ( paused ) {
			Resume();
		} else {
			Pause( tr( "Paused." ) );
		}
	} );
	connect( cancelButton, &QPushButton::clicked, this, &UpscaleAll::Cancel );
	connect( revertButton, &QPushButton::clicked, this, [this] {
		QList<Item> items;
		QString error;
		if ( !Scan( true, items, error ) || items.isEmpty() ) {
			SetStatus( error.isEmpty() ? tr( "No map of the choice is upscaled or created." ) : error );
			return;
		}
		QMessageBox box( QMessageBox::Question, tr( "Revert All" ),
			tr( "%n maps name the images they had before again; a created one leaves its material. The files stay in the project folder.", nullptr, static_cast<int>( items.size() ) ),
			QMessageBox::Yes | QMessageBox::Cancel, this );
		box.setObjectName( QStringLiteral( "upscaleAllRevertDialog" ) );
		box.setDefaultButton( QMessageBox::Cancel );
		// accept() of the test script counts as Yes
		const int answer = box.exec();
		if ( answer == QMessageBox::Yes || answer == QDialog::Accepted ) {
			Start( true );
		}
	} );
	connect( settingsButton, &QPushButton::clicked, maps, &MaterialMaps::ShowSettings );
	connect( maps, &MaterialMaps::mapFinished, this, &UpscaleAll::MapFinished );
	connect( results, &QTreeWidget::itemActivated, this, [this]( QTreeWidgetItem * item ) { emit materialActivated( item->text( 0 ) ); } );
	connect( client, &EngineClient::aboutToShutdown, this, [this] {
		running = false;
		todo.clear();
		retry.stop();
		gpuSampler.Stop();
	} );
	connect( &gpuSampler, &GpuSampler::sampled, this, [this]( bool ok, const QString & name, float load, quint64 used, quint64 dedicated, quint64 processUsage ) {
		const auto gb = []( quint64 bytes ) { return QString::number( static_cast<double>( bytes ) / BYTES_PER_GB, 'f', 1 ); };
		QStringList parts;
		if ( ok ) {
			parts.append( name );
			if ( load >= 0.0f ) {
				parts.append( tr( "load %1 %" ).arg( qRound( load ) ) );
			}
			parts.append( used > 0 ? tr( "video memory %1 of %2 GB, the editor %3 GB" ).arg( gb( used ), gb( dedicated ), gb( processUsage ) )
								   : tr( "video memory: the editor %1 of %2 GB" ).arg( gb( processUsage ), gb( dedicated ) ) );
		}
		gpuText = parts.join( QStringLiteral( "  |  " ) );
		UpdateGpu();
	} );
	connect( maps, &MaterialMaps::settingsChanged, this, [this] {
		if ( isVisible() ) {
			WatchGpu();
		}
	} );
	UpdateView();
}

void UpscaleAll::showEvent( QShowEvent * event ) {
	QWidget::showEvent( event );
	WatchGpu();
	UpdateGpu();
	gpuTimer.start();
}

void UpscaleAll::hideEvent( QHideEvent * event ) {
	QWidget::hideEvent( event );
	gpuTimer.stop();
	gpuSampler.Stop();
}

void UpscaleAll::WatchGpu() {
	const texgen::DeviceDesc device = maps->GeneratorSettings().Device();
	gpuText.clear();
	if ( device.kind == texgen::DeviceKind::CPU ) {
		gpuSampler.Stop();
	} else {
		gpuSampler.Start( ( device.kind == texgen::DeviceKind::AUTO ) ? texgen::BestAdapter() : device.adapter );
	}
}

void UpscaleAll::UpdateGpu() {
	const QStringList loaded = maps->LoadedModels();
	const QString models = loaded.isEmpty() ? tr( "no model in memory" ) : tr( "in memory: %1" ).arg( loaded.join( QStringLiteral( ", " ) ) );
	if ( maps->GeneratorSettings().Device().kind == texgen::DeviceKind::CPU ) {
		gpu->setText( tr( "The models run on the CPU; %1." ).arg( models ) );
	} else {
		gpu->setText( gpuText.isEmpty() ? models : gpuText + QStringLiteral( "  |  " ) + models );
	}
}

QString UpscaleAll::State() const {
	return !running ? QStringLiteral( "idle" ) : paused ? QStringLiteral( "paused" )
														: QStringLiteral( "running" );
}

void UpscaleAll::SetStatus( const QString & text ) {
	status->setText( text );
}

bool UpscaleAll::EngineBusy() const {
	editorDocumentState_t state = {};
	client->Engine()->GetDocumentState( state );
	return state.playing || state.building;
}

QString UpscaleAll::MissingModel() const {
	const texgenui::Settings & settings = maps->GeneratorSettings();
	for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
		if ( !slotChecks[slot]->isChecked() ) {
			continue;
		}
		const texgenui::Task task = SlotTask( slot );
		const QString id = settings.ModelFor( task, maps->Models() );
		const texgenui::ModelInfo * const model = maps->Models().Find( id );
		if ( model == nullptr || !model->installed ) {
			return tr( "The model for '%1' (%2) is not installed: see Texture AI... for the models and their folder." )
				.arg( texgenui::TaskTitle( task ), id.isEmpty() ? tr( "none chosen" ) : id );
		}
	}
	// a created map: the metalness needs no model, the occlusion takes the height's
	for ( const int slot : CREATE_SLOTS ) {
		if ( !createChecks[slot]->isChecked() || slot == mtr::SLOT_METALNESS ) {
			continue;
		}
		const texgenui::Task task = ( slot == mtr::SLOT_ROUGHNESS ) ? texgenui::Task::ROUGHNESS : texgenui::Task::HEIGHT;
		const QString id = settings.ModelFor( task, maps->Models() );
		const texgenui::ModelInfo * const model = maps->Models().Find( id );
		if ( id != texgenui::CLASSIC_MODEL && ( model == nullptr || !model->installed ) ) {
			return tr( "The model for '%1' (%2) is not installed: see Texture AI... for the models and their folder." )
				.arg( texgenui::TaskTitle( task ), id.isEmpty() ? tr( "none chosen" ) : id );
		}
	}
	return QString();
}

QString UpscaleAll::ModelLine() const {
	const texgenui::Settings & settings = maps->GeneratorSettings();
	QStringList models;
	for ( const texgenui::Task task : { texgenui::Task::UPSCALE_COLOR, texgenui::Task::UPSCALE_NORMAL } ) {
		bool wanted = false;
		for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
			wanted = wanted || ( slotChecks[slot]->isChecked() && SlotTask( slot ) == task );
		}
		if ( !wanted ) {
			continue;
		}
		const QString id = settings.ModelFor( task, maps->Models() );
		const texgenui::ModelInfo * const model = maps->Models().Find( id );
		const QString title = ( model != nullptr ) ? model->title : id.isEmpty() ? tr( "no model" )
																				 : id;
		if ( !models.contains( title ) ) {
			models.append( title );
		}
	}
	// only maps to create: no upscale is told
	if ( models.isEmpty() ) {
		return QString();
	}
	return tr( "x%1 with %2, a result at most %3 pixels wide." ).arg( settings.scale ).arg( models.join( tr( " and " ) ) ).arg( settings.maxSize );
}

bool UpscaleAll::Scan( bool revert, QList<Item> & items, QString & error ) {
	items.clear();
	scannedMaterials = 0;
	scannedMaps = 0;
	scannedUpscaled = 0;
	scannedCreates = 0;
	scannedMissing = 0;
	idEditorEngine * const engine = client->Engine();
	// what a created map is made from depends on the model chosen for it
	const texgenui::Settings & settings = maps->GeneratorSettings();
	const bool classicRoughness = settings.ModelFor( texgenui::Task::ROUGHNESS, maps->Models() ) == texgenui::CLASSIC_MODEL;
	const bool classicHeight = settings.ModelFor( texgenui::Task::HEIGHT, maps->Models() ) == texgenui::CLASSIC_MODEL;

	const QString scopeId = scope->currentData().toString();
	const bool modelsOnly = scopeId == QLatin1String( "models" );
	const bool mapOnly = scopeId == QLatin1String( "map" ) || scopeId == QLatin1String( "chosen" );
	QSet<QString> mapMaterials;
	if ( scopeId == QLatin1String( "chosen" ) ) {
		if ( chosen.isEmpty() ) {
			error = tr( "No model is chosen: the menu of a model or of an entity has Upscale Textures." );
			return false;
		}
		mapMaterials = chosen;
	} else if ( mapOnly ) {
		if ( engine->CurrentMap()[0] == '\0' ) {
			error = tr( "No map is open: open one, or choose All materials." );
			return false;
		}
		engine->EnumMapMaterials( []( void * context, const char * name ) {
			static_cast<QSet<QString> *>( context )->insert( QString::fromLocal8Bit( name ).toLower() );
		},
			&mapMaterials );
	}

	struct found_t {
		QString name;
		std::string text;
	};
	QList<found_t> found;
	engine->EnumMaterialTexts( []( void * context, const char * name, const char * text ) {
		static_cast<QList<found_t> *>( context )->append( { QString::fromLocal8Bit( name ), std::string( text ) } );
	},
		&found );
	std::ranges::sort( found, []( const found_t & a, const found_t & b ) { return a.name < b.name; } );

	const QString part = filter->text().trimmed();
	// materials share images: an image is looked up once
	QHash<QString, bool> upscaledImages;
	// The game's materials name many textures its data does not have: a third of the maps.
	// The key is the image with its slot's usage, which names the file.
	QHash<QString, bool> existingImages;
	const auto exists = [&]( const QString & image, int slot ) {
		const QString key = image + QLatin1Char( '#' ) + QString::number( qMin( slot, static_cast<int>( mtr::SLOT_ROUGHNESS ) ) );
		auto found = existingImages.constFind( key );
		if ( found == existingImages.constEnd() ) {
			found = existingImages.insert( key, maps->ImageExists( image, slot ) );
		}
		return *found;
	};
	for ( const found_t & material : std::as_const( found ) ) {
		if ( ( !part.isEmpty() && !material.name.contains( part, Qt::CaseInsensitive ) ) || ( mapOnly && !mapMaterials.contains( material.name.toLower() ) ) ) {
			continue;
		}
		// the game keeps the materials of its models under models/
		if ( modelsOnly && !material.name.startsWith( QLatin1String( "models/" ), Qt::CaseInsensitive ) ) {
			continue;
		}
		mtr::decl_t decl;
		std::string parseError;
		if ( !mtr::ParseDecl( material.text, decl, parseError ) ) {
			continue;
		}
		bool counted = false;
		QString images[mtr::SLOT_COUNT];
		for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
			const mtr::slot_t map = mtr::FindSlot( material.text, decl, slot );
			images[slot] = map.found ? QString::fromLatin1( map.image.data(), static_cast<qsizetype>( map.image.size() ) ) : QString();
		}
		// The maps the material lacks, before its upscales: they are made from the maps as they are.
		// A material without the maps one is made from is left alone.
		const auto has = [&]( int slot ) { return !images[slot].isEmpty(); };
		// a map another one can be made from: the material names it and its texture is there
		const auto source = [&]( int slot ) { return has( slot ) && !IsBuiltIn( images[slot] ) && exists( images[slot], slot ); };
		const bool heightSource = classicHeight ? source( mtr::SLOT_NORMAL ) : source( mtr::SLOT_DIFFUSE );
		for ( const int slot : CREATE_SLOTS ) {
			if ( !createChecks[slot]->isChecked() ) {
				continue;
			}
			bool wanted = false;
			if ( revert ) {
				wanted = has( slot ) && maps->IsCreated( images[slot] );
			} else if ( !has( slot ) ) {
				switch ( slot ) {
					case mtr::SLOT_ROUGHNESS: wanted = classicRoughness ? source( mtr::SLOT_SPECULAR ) : source( mtr::SLOT_DIFFUSE ); break;
					case mtr::SLOT_METALNESS: wanted = source( mtr::SLOT_DIFFUSE ) && source( mtr::SLOT_SPECULAR ); break;
					case mtr::SLOT_HEIGHT:	  wanted = heightSource; break;
					default:				  wanted = source( mtr::SLOT_HEIGHT ) || heightSource; break;
				}
			}
			if ( wanted ) {
				scannedMaterials += counted ? 0 : 1;
				counted = true;
				scannedCreates++;
				items.append( { material.name, slot, !revert } );
			}
		}
		for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
			if ( !slotChecks[slot]->isChecked() ) {
				continue;
			}
			const QString & image = images[slot];
			if ( image.isEmpty() || IsBuiltIn( image ) ) {
				continue;
			}
			if ( !exists( image, slot ) ) {
				scannedMissing++;
				continue;
			}
			auto upscaled = upscaledImages.constFind( image );
			if ( upscaled == upscaledImages.constEnd() ) {
				upscaled = upscaledImages.insert( image, maps->IsUpscaled( image ) );
			}
			if ( !counted ) {
				counted = true;
				scannedMaterials++;
			}
			scannedUpscaled += *upscaled ? 1 : 0;
			// a revert takes the upscaled ones; an upscale the others, and with Keep off all of them
			if ( revert ? *upscaled : ( !*upscaled || !keep->isChecked() ) ) {
				items.append( { material.name, slot } );
			}
		}
	}
	scannedMaps = static_cast<int>( items.size() ) - scannedCreates;
	return true;
}

void UpscaleAll::ShowScan() {
	if ( running ) {
		return;
	}
	QList<Item> items;
	QString error;
	if ( !Scan( false, items, error ) ) {
		summary->setText( error );
		return;
	}
	summary->setText( tr( "%1 materials: %2 maps to upscale, %3 to create, %4 upscaled already. %5" )
						  .arg( scannedMaterials )
						  .arg( scannedMaps )
						  .arg( scannedCreates )
						  .arg( scannedUpscaled )
						  .arg( ModelLine() )
		+ ( scannedMissing > 0 ? tr( " Left out: %n maps that name textures the game's data does not have.", nullptr, scannedMissing ) : QString() ) );
	lastResult = QStringLiteral( "scanned %1 materials %2 maps %3 upscaled" ).arg( scannedMaterials ).arg( scannedMaps ).arg( scannedUpscaled );
	if ( scannedMissing > 0 ) {
		lastResult += QStringLiteral( " %1 missing" ).arg( scannedMissing );
	}
	if ( scannedCreates > 0 ) {
		lastResult += QStringLiteral( " %1 to create" ).arg( scannedCreates );
	}
}

void UpscaleAll::Choose( const QStringList & materials, const QString & what ) {
	if ( running ) {
		SetStatus( tr( "A run is on: cancel it to choose other materials." ) );
		return;
	}
	chosen.clear();
	for ( const QString & material : materials ) {
		chosen.insert( material.toLower() );
	}
	scope->setCurrentIndex( scope->findData( QStringLiteral( "chosen" ) ) );
	filter->clear();
	ShowScan();
	SetStatus( tr( "Chosen: %1. Start upscales its maps." ).arg( what ) );
}

void UpscaleAll::Command( const QString & what, const QString & scopeId, const QString & part ) {
	// the console runs this inside the engine's frame, where it takes no new material text
	if ( client->InFrame() ) {
		QTimer::singleShot( COMMAND_RETRY_MSEC, this, [this, what, scopeId, part] { Command( what, scopeId, part ); } );
		return;
	}
	if ( !scopeId.isEmpty() && !running ) {
		const int index = scope->findData( scopeId );
		if ( index == -1 ) {
			SetStatus( tr( "'%1' is no scope: all, models, map or model." ).arg( scopeId ) );
			lastResult = QStringLiteral( "failed: scope" );
			return;
		}
		scope->setCurrentIndex( index );
		if ( scopeId == QLatin1String( "chosen" ) ) {
			chosen.clear();
			for ( const QString & material : part.split( QLatin1Char( ';' ), Qt::SkipEmptyParts ) ) {
				chosen.insert( material.toLower() );
			}
			filter->clear();
		} else {
			filter->setText( part );
		}
	}
	if ( what == QLatin1String( "scan" ) ) {
		ShowScan();
	} else if ( what == QLatin1String( "start" ) ) {
		Start( false );
	} else if ( what == QLatin1String( "revert" ) ) {
		Start( true );
	} else if ( what == QLatin1String( "pause" ) ) {
		if ( running && !paused ) {
			Pause( tr( "Paused." ) );
		} else if ( running ) {
			Resume();
		}
	} else if ( what == QLatin1String( "cancel" ) ) {
		Cancel();
	} else {
		SetStatus( tr( "'%1' is no action: scan, start, pause, cancel or revert." ).arg( what ) );
	}
}

void UpscaleAll::Start( bool revert ) {
	if ( running ) {
		return;
	}
	QString error = revert ? QString() : MissingModel();
	QList<Item> items;
	if ( !error.isEmpty() || !Scan( revert, items, error ) ) {
		lastResult = QStringLiteral( "failed: " ) + error;
		SetStatus( error );
		return;
	}
	if ( items.isEmpty() ) {
		lastResult = QStringLiteral( "nothing to do" );
		SetStatus( revert ? tr( "No map of the choice is upscaled or created." ) : tr( "Every map of the choice is made already." ) );
		return;
	}
	action = revert ? QStringLiteral( "revert" ) : QStringLiteral( "upscale" );
	todo = items;
	inFlight.clear();
	total = static_cast<int>( todo.size() );
	done = created = reused = skipped = failed = sincePurge = 0;
	activeMsec = 0;
	results->clear();
	running = true;
	paused = false;
	clock.start();
	client->Engine()->SetBulkImages( true );
	SetStatus( revert ? tr( "Reverting %n maps...", nullptr, total ) : tr( "Making %n maps. %1", nullptr, total ).arg( ModelLine() ) );
	Pump();
}

void UpscaleAll::Pause( const QString & why ) {
	if ( !running || paused ) {
		return;
	}
	paused = true;
	activeMsec += clock.elapsed();
	SetStatus( why );
	UpdateView();
}

void UpscaleAll::Resume() {
	if ( !running || !paused ) {
		return;
	}
	paused = false;
	clock.start();
	SetStatus( QString() );
	Pump();
}

void UpscaleAll::Cancel() {
	if ( !running ) {
		return;
	}
	const bool hadJobs = !inFlight.isEmpty();
	activeMsec += paused ? 0 : clock.elapsed();
	running = false;
	todo.clear();
	inFlight.clear();
	retry.stop();
	if ( hadJobs ) {
		maps->CancelAll();
	}
	Finish();
}

void UpscaleAll::Pump() {
	if ( !running || paused || pumping ) {
		return;
	}
	// between two frames only: the engine takes a material's text and frees images there
	if ( client->InPump() || client->InFrame() ) {
		retry.start( RETRY_MSEC );
		return;
	}
	if ( EngineBusy() ) {
		retry.start( BUSY_RETRY_MSEC );
		return;
	}
	idEditorEngine * const engine = client->Engine();
	if ( sincePurge >= PURGE_EVERY ) {
		engine->PurgeBulkImages();
		sincePurge = 0;
	}

	pumping = true;
	int direct = 0;
	bool wait = false;
	while ( !todo.isEmpty() && inFlight.size() < JOBS_AHEAD && direct < DIRECT_PER_PUMP ) {
		if ( action == QLatin1String( "upscale" ) ) {
			const QStorageInfo disk( QString::fromLocal8Bit( engine->ProjectFolder() ) );
			if ( disk.isValid() && disk.bytesAvailable() < MIN_FREE_BYTES ) {
				pumping = false;
				Pause( tr( "Paused: less than 2 GB are free on %1, where the project folder is." ).arg( disk.rootPath() ) );
				return;
			}
		}
		const Item item = todo.first();
		QString message;
		const MaterialMaps::Bulk outcome = maps->RunBulk( item.material, item.slot, item.create ? QStringLiteral( "generate" ) : action, message );
		if ( outcome == MaterialMaps::Bulk::LATER ) {
			wait = true;
			break;
		}
		todo.removeFirst();
		if ( outcome == MaterialMaps::Bulk::QUEUED ) {
			inFlight.append( item );
		} else {
			Record( item, outcome, message );
			direct++;
		}
	}
	pumping = false;

	if ( todo.isEmpty() && inFlight.isEmpty() ) {
		activeMsec += clock.elapsed();
		Finish();
		return;
	}
	// a job of ours that ends pumps again; otherwise the file is made by a job of another panel
	if ( direct >= DIRECT_PER_PUMP || ( wait && inFlight.isEmpty() ) ) {
		retry.start( wait ? RETRY_MSEC : 0 );
	}
	UpdateView();
}

void UpscaleAll::MapFinished( const QString & material, int slot, const QString &, bool ok, const QString & message, bool bulk ) {
	// a row of the Material Maps panel may run the same map of the same material
	if ( !bulk ) {
		return;
	}
	const auto found = std::ranges::find_if( inFlight, [&]( const Item & item ) { return item.material == material && item.slot == slot; } );
	if ( found == inFlight.end() ) {
		return;
	}
	const Item item = *found;
	inFlight.erase( found );
	if ( !ok && message == QLatin1String( "cancelled" ) ) {
		// the Material Maps panel's Cancel ended the job: the run waits for its user
		todo.prepend( item );
		Pause( tr( "Paused: the jobs were cancelled in the Material Maps panel." ) );
	} else {
		Record( item, ok ? MaterialMaps::Bulk::QUEUED : MaterialMaps::Bulk::FAILED, message );
	}
	// not from inside the generator's own end of the job
	retry.start( 0 );
	UpdateView();
}

void UpscaleAll::Record( const Item & item, MaterialMaps::Bulk outcome, const QString & message ) {
	QString text = message;
	switch ( outcome ) {
		case MaterialMaps::Bulk::QUEUED: ( item.create ? created : done )++; break; // a job that ended well
		case MaterialMaps::Bulk::DONE:	 ( action == QLatin1String( "revert" ) ? done : reused )++; break;
		case MaterialMaps::Bulk::SKIPPED:
			skipped++;
			text = tr( "skipped: %1" ).arg( message );
			break;
		default:
			failed++;
			text = tr( "FAILED: %1" ).arg( message );
			break;
	}
	sincePurge++;
	auto * const row = new QTreeWidgetItem( results, { item.material, QString::fromLatin1( mtr::SLOT_NAMES[item.slot].id ), text } );
	row->setToolTip( 2, text );
	results->scrollToItem( row );
}

void UpscaleAll::Finish() {
	const bool cancelled = done + created + reused + skipped + failed < total;
	running = false;
	paused = false;
	idEditorEngine * const engine = client->Engine();
	engine->PurgeBulkImages();
	engine->SetBulkImages( false );
	const QString counts = ( action == QLatin1String( "revert" ) )
		? tr( "%1 reverted, %2 failed" ).arg( done ).arg( failed )
		: tr( "%1 upscaled, %2 created, %3 taken from another material, %4 skipped, %5 failed" ).arg( done ).arg( created ).arg( reused ).arg( skipped ).arg( failed );
	SetStatus( tr( "%1: %2 of %3 maps in %4." ).arg( cancelled ? tr( "Cancelled" ) : tr( "Done" ), counts ).arg( total ).arg( Duration( activeMsec ) ) );
	lastResult = QStringLiteral( "%1 %2 done %3 reused %4 skipped %5 failed %6" )
					 .arg( cancelled ? QStringLiteral( "cancelled" ) : QStringLiteral( "finished" ), action )
					 .arg( done )
					 .arg( reused )
					 .arg( skipped )
					 .arg( failed );
	if ( created > 0 ) {
		lastResult += QStringLiteral( " created %1" ).arg( created );
	}
	UpdateView();
}

void UpscaleAll::UpdateView() {
	for ( QWidget * const widget : std::initializer_list<QWidget *>{ scope, filter, keep, scanButton, startButton, revertButton, settingsButton } ) {
		widget->setEnabled( !running );
	}
	for ( QCheckBox * const check : slotChecks ) {
		check->setEnabled( !running );
	}
	for ( QCheckBox * const check : createChecks ) {
		if ( check != nullptr ) {
			check->setEnabled( !running );
		}
	}
	pauseButton->setEnabled( running );
	pauseButton->setText( paused ? tr( "Resume" ) : tr( "Pause" ) );
	cancelButton->setEnabled( running );
	progress->setVisible( running );
	if ( !running ) {
		return;
	}
	const int processed = done + created + reused + skipped + failed;
	progress->setRange( 0, total );
	progress->setValue( processed );
	QString format = QStringLiteral( "%v / %m" );
	// what a job takes: the maps that needed none are no measure
	if ( !paused && done + created >= ETA_AFTER && action == QLatin1String( "upscale" ) ) {
		const qint64 perMap = ( activeMsec + clock.elapsed() ) / ( done + created );
		format += tr( ", about %1 left" ).arg( Duration( perMap * ( total - processed ) ) );
	}
	progress->setFormat( format );
}
