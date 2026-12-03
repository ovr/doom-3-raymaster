// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "MaterialMaps.h"

#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

#include "../api/EditorEngineApi.h"
#include "../texgenui/CompareView.h"
#include "../texgenui/TexGenSettingsDialog.h"
#include "EngineClient.h"
#include "MaterialEditor.h"
#include "ThumbnailCache.h"

namespace {

constexpr int PICTURE_SIZE = 56;
// a batch feeds the queue this far ahead: every waiting job holds an exported input on the disk
constexpr int BATCH_AHEAD = 2;
constexpr int RETRY_MSEC = 50;
const QString CACHE_FOLDER = QStringLiteral( "texgen/cache" );

struct SlotTitle {
	const char * title;
	bool drawn; // the renderer samples the map
};

const SlotTitle SLOT_TITLES[mtr::SLOT_COUNT] = {
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Diffuse" ), true },
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Normal" ), true },
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Specular" ), true },
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Roughness" ), true },
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Metalness" ), true },
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Occlusion" ), true },
	{ QT_TRANSLATE_NOOP( "MaterialMaps", "Height" ), true }
};

[[nodiscard]] int SlotUsage( int slot ) {
	switch ( slot ) {
		case mtr::SLOT_DIFFUSE:	 return EDITOR_IMAGE_DIFFUSE;
		case mtr::SLOT_NORMAL:	 return EDITOR_IMAGE_BUMP;
		case mtr::SLOT_SPECULAR: return EDITOR_IMAGE_SPECULAR;
		// a mask is loaded as the material loads it: as a specular map
		default:				 return EDITOR_IMAGE_SPECULAR;
	}
}

[[nodiscard]] texgen::MapKind SlotKind( int slot ) {
	return ( slot == mtr::SLOT_NORMAL )								  ? texgen::MapKind::NORMAL
		: ( slot == mtr::SLOT_DIFFUSE || slot == mtr::SLOT_SPECULAR ) ? texgen::MapKind::COLOR
																	  : texgen::MapKind::MASK;
}

// a name that is a path the file system takes: lower case letters, digits, _ - and /
[[nodiscard]] QString SafeName( const QString & name ) {
	QString safe = name.toLower();
	for ( QChar & c : safe ) {
		const bool keep = ( c >= QLatin1Char( 'a' ) && c <= QLatin1Char( 'z' ) ) || c.isDigit() || c == QLatin1Char( '_' ) || c == QLatin1Char( '-' ) || c == QLatin1Char( '/' );
		if ( !keep ) {
			c = QLatin1Char( '_' );
		}
	}
	while ( safe.startsWith( QLatin1Char( '/' ) ) ) {
		safe.remove( 0, 1 );
	}
	return safe;
}

// an image that is one file, not a program of several
[[nodiscard]] bool IsPlainImage( const QString & image ) {
	return !image.isEmpty() && !image.contains( QLatin1Char( '(' ) ) && !image.contains( QLatin1Char( ' ' ) ) && !image.startsWith( QLatin1Char( '_' ) );
}

// The files of an image program, "heightmap (textures/a_bmp.tga, 4)": what is neither a function,
// a number nor a bracket.
[[nodiscard]] QStringList ProgramFiles( const QString & program ) {
	QStringList files;
	QRegularExpressionMatchIterator words = QRegularExpression( QStringLiteral( "[^\\s(),]+" ) ).globalMatch( program );
	while ( words.hasNext() ) {
		const QRegularExpressionMatch word = words.next();
		bool number = false;
		static_cast<void>( word.captured().toDouble( &number ) );
		// a function stands before a bracket; a file may have no folder
		const bool function = QStringView( program ).mid( word.capturedEnd() ).trimmed().startsWith( QLatin1Char( '(' ) );
		if ( !number && !function && !files.contains( word.captured() ) ) {
			files.append( word.captured() );
		}
	}
	return files;
}

[[nodiscard]] QString WithoutExtension( QString image ) {
	if ( image.endsWith( QLatin1String( ".tga" ), Qt::CaseInsensitive ) ) {
		image.chop( 4 );
	}
	return image;
}

// what the generator remembers of a result, in <image>.texgen.json beside its file
struct Sidecar {
	bool valid = false;
	QString action;
	QString model;
	QString source;		  // the image the line named before
	QString madeFrom;	  // the image the model read
	bool hadLine = false; // false: the material had no line of the slot
	int scale = 1;
};

[[nodiscard]] Sidecar ReadSidecar( const QString & file ) {
	Sidecar sidecar;
	QFile in( file );
	if ( !in.open( QIODevice::ReadOnly ) ) {
		return sidecar;
	}
	const QJsonObject object = QJsonDocument::fromJson( in.readAll() ).object();
	if ( object.isEmpty() ) {
		return sidecar;
	}
	sidecar.valid = true;
	sidecar.action = object.value( QLatin1String( "action" ) ).toString();
	sidecar.model = object.value( QLatin1String( "model" ) ).toString();
	sidecar.source = object.value( QLatin1String( "source" ) ).toString();
	sidecar.madeFrom = object.value( QLatin1String( "madeFrom" ) ).toString();
	sidecar.hadLine = object.value( QLatin1String( "hadLine" ) ).toBool();
	sidecar.scale = object.value( QLatin1String( "scale" ) ).toInt( 1 );
	return sidecar;
}

[[nodiscard]] QString QStringFrom( std::string_view text ) {
	return QString::fromLatin1( text.data(), static_cast<qsizetype>( text.size() ) );
}

} // namespace

// a material's text as the engine has it, parsed
struct MaterialMaps::Document {
	std::string text;
	mtr::decl_t decl;
	bool implicit = false;
	mtr::slot_t maps[mtr::SLOT_COUNT];
};

