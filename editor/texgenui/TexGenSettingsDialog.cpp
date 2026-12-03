// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "TexGenSettingsDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace texgenui {

namespace {

constexpr int TASK_COUNT = static_cast<int>( Task::COUNT );

void Select( QComboBox * combo, const QVariant & data ) {
	const int index = combo->findData( data );
	combo->setCurrentIndex( index < 0 ? 0 : index );
}

} // namespace

SettingsDialog::SettingsDialog( QWidget * parent ) : QDialog( parent ) {
	setObjectName( QStringLiteral( "texGenSettings" ) );
	setWindowTitle( tr( "Texture AI Settings" ) );
	settings.Load();

	deviceCombo = new QComboBox( this );
	deviceCombo->setObjectName( QStringLiteral( "texGenDevice" ) );
	deviceCombo->addItem( tr( "Automatic: the graphics adapter with the most memory, the CPU when it cannot run a model" ), QStringLiteral( "auto" ) );
	for ( const texgen::AdapterInfo & adapter : texgen::ListAdapters() ) {
		if ( adapter.software ) {
			continue;
		}
		deviceCombo->addItem( tr( "GPU %1: %2 (%3 GB)" ).arg( adapter.index ).arg( QString::fromStdString( adapter.name ) ).arg( static_cast<double>( adapter.memory ) / ( 1024.0 * 1024.0 * 1024.0 ), 0, 'f', 1 ), QStringLiteral( "gpu%1" ).arg( adapter.index ) );
	}
	deviceCombo->addItem( tr( "CPU: slow, the same result on every machine" ), QStringLiteral( "cpu" ) );

	profileCombo = new QComboBox( this );
	profileCombo->setObjectName( QStringLiteral( "texGenProfile" ) );

	auto * const form = new QFormLayout;
	form->addRow( tr( "Device" ), deviceCombo );
	form->addRow( tr( "Profile" ), profileCombo );
	for ( int task = 0; task < TASK_COUNT; task++ ) {
		taskCombos[task] = new QComboBox( this );
		taskCombos[task]->setObjectName( QStringLiteral( "texGenModel_" ) + QLatin1String( TaskId( static_cast<Task>( task ) ) ) );
		form->addRow( TaskTitle( static_cast<Task>( task ) ), taskCombos[task] );
	}

	scaleCombo = new QComboBox( this );
	scaleCombo->setObjectName( QStringLiteral( "texGenScale" ) );
	scaleCombo->addItem( tr( "x2" ), 2 );
	scaleCombo->addItem( tr( "x4" ), 4 );
	maxSizeCombo = new QComboBox( this );
	maxSizeCombo->setObjectName( QStringLiteral( "texGenMaxSize" ) );
	for ( const int size : { 1024, 2048, 4096, 8192 } ) {
		maxSizeCombo->addItem( QString::number( size ), size );
	}
	tileCombo = new QComboBox( this );
	tileCombo->setObjectName( QStringLiteral( "texGenTile" ) );
	tileCombo->addItem( tr( "The model's own" ), 0 );
	for ( const int size : { 128, 192, 256, 384, 512 } ) {
		tileCombo->addItem( QString::number( size ), size );
	}
	tileCombo->setToolTip( tr( "The side of the piece a model sees at once. Smaller needs less video memory and takes longer." ) );
	keepLoadedCheck = new QCheckBox( tr( "Keep the models in memory between jobs, as many as the video memory holds (freed after a minute without a job)" ), this );
	detailCheck = new QCheckBox( tr( "A created normal map is laid over the material's own as detail" ), this );
	detailCheck->setObjectName( QStringLiteral( "texGenDetail" ) );
	form->addRow( tr( "Upscale by" ), scaleCombo );
	form->addRow( tr( "Largest result" ), maxSizeCombo );
	form->addRow( tr( "Tile" ), tileCombo );
	form->addRow( QString(), keepLoadedCheck );
	form->addRow( QString(), detailCheck );

	folderEdit = new QLineEdit( this );
	folderEdit->setObjectName( QStringLiteral( "texGenFolder" ) );
	folderEdit->setPlaceholderText( tr( "the default folder" ) );
	auto * const browseButton = new QPushButton( tr( "Browse..." ), this );
	auto * const openButton = new QPushButton( tr( "Open Folder" ), this );
	auto * const folderRow = new QHBoxLayout;
	folderRow->addWidget( folderEdit, 1 );
	folderRow->addWidget( browseButton );
	folderRow->addWidget( openButton );

	modelList = new QTreeWidget( this );
	modelList->setObjectName( QStringLiteral( "texGenModels" ) );
	modelList->setHeaderLabels( { tr( "Model" ), tr( "Task" ), tr( "Kind" ), tr( "Licence" ), tr( "State" ) } );
	modelList->setRootIsDecorated( false );
	modelList->setAlternatingRowColors( true );
	modelList->header()->setSectionResizeMode( 0, QHeaderView::ResizeToContents );
	modelList->setMinimumHeight( 180 );

	runtimeLabel = new QLabel( this );
	runtimeLabel->setObjectName( QStringLiteral( "texGenRuntime" ) );
	runtimeLabel->setWordWrap( true );
	runtimeLabel->setTextInteractionFlags( Qt::TextSelectableByMouse );

	auto * const modelsBox = new QGroupBox( tr( "Models" ), this );
	auto * const modelsLayout = new QVBoxLayout( modelsBox );
	modelsLayout->addLayout( folderRow );
	modelsLayout->addWidget( modelList, 1 );
	modelsLayout->addWidget( runtimeLabel );

	auto * const buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this );
	auto * const layout = new QVBoxLayout( this );
	layout->addLayout( form );
	layout->addWidget( modelsBox, 1 );
	layout->addWidget( buttons );
	resize( 760, 720 );

	connect( buttons, &QDialogButtonBox::accepted, this, [this] {
		Store();
		settings.Save();
		accept();
	} );
	connect( buttons, &QDialogButtonBox::rejected, this, &QDialog::reject );
	connect( profileCombo, &QComboBox::currentIndexChanged, this, [this] {
		Store();
		FillTaskCombos();
	} );
	connect( folderEdit, &QLineEdit::editingFinished, this, [this] {
		Store();
		Fill();
	} );
	connect( browseButton, &QPushButton::clicked, this, [this] {
		const QString folder = QFileDialog::getExistingDirectory( this, tr( "The folder with the models (.onnx)" ), ModelsFolder( settings ) );
		if ( !folder.isEmpty() ) {
			folderEdit->setText( QDir::toNativeSeparators( folder ) );
			Store();
			Fill();
		}
	} );
	connect( openButton, &QPushButton::clicked, this, [this] {
		const QString folder = ModelsFolder( settings );
		if ( !folder.isEmpty() ) {
			QDesktopServices::openUrl( QUrl::fromLocalFile( folder ) );
		}
	} );
	Fill();
}

