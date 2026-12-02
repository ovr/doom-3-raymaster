// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QDialog>

#include "TexGenSettings.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QTreeWidget;

namespace texgenui {

/*
	The generator's settings: where the models run, which model does which task, how large the
	results may get, and the list of the models with what is installed.

	  Device    Automatic | a graphics adapter | CPU
	  Profile   a set of models from the registry ("fast", "quality")
	  a task    "Profile: <its model>" or one model of the task; roughness and height also
	            "From the specular map" / "From the normal map", which need no model
*/
class SettingsDialog final : public QDialog {
	Q_OBJECT

public:
	explicit SettingsDialog( QWidget * parent = nullptr );

	// what OK saved; the caller reads the registry again with it
	[[nodiscard]] const Settings & Result() const { return settings; }

private:
	void Fill();
	void FillTaskCombos();
	void FillModels();
	void Store();

	Settings settings;
	ModelRegistry registry;
	QComboBox * deviceCombo;
	QComboBox * profileCombo;
	QComboBox * taskCombos[static_cast<int>( Task::COUNT )];
	QComboBox * scaleCombo;
	QComboBox * maxSizeCombo;
	QComboBox * tileCombo;
	QCheckBox * keepLoadedCheck;
	QCheckBox * detailCheck;
	QLineEdit * folderEdit;
	QTreeWidget * modelList;
	QLabel * runtimeLabel;
};

} // namespace texgenui