MaterialMaps::MaterialMaps( EngineClient * engineClient, MaterialEditor * materialEditor, ThumbnailCache * thumbnailCache, QWidget * parent )
	: QWidget( parent ), client( engineClient ), editor( materialEditor ), thumbnails( thumbnailCache ) {
	title = new QLabel( tr( "Open a material in the Material Editor to see its maps." ), this );
	title->setObjectName( QStringLiteral( "texGenTitle" ) );
	title->setWordWrap( true );

	upscaleAllButton = new QPushButton( tr( "Upscale Checked" ), this );
	upscaleAllButton->setObjectName( QStringLiteral( "texGenUpscaleAll" ) );
	upscaleAllButton->setToolTip( tr( "Upscales every checked map the material has, one job each" ) );
	createAllButton = new QPushButton( tr( "Create Missing" ), this );
	createAllButton->setObjectName( QStringLiteral( "texGenCreateAll" ) );
	createAllButton->setToolTip( tr( "Creates every checked map the material does not have, one job each" ) );
	auto * const settingsButton = new QPushButton( tr( "Texture AI..." ), this );
	settingsButton->setObjectName( QStringLiteral( "texGenSettingsButton" ) );
	settingsButton->setToolTip( tr( "The device, the models and the size of the results" ) );

	auto * const top = new QHBoxLayout;
	top->addWidget( upscaleAllButton );
	top->addWidget( createAllButton );
	top->addStretch( 1 );
	top->addWidget( settingsButton );

	auto * const grid = new QGridLayout;
	grid->setContentsMargins( 0, 0, 0, 0 );
	grid->setHorizontalSpacing( 6 );
	grid->setVerticalSpacing( 8 );
	grid->setColumnStretch( 2, 1 );
	for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
		Row & row = rows[slot];
		const QString id = QString::fromLatin1( mtr::SLOT_NAMES[slot].id );
		const QString prefix = QStringLiteral( "texGen_" ) + id + QLatin1Char( '_' );
		row.check = new QCheckBox( this );
		row.check->setObjectName( prefix + QStringLiteral( "check" ) );
		row.check->setChecked( true );
		row.check->setToolTip( tr( "Included in Upscale Checked and Create Missing" ) );
		row.picture = new QLabel( this );
		row.picture->setFixedSize( PICTURE_SIZE, PICTURE_SIZE );
		row.picture->setFrameShape( QFrame::StyledPanel );
		row.picture->setAlignment( Qt::AlignCenter );
		auto * const name = new QLabel( QStringLiteral( "<b>%1</b>" ).arg( tr( SLOT_TITLES[slot].title ) ), this );
		row.image = new QLabel( this );
		row.image->setObjectName( prefix + QStringLiteral( "image" ) );
		row.image->setTextInteractionFlags( Qt::TextSelectableByMouse );
		// a long name is cut at the dock's edge, not a reason to widen it; the tooltip has all of it
		row.image->setSizePolicy( QSizePolicy::Ignored, QSizePolicy::Preferred );
		row.info = new QLabel( this );
		row.info->setObjectName( prefix + QStringLiteral( "info" ) );
		row.info->setWordWrap( true );
		row.info->setSizePolicy( QSizePolicy::Ignored, QSizePolicy::Preferred );
		row.upscale = new QPushButton( tr( "Upscale" ), this );
		row.upscale->setObjectName( prefix + QStringLiteral( "upscale" ) );
		row.create = new QPushButton( tr( "Create" ), this );
		row.create->setObjectName( prefix + QStringLiteral( "create" ) );
		row.revert = new QPushButton( tr( "Revert" ), this );
		row.revert->setObjectName( prefix + QStringLiteral( "revert" ) );
		row.revert->setToolTip( tr( "Names the image the material had before again; the files stay" ) );
		row.show = new QPushButton( tr( "Show" ), this );
		row.show->setObjectName( prefix + QStringLiteral( "show" ) );
		row.show->setToolTip( tr( "The map in a window of its own, before and after side by side" ) );

		// the buttons under the texts: the panel is a narrow dock
		auto * const buttons = new QHBoxLayout;
		buttons->setSpacing( 4 );
		for ( QPushButton * const button : { row.upscale, row.create, row.revert, row.show } ) {
			// four in a row of a narrow dock: they share its width
			button->setSizePolicy( QSizePolicy::Ignored, QSizePolicy::Fixed );
			button->setMinimumWidth( 40 );
			button->setStyleSheet( QStringLiteral( "padding-left: 2px; padding-right: 2px;" ) );
			buttons->addWidget( button, 1 );
		}
		auto * const texts = new QVBoxLayout;
		texts->setSpacing( 1 );
		texts->addWidget( name );
		texts->addWidget( row.image );
		texts->addWidget( row.info );
		texts->addLayout( buttons );
		grid->addWidget( row.check, slot, 0, Qt::AlignTop );
		grid->addWidget( row.picture, slot, 1, Qt::AlignTop );
		grid->addLayout( texts, slot, 2 );

		connect( row.upscale, &QPushButton::clicked, this, [this, slot] { static_cast<void>( Run( material, slot, QStringLiteral( "upscale" ) ) ); } );
		connect( row.create, &QPushButton::clicked, this, [this, slot] { static_cast<void>( Run( material, slot, QStringLiteral( "generate" ) ) ); } );
		connect( row.revert, &QPushButton::clicked, this, [this, slot] { static_cast<void>( Run( material, slot, QStringLiteral( "revert" ) ) ); } );
		connect( row.show, &QPushButton::clicked, this, [this, slot] { ShowMap( slot ); } );
	}
	auto * const rowsWidget = new QWidget( this );
	auto * const rowsLayout = new QVBoxLayout( rowsWidget );
	rowsLayout->setContentsMargins( 2, 2, 2, 2 );
	rowsLayout->addLayout( grid );
	rowsLayout->addStretch( 1 );
	auto * const scroll = new QScrollArea( this );
	scroll->setWidgetResizable( true );
	scroll->setHorizontalScrollBarPolicy( Qt::ScrollBarAlwaysOff );
	scroll->setFrameShape( QFrame::NoFrame );
	scroll->setWidget( rowsWidget );

	progress = new QProgressBar( this );
	progress->setObjectName( QStringLiteral( "texGenProgress" ) );
	progress->setRange( 0, 100 );
	progress->setVisible( false );
	cancelButton = new QPushButton( tr( "Cancel" ), this );
	cancelButton->setObjectName( QStringLiteral( "texGenCancel" ) );
	cancelButton->setVisible( false );
	status = new QLabel( this );
	status->setObjectName( QStringLiteral( "texGenStatus" ) );
	status->setWordWrap( true );
	status->setTextInteractionFlags( Qt::TextSelectableByMouse );
	auto * const bottom = new QHBoxLayout;
	bottom->addWidget( progress, 1 );
	bottom->addWidget( cancelButton );

	auto * const layout = new QVBoxLayout( this );
	layout->setContentsMargins( 2, 2, 2, 2 );
	layout->setSpacing( 4 );
	layout->addWidget( title );
	layout->addLayout( top );
	layout->addWidget( scroll, 1 );
	layout->addLayout( bottom );
	layout->addWidget( status );

	connect( upscaleAllButton, &QPushButton::clicked, this, [this] {
		for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
			if ( rows[slot].check->isChecked() && rows[slot].found ) {
				batch.append( { material, slot, QStringLiteral( "upscale" ) } );
			}
		}
		PumpBatch();
	} );
	connect( createAllButton, &QPushButton::clicked, this, [this] {
		// the height before the occlusion, which is made from it
		for ( const int slot : { mtr::SLOT_NORMAL, mtr::SLOT_ROUGHNESS, mtr::SLOT_METALNESS, mtr::SLOT_HEIGHT, mtr::SLOT_OCCLUSION } ) {
			if ( rows[slot].check->isChecked() && !rows[slot].found ) {
				batch.append( { material, slot, QStringLiteral( "generate" ) } );
			}
		}
		PumpBatch();
	} );
	connect( settingsButton, &QPushButton::clicked, this, &MaterialMaps::ShowSettings );
	connect( cancelButton, &QPushButton::clicked, this, &MaterialMaps::CancelAll );
	connect( editor, &MaterialEditor::materialOpened, this, &MaterialMaps::SetMaterial );
	connect( editor, &MaterialEditor::materialApplied, this, &MaterialMaps::Refresh );
	connect( &queue, &texgenui::JobQueue::jobStarted, this, [this]( int id ) {
		const auto job = jobs.constFind( id );
		if ( job != jobs.constEnd() ) {
			progress->setValue( 0 );
			SetStatus( tr( "%1: %2 %3..." ).arg( job->material, job->action, QString::fromLatin1( mtr::SLOT_NAMES[job->slot].id ) ) );
		}
	} );
	connect( &queue, &texgenui::JobQueue::jobProgress, this, [this]( int, float fraction, const QString & stage ) {
		progress->setValue( static_cast<int>( fraction * 100.0f ) );
		progress->setFormat( stage == QLatin1String( "model" ) ? tr( "loading the model" ) : QStringLiteral( "%p%" ) );
	} );
	connect( &queue, &texgenui::JobQueue::jobFinished, this, &MaterialMaps::Finished );
	// the engine ends the process itself: the thread must be gone before
	connect( client, &EngineClient::aboutToShutdown, this, [this] {
		batch.clear();
		queue.Stop();
	} );

	settings.Load();
	Configure();
	UpdateButtons();
}