void SettingsDialog::Fill() {
	QString error;
	const QString folder = ModelsFolder( settings );
	const bool loaded = registry.Load( RegistryFile(), folder, error );

	Select( deviceCombo, settings.device == DeviceChoice::CPU ? QStringLiteral( "cpu" ) : settings.device == DeviceChoice::GPU ? QStringLiteral( "gpu%1" ).arg( settings.adapter )
																															   : QStringLiteral( "auto" ) );
	{
		const QSignalBlocker blocker( profileCombo );
		profileCombo->clear();
		for ( const QString & profile : registry.Profiles() ) {
			profileCombo->addItem( profile, profile );
		}
		Select( profileCombo, settings.profile );
	}
	Select( scaleCombo, settings.scale );
	Select( maxSizeCombo, settings.maxSize );
	Select( tileCombo, settings.tile );
	keepLoadedCheck->setChecked( settings.keepLoaded );
	detailCheck->setChecked( settings.normalAsDetail );
	folderEdit->setText( QDir::toNativeSeparators( settings.modelsFolder ) );
	FillTaskCombos();
	FillModels();

	const bool runtime = QFileInfo::exists( QDir( RuntimeFolder() ).filePath( QStringLiteral( "onnxruntime.dll" ) ) );
	QStringList lines;
	if ( !loaded ) {
		lines.append( error );
	}
	lines.append( folder.isEmpty() ? tr( "No models folder: run tools\\texgen\\install-texgen.ps1 -Models fast, or choose a folder." )
								   : tr( "Models folder: %1" ).arg( QDir::toNativeSeparators( folder ) ) );
	lines.append( runtime ? tr( "ONNX Runtime and DirectML: %1" ).arg( QDir::toNativeSeparators( RuntimeFolder() ) )
						  : tr( "ONNX Runtime is not installed: only the maps that need no model can be made. Run tools\\texgen\\install-texgen.ps1 and build again." ) );
	runtimeLabel->setText( lines.join( QLatin1Char( '\n' ) ) );
}

