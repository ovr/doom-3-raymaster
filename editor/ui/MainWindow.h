// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QMainWindow>

class ContentBrowser;
class EngineClient;
class Inspector;
class MaterialEditor;
class MaterialMaps;
class Outliner;
class Palette;
class OutputLog;
class OrthoView;
class QAction;
class QComboBox;
class QDockWidget;
class QLabel;
class QProgressBar;
class QSpinBox;
class UiScript;
class UpscaleAll;
struct BuildResult;
class ViewportHost;
class idEditorEngine;

// The editor's window: the engine viewport in the middle, the panels docked around it.
class MainWindow final : public QMainWindow {
	Q_OBJECT

public:
	explicit MainWindow( idEditorEngine * engine, QWidget * parent = nullptr );

	// shows the window and starts the engine in it; a script file makes it a test run (UiScript.h)
	void Start( const QString & scriptFile = QString() );

protected:
	void closeEvent( QCloseEvent * event ) override;

private:
	void CreateMenus();
	void RestoreLayout();
	void SaveLayout();
	void ShowAbout();
	void ChooseMap();
	void NewMap();
	void Deselect();
	void Hollow();
	void MakeEntity();
	void ApplyMaterial( const QString & name );
	void BuildProgress( const QString & stage, float fraction );
	void BuildFinished( const BuildResult & result );
	void CreateStatusBar();
	void CreateOrthoDock();
	void MapChanged();
	void DocumentChanged();
	[[nodiscard]] bool ConfirmDiscard();
	void AssetActivated( int kind, const QString & name );
	void EditMaterial( const QString & name );
	// the Content Browser with the asset selected and in sight; kind is an editorAssetKind_t
	void ShowAsset( int kind, const QString & name );
	// the model of an entity in the Content Browser; -1: of the one selected entity
	void FindModel( int entityIndex );
	// the menu of a right click in the viewport
	void ViewportMenu();
	// the material in the Material editor, with its textures in the Material Maps in front
	void ShowMaterialMaps( const QString & name );
	// Rows that open a material with its textures or find it in the Content Browser: in the menu
	// for one material, in a submenu of the materials for more.
	void AddMaterialActions( QMenu * menu, const QStringList & materials );
	// the materials into the Upscale All panel as its chosen ones, scanned and in front
	void UpscaleMaterials( const QStringList & materials );
	// what is selected, for the status bar and the top of the viewport's menu: the entity's name,
	// class and model, or the brush and its materials
	[[nodiscard]] QString SelectionText( QString * model = nullptr, QStringList * materials = nullptr ) const;
	void SelectionChanged();
	// the console's editorTexGen: a map of a material, or "cancel"
	void TexGen( const QString & material, const QString & slot, const QString & action );

	idEditorEngine * engine;
	ViewportHost * viewport;
	OutputLog * outputLog;
	QDockWidget * outputDock;
	Outliner * outliner;
	QDockWidget * outlinerDock;
	QAction * closeMapAction = nullptr;
	QAction * saveAction = nullptr;
	QAction * undoAction = nullptr;
	QAction * redoAction = nullptr;
	Inspector * inspector = nullptr;
	QDockWidget * inspectorDock = nullptr;
	QDockWidget * paletteDock = nullptr;
	Palette * palette = nullptr;
	ContentBrowser * contentBrowser = nullptr;
	QDockWidget * contentDock = nullptr;
	MaterialEditor * materialEditor = nullptr;
	QDockWidget * materialDock = nullptr;
	MaterialMaps * materialMaps = nullptr;
	QDockWidget * mapsDock = nullptr;
	UpscaleAll * upscaleAll = nullptr;
	QDockWidget * upscaleDock = nullptr;
	QAction * playAction = nullptr;
	QAction * findModelAction = nullptr;
	QAction * duplicateAction = nullptr;
	QAction * deleteAction = nullptr;
	QAction * deselectAction = nullptr;
	QAction * stopAction = nullptr;
	bool wasPlaying = false;
	QAction * newMapAction = nullptr;
	QAction * openMapAction = nullptr;
	QAction * selectToolAction = nullptr;
	QAction * boxToolAction = nullptr;
	QAction * buildAction = nullptr;
	QAction * buildFastAction = nullptr;
	QAction * buildCancelAction = nullptr;
	QAction * showLeakAction = nullptr;
	QAction * goToLeakAction = nullptr;
	QList<QAction *> editActions; // off while the game plays or a build runs
	QList<QAction *> brushActions;
	QComboBox * gridCombo = nullptr;
	QComboBox * angleCombo = nullptr;
	QAction * showGridAction = nullptr;
	QSpinBox * boxHeightSpin = nullptr;
	QLabel * docStateLabel = nullptr;
	QLabel * selectionLabel = nullptr;
	QLabel * buildResultLabel = nullptr;
	QLabel * buildStageLabel = nullptr;
	QProgressBar * buildProgressBar = nullptr;
	OrthoView * orthoView = nullptr;
	QDockWidget * orthoDock = nullptr;
	UiScript * script = nullptr;
	bool closing = false;
	EngineClient * client;
};