void MaterialMaps::Configure() {
	QString error;
	if ( !registry.Load( texgenui::RegistryFile(), texgenui::ModelsFolder( settings ), error ) ) {
		SetStatus( error );
	}
	queue.Configure( settings.Device(), settings.keepLoaded, texgenui::RuntimeFolder() );
}

void MaterialMaps::ShowSettings() {
	texgenui::SettingsDialog dialog( this );
	if ( dialog.exec() == QDialog::Accepted ) {
		settings = dialog.Result();
		Configure();
		UpdateButtons();
		emit settingsChanged();
	}
}

int MaterialMaps::Pending() const {
	return queue.Pending() + static_cast<int>( batch.size() );
}

void MaterialMaps::SetStatus( const QString & text ) {
	status->setText( text );
}

QString MaterialMaps::ProjectFile( const QString & relative ) const {
	return QString::fromLocal8Bit( client->Engine()->ProjectFolder() ) + QLatin1Char( '/' ) + relative;
}

bool MaterialMaps::ReadDocument( const QString & name, Document & document, QString & error ) const {
	struct loaded_t {
		std::string text;
		bool implicit = false;
	} loaded;
	if ( name.isEmpty() || !client->Engine()->GetMaterial( name.toLocal8Bit().constData(), []( void * context, const editorMaterialInfo_t & info ) {
			loaded_t & target = *static_cast<loaded_t *>( context );
			target.text = info.text;
			target.implicit = info.implicit; }, &loaded ) ) {
		error = tr( "There is no material '%1'." ).arg( name );
		return false;
	}
	document.text = std::move( loaded.text );
	document.implicit = loaded.implicit;
	std::string parseError;
	if ( !mtr::ParseDecl( document.text, document.decl, parseError ) ) {
		error = tr( "%1: %2" ).arg( name, QString::fromStdString( parseError ) );
		return false;
	}
	for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
		document.maps[slot] = mtr::FindSlot( document.text, document.decl, slot );
	}
	return true;
}

bool MaterialMaps::WriteDocument( const QString & name, const std::string & text, QString & error ) {
	const QByteArray engineName = name.toLocal8Bit();
	if ( !client->Engine()->ApplyMaterialText( engineName.constData(), text.c_str() ) ) {
		error = tr( "%1: the engine did not take the new text, see the Output Log." ).arg( name );
		return false;
	}
	const bool saved = client->Engine()->SaveMaterial( engineName.constData() );
	thumbnails->Invalidate( EDITOR_PREVIEW_MATERIAL, name );
	if ( editor->Name() == name ) {
		editor->Reload();
	}
	if ( !saved ) {
		error = tr( "%1: applied, but the .mtr file was not written, see the Output Log." ).arg( name );
	}
	return saved;
}

bool MaterialMaps::Export( const QString & image, int slot, const QString & relativeFile, QString & error, editorImageInfo_t * exported ) const {
	editorImageInfo_t info = {};
	QDir().mkpath( QFileInfo( ProjectFile( relativeFile ) ).absolutePath() );
	if ( !client->Engine()->ExportImage( image.toLocal8Bit().constData(), SlotUsage( slot ), relativeFile.toLocal8Bit().constData(), info ) ) {
		error = tr( "The game's data has no picture for '%1': the material names a texture that is not there." ).arg( image );
		return false;
	}
	if ( exported != nullptr ) {
		*exported = info;
	}
	return true;
}