void SettingsDialog::FillTaskCombos() {
	for ( int index = 0; index < TASK_COUNT; index++ ) {
		const Task task = static_cast<Task>( index );
		QComboBox * const combo = taskCombos[index];
		const QSignalBlocker blocker( combo );
		combo->clear();
		const QString profileId = registry.ProfileModel( settings.profile, task );
		const ModelInfo * const profileModel = registry.Find( profileId );
		combo->addItem( tr( "Profile: %1" ).arg( profileModel != nullptr ? profileModel->title : profileId == CLASSIC_MODEL ? tr( "no model" )
																															: tr( "none" ) ),
			QString() );
		for ( const ModelInfo & model : registry.Models() ) {
			if ( model.tasks.contains( task ) ) {
				combo->addItem( model.installed ? model.title : tr( "%1 (not installed)" ).arg( model.title ), model.id );
			}
		}
		if ( task == Task::NORMAL ) {
			combo->addItem( tr( "From the height map (no model)" ), CLASSIC_MODEL );
		} else if ( task == Task::ROUGHNESS ) {
			combo->addItem( tr( "From the specular map (no model)" ), CLASSIC_MODEL );
		} else if ( task == Task::HEIGHT ) {
			combo->addItem( tr( "From the normal map (no model)" ), CLASSIC_MODEL );
		}
		Select( combo, settings.models[index] );
	}
}

void SettingsDialog::FillModels() {
	modelList->clear();
	for ( const ModelInfo & model : registry.Models() ) {
		QStringList tasks;
		for ( const Task task : model.tasks ) {
			tasks.append( QLatin1String( TaskId( task ) ) );
		}
		auto * const item = new QTreeWidgetItem( modelList );
		item->setText( 0, model.title );
		item->setText( 1, tasks.join( QStringLiteral( ", " ) ) );
		item->setText( 2, QStringLiteral( "%1, x%2" ).arg( model.architecture ).arg( model.desc.scale ) );
		item->setText( 3, model.licence );
		item->setText( 4, model.installed ? tr( "installed" ) : tr( "not installed" ) );
		const QString tip = QStringLiteral( "%1\n%2\n%3" ).arg( model.note, model.page, model.fileName );
		for ( int column = 0; column < 5; column++ ) {
			item->setToolTip( column, tip );
		}
	}
}

void SettingsDialog::Store() {
	const QString device = deviceCombo->currentData().toString();
	settings.device = ( device == QLatin1String( "cpu" ) ) ? DeviceChoice::CPU : device.startsWith( QLatin1String( "gpu" ) ) ? DeviceChoice::GPU
																															 : DeviceChoice::AUTO;
	settings.adapter = ( settings.device == DeviceChoice::GPU ) ? device.mid( 3 ).toInt() : 0;
	if ( profileCombo->count() > 0 ) {
		settings.profile = profileCombo->currentData().toString();
	}
	for ( int task = 0; task < TASK_COUNT; task++ ) {
		if ( taskCombos[task]->count() > 0 ) {
			settings.models[task] = taskCombos[task]->currentData().toString();
		}
	}
	settings.scale = scaleCombo->currentData().toInt();
	settings.maxSize = maxSizeCombo->currentData().toInt();
	settings.tile = tileCombo->currentData().toInt();
	settings.keepLoaded = keepLoadedCheck->isChecked();
	settings.normalAsDetail = detailCheck->isChecked();
	settings.modelsFolder = QDir::fromNativeSeparators( folderEdit->text().trimmed() );
}

} // namespace texgenui