void MaterialMaps::SetMaterial( const QString & name ) {
	material = name;
	for ( Row & row : rows ) {
		row.shownImage = QStringLiteral( "\n" ); // no image is called that: every row is read again
	}
	Refresh();
}

void MaterialMaps::Refresh() {
	Document document;
	QString error;
	if ( material.isEmpty() || !ReadDocument( material, document, error ) ) {
		for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
			rows[slot].found = false;
			rows[slot].generated = false;
			rows[slot].shownImage = QStringLiteral( "\n" ); // the next text that parses is shown, the same image or not
			rows[slot].picture->clear();
			rows[slot].image->clear();
			rows[slot].info->clear();
		}
		if ( !material.isEmpty() ) {
			SetStatus( error );
		}
		UpdateButtons();
		return;
	}
	implicit = document.implicit;
	title->setText( implicit
			? tr( "<b>%1</b><br>an implicit material: it has no text to rewrite. Give it a declaration in a .mtr file first." ).arg( material )
			: QStringLiteral( "<b>%1</b>" ).arg( material ) );
	for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
		RefreshRow( slot, document );
	}
	UpdateButtons();
}

void MaterialMaps::RefreshRow( int slot, const Document & document ) {
	Row & row = rows[slot];
	const mtr::slot_t & found = document.maps[slot];
	const QString image = found.found ? QStringFrom( found.image ) : QString();
	if ( image == row.shownImage ) {
		return;
	}
	row.shownImage = image;
	row.found = found.found;
	row.generated = false;
	row.width = 0;
	row.height = 0;
	row.picture->clear();
	// a program reads as a broken path: "..._bmp.tga, 4)". Its files are told, the text is the tooltip.
	const bool program = found.found && image.contains( QLatin1Char( '(' ) );
	row.image->setText( !found.found ? tr( "none" ) : program ? tr( "computed from %1" ).arg( ProgramFiles( image ).join( QStringLiteral( " + " ) ) )
															  : image );
	row.image->setToolTip( program ? tr( "The material computes this map from files, as the game always did:\n%1\n\n"
										 "heightmap (file, N) makes a normal map of a height map, N is its strength;\n"
										 "addnormals (a, b) lays one normal map over another.\n"
										 "An upscale takes the computed picture and puts one file in its place." )
										 .arg( image )
								   : image );
	if ( !found.found ) {
		row.info->setText( SLOT_TITLES[slot].drawn ? QString() : tr( "not drawn by the game yet" ) );
		return;
	}

	const QString relative = CACHE_FOLDER + QStringLiteral( "/view_" ) + QString::fromLatin1( mtr::SLOT_NAMES[slot].id ) + QStringLiteral( ".tga" );
	editorImageInfo_t info = {};
	QDir().mkpath( ProjectFile( CACHE_FOLDER ) );
	if ( !client->Engine()->ExportImage( image.toLocal8Bit().constData(), SlotUsage( slot ), relative.toLocal8Bit().constData(), info ) ) {
		row.info->setText( tr( "the image cannot be read" ) );
		return;
	}
	row.width = info.width;
	row.height = info.height;
	row.compressed = info.compressed;
	const QImage picture = texgenui::LoadTga( ProjectFile( relative ) );
	if ( !picture.isNull() ) {
		const qreal ratio = devicePixelRatioF();
		QPixmap pixmap = QPixmap::fromImage( picture.scaled( QSize( PICTURE_SIZE, PICTURE_SIZE ) * ratio, Qt::KeepAspectRatio, Qt::SmoothTransformation ) );
		pixmap.setDevicePixelRatio( ratio );
		row.picture->setPixmap( pixmap );
	}

	QStringList parts;
	parts.append( QStringLiteral( "%1 x %2" ).arg( info.width ).arg( info.height ) );
	const Sidecar sidecar = IsPlainImage( image ) ? ReadSidecar( ProjectFile( WithoutExtension( image ) + QStringLiteral( ".texgen.json" ) ) ) : Sidecar();
	row.generated = sidecar.valid;
	if ( sidecar.valid ) {
		const texgenui::ModelInfo * const model = registry.Find( sidecar.model );
		const QString by = ( model != nullptr ) ? model->title : sidecar.model.isEmpty() ? tr( "no model" )
																						 : sidecar.model;
		parts.append( sidecar.action == QLatin1String( "upscale" ) ? tr( "upscaled x%1 (%2)" ).arg( sidecar.scale ).arg( by ) : tr( "created (%1)" ).arg( by ) );
	} else {
		parts.append( info.compressed ? tr( "retail (compressed)" ) : tr( "a file" ) );
	}
	if ( !SLOT_TITLES[slot].drawn ) {
		parts.append( tr( "not drawn by the game yet" ) );
	}
	row.info->setText( parts.join( QStringLiteral( ", " ) ) );
}

void MaterialMaps::UpdateButtons() {
	const bool open = !material.isEmpty() && !implicit;
	const bool busy = Pending() > 0;
	for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
		Row & row = rows[slot];
		row.upscale->setEnabled( open && row.found );
		// no model takes the light out of a diffuse map or makes a specular one
		const bool creatable = slot != mtr::SLOT_DIFFUSE && slot != mtr::SLOT_SPECULAR;
		row.create->setEnabled( open && creatable );
		row.create->setToolTip( creatable ? tr( "Makes this map from the material's other maps" ) : tr( "No installed model makes this map" ) );
		row.revert->setEnabled( open && row.found && row.generated );
		row.show->setEnabled( row.found );
	}
	upscaleAllButton->setEnabled( open );
	createAllButton->setEnabled( open );
	progress->setVisible( busy );
	cancelButton->setVisible( busy );
}

bool MaterialMaps::Run( const QString & name, int slot, const QString & action ) {
	if ( slot < 0 || slot >= mtr::SLOT_COUNT ) {
		SetStatus( tr( "There is no such map." ) );
		return false;
	}
	QString error;
	const bool ok = ( action == QLatin1String( "revert" ) ) ? Revert( name, slot, error ) : Start( name, slot, action, error );
	if ( !ok ) {
		lastResult = QStringLiteral( "failed: " ) + error;
		SetStatus( error );
	}
	UpdateButtons();
	return ok;
}

void MaterialMaps::RunBatch( const QStringList & materials, bool upscale, bool create ) {
	for ( const QString & name : materials ) {
		Document document;
		QString error;
		if ( !ReadDocument( name, document, error ) || document.implicit ) {
			continue;
		}
		for ( int slot = 0; slot < mtr::SLOT_COUNT; slot++ ) {
			if ( upscale && document.maps[slot].found ) {
				batch.append( { name, slot, QStringLiteral( "upscale" ) } );
			}
		}
		for ( const int slot : { mtr::SLOT_ROUGHNESS, mtr::SLOT_METALNESS, mtr::SLOT_HEIGHT, mtr::SLOT_OCCLUSION } ) {
			if ( create && !document.maps[slot].found ) {
				batch.append( { name, slot, QStringLiteral( "generate" ) } );
			}
		}
	}
	SetStatus( tr( "%n jobs queued.", nullptr, static_cast<int>( batch.size() ) ) );
	PumpBatch();
}

void MaterialMaps::PumpBatch() {
	while ( !batch.isEmpty() && queue.Pending() < BATCH_AHEAD ) {
		// an occlusion waits for its material's height: started before the line is there, it makes a height of its own
		const BatchItem & next = batch.first();
		const bool heightRuns = next.slot == mtr::SLOT_OCCLUSION && std::ranges::any_of( jobs, [&next]( const Job & job ) {
			return job.slot == mtr::SLOT_HEIGHT && job.material == next.material && !job.outputImage.isEmpty();
		} );
		if ( heightRuns ) {
			break;
		}
		const BatchItem item = batch.takeFirst();
		QString error;
		if ( !Start( item.material, item.slot, item.action, error ) ) {
			// one map that cannot be made does not stop the rest
			client->Execute( QStringLiteral( "echo \"texgen: %1\"" ).arg( error.replace( QLatin1Char( '"' ), QLatin1Char( '\'' ) ) ) );
			lastResult = QStringLiteral( "failed: " ) + error;
			SetStatus( error );
		}
	}
	UpdateButtons();
}

void MaterialMaps::CancelAll() {
	batch.clear();
	queue.CancelAll();
	UpdateButtons();
}

MaterialMaps::Bulk MaterialMaps::RunBulk( const QString & name, int slot, const QString & action, QString & message ) {
	Bulk outcome = Bulk::FAILED;
	if ( slot < 0 || slot >= mtr::SLOT_COUNT ) {
		message = tr( "There is no such map." );
	} else if ( action == QLatin1String( "revert" ) ) {
		if ( Revert( name, slot, message ) ) {
			outcome = Bulk::DONE;
			message = tr( "reverted" );
		}
	} else if ( Start( name, slot, action, message, &outcome ) && outcome == Bulk::FAILED ) {
		outcome = Bulk::QUEUED;
	}
	UpdateButtons();
	return outcome;
}

bool MaterialMaps::IsUpscaled( const QString & image ) const {
	if ( !IsPlainImage( image ) ) {
		return false;
	}
	const Sidecar sidecar = ReadSidecar( ProjectFile( WithoutExtension( image ) + QStringLiteral( ".texgen.json" ) ) );
	return sidecar.valid && sidecar.action == QLatin1String( "upscale" );
}

bool MaterialMaps::ImageExists( const QString & image, int slot ) const {
	return client->Engine()->ImageExists( image.toLocal8Bit().constData(), SlotUsage( slot ) );
}

bool MaterialMaps::IsCreated( const QString & image ) const {
	if ( !IsPlainImage( image ) ) {
		return false;
	}
	const Sidecar sidecar = ReadSidecar( ProjectFile( WithoutExtension( image ) + QStringLiteral( ".texgen.json" ) ) );
	return sidecar.valid && sidecar.action == QLatin1String( "generate" );
}

bool MaterialMaps::Start( const QString & name, int slot, const QString & action, QString & error, Bulk * bulk ) {
	if ( action != QLatin1String( "upscale" ) && action != QLatin1String( "generate" ) ) {
		error = tr( "'%1' is no action: upscale, generate or revert." ).arg( action );
		return false;
	}
	// what was typed and not applied would be lost when the line is rewritten
	if ( editor->Name() == name ) {
		editor->ApplyEdits();
	}
	Document document;
	if ( !ReadDocument( name, document, error ) ) {
		return false;
	}
	if ( document.implicit ) {
		error = tr( "%1 is an implicit material: it has no text to rewrite." ).arg( name );
		return false;
	}
	const auto slotImage = [&]( int which ) {
		return document.maps[which].found ? QStringFrom( document.maps[which].image ) : QString();
	};
	const QString slotId = QString::fromLatin1( mtr::SLOT_NAMES[slot].id );
	const QString safeMaterial = SafeName( name );
	const int number = ++tempCounter;
	const auto tempName = [&]( const char * role ) {
		return CACHE_FOLDER + QStringLiteral( "/job%1_%2.tga" ).arg( number ).arg( QLatin1String( role ) );
	};
	// a model of a task as a job's own description, with the user's tile
	const auto taskModel = [&]( texgenui::Task task, texgen::ModelDesc & desc, QString & id ) {
		id = settings.ModelFor( task, registry );
		const texgenui::ModelInfo * const model = registry.Find( id );
		if ( model == nullptr || !model->installed ) {
			error = tr( "The model for '%1' (%2) is not installed: see Texture AI... for the models and their folder." )
						.arg( texgenui::TaskTitle( task ), id.isEmpty() ? tr( "none chosen" ) : id );
			return false;
		}
		desc = model->desc;
		if ( settings.tile > 0 && !desc.fixedTile ) {
			desc.tile = qMax( settings.tile / qMax( desc.multiple, 1 ) * qMax( desc.multiple, 1 ), desc.multiple );
		}
		return true;
	};

	Job pending;
	pending.material = name;
	pending.slot = slot;
	pending.action = action;
	pending.bulk = bulk != nullptr;
	// a start that fails leaves no exported input in the cache
	auto dropInputs = qScopeGuard( [&pending] {
		for ( const QString & file : std::as_const( pending.tempFiles ) ) {
			QFile::remove( file );
		}
	} );
	texgen::Job job;
	job.kind = SlotKind( slot );
	job.maxSize = settings.maxSize;
	// a texture that is clamped has two ends that do not meet
	job.repeats = mtr::FindLine( document.decl.body, "clamp" ) == nullptr && mtr::FindLine( document.decl.body, "zeroclamp" ) == nullptr
		&& mtr::FindLine( document.decl.body, "alphazeroclamp" ) == nullptr;
	// the input of a job that makes a map from another slot's image
	const auto inputFrom = [&]( int from, const char * role, std::string & file ) {
		if ( !document.maps[from].found ) {
			error = tr( "%1: the %2 map needs the material's %3 map, which it does not have." )
						.arg( name, slotId, QString::fromLatin1( mtr::SLOT_NAMES[from].id ) );
			return false;
		}
		const QString relative = tempName( role );
		if ( !Export( slotImage( from ), from, relative, error ) ) {
			return false;
		}
		pending.tempFiles.append( ProjectFile( relative ) );
		file = QDir::toNativeSeparators( ProjectFile( relative ) ).toStdString();
		return true;
	};

	if ( action == QLatin1String( "upscale" ) ) {
		if ( !document.maps[slot].found ) {
			error = tr( "%1 has no %2 map to upscale." ).arg( name, slotId );
			return false;
		}
		QString source = slotImage( slot );
		// an upscaled map is made again from what it was made from, not from itself;
		// the line before (source) is another upscale after a change of the scale
		if ( IsPlainImage( source ) ) {
			const Sidecar sidecar = ReadSidecar( ProjectFile( WithoutExtension( source ) + QStringLiteral( ".texgen.json" ) ) );
			if ( sidecar.valid && sidecar.action == QLatin1String( "upscale" ) && !sidecar.madeFrom.isEmpty() ) {
				source = sidecar.madeFrom;
			}
		}
		if ( !taskModel( slot == mtr::SLOT_NORMAL ? texgenui::Task::UPSCALE_NORMAL : texgenui::Task::UPSCALE_COLOR, job.model, pending.model ) ) {
			return false;
		}
		pending.sourceImage = source;
		pending.outputImage = ( IsPlainImage( source ) ? WithoutExtension( source ) : safeMaterial + QLatin1Char( '_' ) + slotId )
			+ QStringLiteral( "_up%1" ).arg( settings.scale );
		if ( bulk != nullptr ) {
			if ( std::ranges::any_of( jobs, [&pending]( const Job & other ) { return other.outputImage == pending.outputImage; } ) ) {
				*bulk = Bulk::LATER;
				return false;
			}
			// materials share images: the second one names the result the first one made
			const Sidecar made = ReadSidecar( ProjectFile( pending.outputImage + QStringLiteral( ".texgen.json" ) ) );
			if ( made.valid && made.action == action && made.model == pending.model && made.madeFrom == source
				&& QFileInfo::exists( ProjectFile( pending.outputImage + QStringLiteral( ".tga" ) ) ) ) {
				if ( slotImage( slot ) == pending.outputImage ) {
					*bulk = Bulk::SKIPPED;
					error = tr( "upscaled already" );
					return false;
				}
				const std::string text = mtr::WithSlotImage( document.text, document.decl, slot, pending.outputImage.toLatin1().toStdString() );
				if ( !WriteDocument( name, text, error ) ) {
					return false;
				}
				*bulk = Bulk::DONE;
				error = tr( "%1, made for another material" ).arg( pending.outputImage );
				if ( name == material ) {
					Refresh();
				}
				return true;
			}
		}
		const QString relative = tempName( "in" );
		editorImageInfo_t exported = {};
		if ( !Export( source, slot, relative, error, &exported ) ) {
			return false;
		}
		pending.tempFiles.append( ProjectFile( relative ) );
		pending.inputWidth = exported.width;
		if ( bulk != nullptr && qMax( exported.width, exported.height ) >= settings.maxSize ) {
			*bulk = Bulk::SKIPPED;
			error = tr( "%1 x %2 is the largest result already" ).arg( exported.width ).arg( exported.height );
			return false;
		}
		job.input = QDir::toNativeSeparators( ProjectFile( relative ) ).toStdString();
		job.scale = settings.scale;
	} else {
		// an occlusion waits for its material's height: started before the line is there, it makes a height of its own
		if ( bulk != nullptr && slot == mtr::SLOT_OCCLUSION && std::ranges::any_of( jobs, [&name]( const Job & other ) {
				 return other.slot == mtr::SLOT_HEIGHT && other.material == name && !other.outputImage.isEmpty();
			 } ) ) {
			*bulk = Bulk::LATER;
			return false;
		}
		job.scale = 1;
		pending.outputImage = safeMaterial + QLatin1String( mtr::SLOT_NAMES[slot].suffix );
		pending.sourceImage = slotImage( slot );
		switch ( slot ) {
			case mtr::SLOT_NORMAL: {
				if ( settings.ModelFor( texgenui::Task::NORMAL, registry ) == texgenui::CLASSIC_MODEL ) {
					if ( !document.maps[mtr::SLOT_HEIGHT].found ) {
						error = tr( "%1: without a model a normal map is made from the height map, which the material does not have. Choose a model for '%2' in Texture AI..." )
									.arg( name, texgenui::TaskTitle( texgenui::Task::NORMAL ) );
						return false;
					}
					job.operation = texgen::Operation::NORMAL_FROM_HEIGHT;
					if ( !inputFrom( mtr::SLOT_HEIGHT, "in", job.input ) ) {
						return false;
					}
					break;
				}
				if ( !taskModel( texgenui::Task::NORMAL, job.model, pending.model ) || !inputFrom( mtr::SLOT_DIFFUSE, "in", job.input ) ) {
					return false;
				}
				// over the material's own normal map, as it was before any map was created
				QString base = slotImage( mtr::SLOT_NORMAL );
				if ( IsPlainImage( base ) ) {
					const Sidecar sidecar = ReadSidecar( ProjectFile( WithoutExtension( base ) + QStringLiteral( ".texgen.json" ) ) );
					if ( sidecar.valid && sidecar.action == QLatin1String( "generate" ) ) {
						base = sidecar.hadLine ? sidecar.source : QString();
						pending.sourceImage = base;
					}
				}
				if ( settings.normalAsDetail && !base.isEmpty() ) {
					const QString relative = tempName( "base" );
					if ( !Export( base, mtr::SLOT_NORMAL, relative, error ) ) {
						return false;
					}
					pending.tempFiles.append( ProjectFile( relative ) );
					job.base = QDir::toNativeSeparators( ProjectFile( relative ) ).toStdString();
				}
				break;
			}
			case mtr::SLOT_ROUGHNESS:
				if ( settings.ModelFor( texgenui::Task::ROUGHNESS, registry ) == texgenui::CLASSIC_MODEL ) {
					job.operation = texgen::Operation::ROUGHNESS_FROM_SPECULAR;
					if ( !inputFrom( mtr::SLOT_SPECULAR, "in", job.input ) ) {
						return false;
					}
				} else if ( !taskModel( texgenui::Task::ROUGHNESS, job.model, pending.model ) || !inputFrom( mtr::SLOT_DIFFUSE, "in", job.input ) ) {
					return false;
				}
				break;
			case mtr::SLOT_METALNESS:
				job.operation = texgen::Operation::METALNESS_FROM_SPECULAR;
				if ( !inputFrom( mtr::SLOT_DIFFUSE, "in", job.input ) || !inputFrom( mtr::SLOT_SPECULAR, "second", job.second ) ) {
					return false;
				}
				break;
			case mtr::SLOT_HEIGHT:
			case mtr::SLOT_OCCLUSION: {
				// the occlusion is made of a height: the material's, or one made for it alone
				const bool forOcclusion = slot == mtr::SLOT_OCCLUSION;
				if ( forOcclusion && document.maps[mtr::SLOT_HEIGHT].found ) {
					job.operation = texgen::Operation::OCCLUSION_FROM_HEIGHT;
					if ( !inputFrom( mtr::SLOT_HEIGHT, "in", job.input ) ) {
						return false;
					}
					break;
				}
				texgen::Job height = job;
				height.kind = texgen::MapKind::MASK;
				QString heightModel;
				if ( settings.ModelFor( texgenui::Task::HEIGHT, registry ) == texgenui::CLASSIC_MODEL ) {
					height.operation = texgen::Operation::HEIGHT_FROM_NORMAL;
					if ( !inputFrom( mtr::SLOT_NORMAL, "in", height.input ) ) {
						return false;
					}
				} else if ( !taskModel( texgenui::Task::HEIGHT, height.model, heightModel ) || !inputFrom( mtr::SLOT_DIFFUSE, "in", height.input ) ) {
					return false;
				}
				if ( !forOcclusion ) {
					job = height;
					pending.model = heightModel;
					break;
				}
				// two jobs: the height into a file of the cache, the occlusion from that file
				Job first = pending;
				first.outputImage.clear();
				first.outputFile = ProjectFile( tempName( "height" ) );
				first.tempFiles = pending.tempFiles;
				pending.tempFiles = { first.outputFile };
				height.output = QDir::toNativeSeparators( first.outputFile ).toStdString();
				jobs.insert( queue.Add( height ), first );
				job.operation = texgen::Operation::OCCLUSION_FROM_HEIGHT;
				job.model = texgen::ModelDesc();
				job.input = height.output;
				break;
			}
			default:
				error = tr( "No installed model makes a %1 map." ).arg( slotId );
				return false;
		}
	}

	pending.outputFile = ProjectFile( pending.outputImage + QStringLiteral( ".tga" ) );
	QDir().mkpath( QFileInfo( pending.outputFile ).absolutePath() );
	job.output = QDir::toNativeSeparators( pending.outputFile ).toStdString();
	jobs.insert( queue.Add( job ), pending );
	dropInputs.dismiss();
	SetStatus( tr( "%1: %2 %3 queued." ).arg( name, action, slotId ) );
	return true;
}

bool MaterialMaps::Revert( const QString & name, int slot, QString & error ) {
	if ( editor->Name() == name ) {
		editor->ApplyEdits();
	}
	Document document;
	if ( !ReadDocument( name, document, error ) ) {
		return false;
	}
	const QString image = document.maps[slot].found ? QStringFrom( document.maps[slot].image ) : QString();
	const Sidecar sidecar = IsPlainImage( image ) ? ReadSidecar( ProjectFile( WithoutExtension( image ) + QStringLiteral( ".texgen.json" ) ) ) : Sidecar();
	if ( !sidecar.valid ) {
		error = tr( "%1: the %2 map was not made by the generator, there is nothing to go back to." ).arg( name, QString::fromLatin1( mtr::SLOT_NAMES[slot].id ) );
		return false;
	}
	const std::string text = sidecar.hadLine
		? mtr::WithSlotImage( document.text, document.decl, slot, sidecar.source.toLatin1().toStdString() )
		: mtr::WithoutSlotLine( document.text, document.decl, slot );
	if ( !WriteDocument( name, text, error ) ) {
		return false;
	}
	lastResult = QStringLiteral( "reverted %1 %2" ).arg( name, QString::fromLatin1( mtr::SLOT_NAMES[slot].id ) );
	SetStatus( tr( "%1: the %2 map is %3 again." ).arg( name, QString::fromLatin1( mtr::SLOT_NAMES[slot].id ), sidecar.hadLine ? sidecar.source : tr( "none" ) ) );
	if ( name == material ) {
		Refresh();
	}
	return true;
}

void MaterialMaps::Finished( int id, bool ok, const QString & error, const texgen::JobResult & result ) {
	const auto found = jobs.find( id );
	if ( found == jobs.end() ) {
		return;
	}
	// the engine takes a new text between two frames only; this can arrive inside one, from its pumping
	if ( ok && !found->outputImage.isEmpty() && client->InPump() ) {
		QTimer::singleShot( RETRY_MSEC, this, [this, id, result] { Finished( id, true, QString(), result ); } );
		return;
	}
	const Job job = jobs.take( id );
	for ( const QString & file : job.tempFiles ) {
		QFile::remove( file );
	}
	const QString slotId = QString::fromLatin1( mtr::SLOT_NAMES[job.slot].id );
	bool done = ok;
	QString message = error;
	if ( !ok ) {
		lastResult = QStringLiteral( "failed: " ) + error;
		SetStatus( tr( "%1: %2 %3 did not finish: %4" ).arg( job.material, job.action, slotId, error ) );
	} else if ( !job.outputImage.isEmpty() ) {
		done = Complete( job, result, message );
	}
	if ( !job.outputImage.isEmpty() ) {
		emit mapFinished( job.material, job.slot, job.action, done, message, job.bulk );
	}
	PumpBatch();
}

bool MaterialMaps::Complete( const Job & job, const texgen::JobResult & result, QString & message ) {
	const QString slotId = QString::fromLatin1( mtr::SLOT_NAMES[job.slot].id );
	// what was typed while the job ran would be lost when the editor reads the new text
	if ( editor->Name() == job.material ) {
		editor->ApplyEdits();
	}
	Document document;
	QString error;
	if ( !ReadDocument( job.material, document, error ) ) {
		SetStatus( error );
		message = error;
		return false;
	}
	const mtr::slot_t & slot = document.maps[job.slot];
	const QString current = slot.found ? QStringFrom( slot.image ) : QString();
	const QString sidecarFile = ProjectFile( job.outputImage + QStringLiteral( ".texgen.json" ) );
	// a map made a second time keeps what the first run remembers of the line before
	const Sidecar before = ReadSidecar( sidecarFile );
	const bool again = before.valid && current == job.outputImage;
	QJsonObject object;
	object.insert( QLatin1String( "material" ), job.material );
	object.insert( QLatin1String( "slot" ), slotId );
	object.insert( QLatin1String( "action" ), job.action );
	object.insert( QLatin1String( "model" ), job.model );
	object.insert( QLatin1String( "source" ), again ? before.source : current );
	object.insert( QLatin1String( "hadLine" ), again ? before.hadLine : slot.found );
	object.insert( QLatin1String( "madeFrom" ), job.sourceImage );
	// what came of it: the largest result may have cut the scale
	object.insert( QLatin1String( "scale" ), ( job.inputWidth > 0 ) ? qMax( 1, result.width / job.inputWidth ) : 1 );
	object.insert( QLatin1String( "width" ), result.width );
	object.insert( QLatin1String( "height" ), result.height );
	object.insert( QLatin1String( "seconds" ), result.seconds );
	object.insert( QLatin1String( "device" ), QString::fromStdString( result.device ) );
	QFile sidecar( sidecarFile );
	if ( sidecar.open( QIODevice::WriteOnly | QIODevice::Truncate ) ) {
		sidecar.write( QJsonDocument( object ).toJson() );
		sidecar.close();
	}

	// the same name as before: the engine holds the old picture
	client->Engine()->ReloadImage( job.outputImage.toLocal8Bit().constData() );
	const std::string text = mtr::WithSlotImage( document.text, document.decl, job.slot, job.outputImage.toLatin1().toStdString() );
	const bool written = ( text == document.text ) ? true : WriteDocument( job.material, text, error );
	if ( text == document.text ) {
		thumbnails->Invalidate( EDITOR_PREVIEW_MATERIAL, job.material );
	}
	lastResult = written ? QStringLiteral( "done %1 %2 %3 %4x%5" ).arg( job.material, job.action, slotId ).arg( result.width ).arg( result.height )
						 : QStringLiteral( "failed: " ) + error;
	SetStatus( written
			? tr( "%1: %2 is %3, %4 x %5, in %6 s%7." ).arg( job.material, slotId, job.outputImage ).arg( result.width ).arg( result.height ).arg( result.seconds, 0, 'f', 1 ).arg( result.device.empty() ? QString() : tr( " on %1" ).arg( QString::fromStdString( result.device ) ) )
			: error );
	message = written ? tr( "%1, %2 x %3, %4 s" ).arg( job.outputImage ).arg( result.width ).arg( result.height ).arg( result.seconds, 0, 'f', 1 ) : error;
	if ( job.material == material ) {
		rows[job.slot].shownImage = QStringLiteral( "\n" );
		Refresh();
	}
	return written;
}

void MaterialMaps::ShowMap( int slot ) {
	const Row & row = rows[slot];
	if ( !row.found ) {
		return;
	}
	const QString slotId = QString::fromLatin1( mtr::SLOT_NAMES[slot].id );
	const QString image = row.shownImage;
	QString error;
	const QString afterFile = CACHE_FOLDER + QStringLiteral( "/show_after.tga" );
	if ( !Export( image, slot, afterFile, error ) ) {
		SetStatus( error );
		return;
	}
	const QImage after = texgenui::LoadTga( ProjectFile( afterFile ) );
	QImage before;
	QString beforeText;
	const Sidecar sidecar = IsPlainImage( image ) ? ReadSidecar( ProjectFile( WithoutExtension( image ) + QStringLiteral( ".texgen.json" ) ) ) : Sidecar();
	if ( sidecar.valid && sidecar.hadLine && !sidecar.source.isEmpty() ) {
		const QString beforeFile = CACHE_FOLDER + QStringLiteral( "/show_before.tga" );
		if ( Export( sidecar.source, slot, beforeFile, error ) ) {
			before = texgenui::LoadTga( ProjectFile( beforeFile ) );
			beforeText = QStringLiteral( "%1, %2 x %3" ).arg( sidecar.source ).arg( before.width() ).arg( before.height() );
		}
	}
	if ( compare == nullptr ) {
		compare = new texgenui::CompareDialog( window() );
	}
	const QString afterText = QStringLiteral( "%1, %2 x %3" ).arg( image ).arg( after.width() ).arg( after.height() );
	const QString windowTitle = tr( "%1: %2" ).arg( material, tr( SLOT_TITLES[slot].title ) );
	if ( before.isNull() ) {
		compare->Show( windowTitle, after, QImage(), afterText, QString() );
	} else {
		compare->Show( windowTitle, before, after, beforeText, afterText );
	}
}
