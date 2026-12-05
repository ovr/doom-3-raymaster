// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma hdrstop
#include "../../idLib/precompiled.h"
#include "../Game_local.h"

extern idCVar r_hdrOutputPeakNits;
extern idCVar r_hdrOutputPaperWhite;
extern idCVar r_hdrOutputUiNits;
extern idCVar r_hdrOutputCalibrate;

namespace {

// the option slots of the menuStereoscopics sprite, which this screen borrows with its two pictures
constexpr int NUM_HDR_OPTIONS = 4;

constexpr float PEAK_MIN = 300.0f;
constexpr float PEAK_MAX = 4000.0f;
constexpr float WHITE_MIN = 80.0f;
constexpr float WHITE_MAX = 500.0f;
constexpr float WHITE_DEFAULT = 200.0f;
constexpr float WHITE_STEP = 10.0f;

// finer where the eye tells the steps apart
[[nodiscard]] float PeakStep( float nits ) {
	return ( nits < 1000.0f ) ? 25.0f : 100.0f;
}

[[nodiscard]] float Stepped( float value, float step, int amount, float low, float high ) {
	return idMath::ClampFloat( low, high, ( idMath::Rint( value / step ) + static_cast<float>( amount ) ) * step );
}

constexpr const char * HELP_TITLE = "Set the Brightness";
constexpr const char * HELP_TEXT = "Left: raise Peak Brightness until the square in the middle is gone. Right: the white of the scene, then the white of the menus.";

// The sprite's help has no instance names: its two texts are found by what they say.
void ReplaceText( idSWFSpriteInstance & sprite, const char * from, const char * to, int depth = 3 ) {
	for ( int i = 0; i < sprite.displayList.Num(); i++ ) {
		swfDisplayEntry_t & entry = sprite.displayList[i];
		if ( entry.textInstance != nullptr && entry.textInstance->text.Cmp( from ) == 0 ) {
			entry.textInstance->SetText( to );
		} else if ( entry.spriteInstance != nullptr && depth > 0 ) {
			ReplaceText( *entry.spriteInstance, from, to, depth - 1 );
		}
	}
}

// the borrowed sprite tells how to set up 3D glasses
void SetHelp( idSWFSpriteInstance & sprite, bool calibration ) {
	const char * const title = idLocalization::GetString( "#str_3d_angle_title" );
	const char * const text = idLocalization::GetString( "#str_3d_angle_desc" );
	ReplaceText( sprite, calibration ? title : HELP_TITLE, calibration ? HELP_TITLE : title );
	ReplaceText( sprite, calibration ? text : HELP_TEXT, calibration ? HELP_TEXT : text );
}

} // namespace

void idMenuScreen_Shell_HdrCalibration::Initialize( idMenuHandler * data ) {
	idMenuScreen::Initialize( data );

	if ( data != nullptr ) {
		menuGUI = data->GetGUI();
	}

	SetSpritePath( "menuStereoscopics" );

	options = new ( TAG_SWF ) idMenuWidget_DynamicList();
	options->SetNumVisibleOptions( NUM_HDR_OPTIONS );
	options->SetSpritePath( GetSpritePath(), "info", "options" );
	options->SetWrappingAllowed( true );
	options->SetControlList( true );
	options->Initialize( data );
	AddChild( options );

	btnBack = new ( TAG_SWF ) idMenuWidget_Button();
	btnBack->Initialize( data );
	btnBack->SetLabel( "#str_04160" ); // System
	btnBack->SetSpritePath( GetSpritePath(), "info", "btnBack" );
	btnBack->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_GO_BACK );
	AddChild( btnBack );

	using fields_t = idMenuDataSource_HdrSettings;
	const struct {
		const char * label;
		int field;
	} ROWS[] = { { "Peak Brightness", fields_t::HDR_FIELD_PEAK },
		{ "Paper White", fields_t::HDR_FIELD_PAPER_WHITE },
		{ "UI Brightness", fields_t::HDR_FIELD_UI_WHITE },
		{ "Reset", fields_t::HDR_FIELD_RESET } };
	for ( const auto & row : ROWS ) {
		idMenuWidget_ControlButton * const control = new ( TAG_SWF ) idMenuWidget_ControlButton();
		control->SetOptionType( OPTION_SLIDER_TEXT );
		control->SetLabel( row.label );
		control->SetDataSource( &hdrData, row.field );
		control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
		control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_PRESS_FOCUSED, options->GetChildren().Num() );
		options->AddChild( control );
	}

	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_DOWN_START_REPEATER, WIDGET_EVENT_SCROLL_DOWN ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_UP_START_REPEATER, WIDGET_EVENT_SCROLL_UP ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN_RELEASE ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_DOWN_RELEASE ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP_RELEASE ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_UP_RELEASE ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN_LSTICK ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_DOWN_START_REPEATER, WIDGET_EVENT_SCROLL_DOWN_LSTICK ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP_LSTICK ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_UP_START_REPEATER, WIDGET_EVENT_SCROLL_UP_LSTICK ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN_LSTICK_RELEASE ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_DOWN_LSTICK_RELEASE ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP_LSTICK_RELEASE ).Set( new ( TAG_SWF ) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_UP_LSTICK_RELEASE ) );

	peakMat = declManager->FindMaterial( "hdr/calibrationPeak" );
	whiteMat = declManager->FindMaterial( "hdr/calibrationWhite" );
}

void idMenuScreen_Shell_HdrCalibration::Update() {
	if ( menuData != nullptr ) {
		idMenuWidget_CommandBar * const cmdBar = menuData->GetCmdBar();
		if ( cmdBar != nullptr ) {
			cmdBar->ClearAllButtons();
			idMenuWidget_CommandBar::buttonInfo_t * buttonInfo = cmdBar->GetButton( idMenuWidget_CommandBar::BUTTON_JOY2 );
			if ( menuData->GetPlatform() != 2 ) {
				buttonInfo->label = "#str_00395";
			}
			buttonInfo->action.Set( WIDGET_ACTION_GO_BACK );

			buttonInfo = cmdBar->GetButton( idMenuWidget_CommandBar::BUTTON_JOY1 );
			buttonInfo->action.Set( WIDGET_ACTION_PRESS_FOCUSED );
		}
	}

	idSWFScriptObject & root = GetSWFObject()->GetRootObject();
	if ( BindSprite( root ) ) {
		idSWFTextInstance * const heading = GetSprite()->GetScriptObject()->GetNestedText( "info", "txtHeading" );
		if ( heading != nullptr ) {
			heading->SetText( "HDR CALIBRATION" );
			heading->SetStrokeInfo( true, 0.75f, 1.75f );
		}

		idSWFSpriteInstance * const gradient = GetSprite()->GetScriptObject()->GetNestedSprite( "info", "gradient" );
		if ( gradient != nullptr && heading != nullptr ) {
			gradient->SetXPos( heading->GetTextLength() );
		}
	}

	if ( btnBack != nullptr ) {
		btnBack->BindSprite( root );
	}

	idMenuScreen::Update();
}

void idMenuScreen_Shell_HdrCalibration::ShowScreen( const mainMenuTransition_t transitionType ) {
	hdrData.LoadData();
	// the field of the peak pattern is brighter than the peak
	r_hdrOutputCalibrate.SetBool( true );
	idMenuScreen::ShowScreen( transitionType );

	if ( GetSprite() != nullptr ) {
		SetHelp( *GetSprite(), true );
		idSWFSpriteInstance * const left = GetSprite()->GetScriptObject()->GetNestedSprite( "info", "leftEye" );
		idSWFSpriteInstance * const right = GetSprite()->GetScriptObject()->GetNestedSprite( "info", "rightEye" );
		if ( left != nullptr && peakMat != nullptr ) {
			left->SetMaterial( peakMat );
		}
		if ( right != nullptr && whiteMat != nullptr ) {
			right->SetMaterial( whiteMat );
		}
	}
}

void idMenuScreen_Shell_HdrCalibration::HideScreen( const mainMenuTransition_t transitionType ) {
	r_hdrOutputCalibrate.SetBool( false );
	if ( GetSprite() != nullptr ) {
		SetHelp( *GetSprite(), false );
	}
	if ( hdrData.IsDataChanged() ) {
		hdrData.CommitData();
	}
	idMenuScreen::HideScreen( transitionType );
}

bool idMenuScreen_Shell_HdrCalibration::HandleAction( idWidgetAction & action, const idWidgetEvent & event, idMenuWidget * widget, bool forceHandled ) {
	if ( menuData != nullptr && menuData->ActiveScreen() != SHELL_AREA_HDR_CALIBRATION ) {
		return false;
	}

	const idSWFParmList & parms = action.GetParms();
	const auto focus = [this]( int row ) {
		if ( row != options->GetFocusIndex() ) {
			options->SetViewIndex( options->GetViewOffset() + row );
			options->SetFocusIndex( row );
		}
	};

	switch ( action.GetType() ) {
		case WIDGET_ACTION_GO_BACK: {
			if ( menuData != nullptr ) {
				menuData->SetNextScreen( SHELL_AREA_SYSTEM_OPTIONS, MENU_TRANSITION_SIMPLE );
			}
			return true;
		}
		case WIDGET_ACTION_ADJUST_FIELD: {
			// the reset changes the other rows
			if ( options != nullptr && widget != nullptr && widget->GetDataSourceFieldIndex() == idMenuDataSource_HdrSettings::HDR_FIELD_RESET ) {
				hdrData.AdjustField( idMenuDataSource_HdrSettings::HDR_FIELD_RESET, parms[0].ToInteger() );
				options->Update();
				return true;
			}
			break;
		}
		case WIDGET_ACTION_PRESS_FOCUSED: {
			if ( options == nullptr ) {
				return true;
			}
			const int row = ( parms.Num() > 0 ) ? parms[0].ToInteger() : options->GetFocusIndex();
			focus( row );
			hdrData.AdjustField( row, 1 );
			options->Update();
			return true;
		}
		case WIDGET_ACTION_START_REPEATER: {
			if ( options == nullptr ) {
				return true;
			}
			if ( parms.Num() == 4 ) {
				focus( parms[3].ToInteger() );
			}
			break;
		}
	}

	return idMenuWidget::HandleAction( action, event, widget, forceHandled );
}

void idMenuScreen_Shell_HdrCalibration::idMenuDataSource_HdrSettings::LoadData() {
	originalPeak = r_hdrOutputPeakNits.GetFloat();
	originalPaperWhite = r_hdrOutputPaperWhite.GetFloat();
	originalUiWhite = r_hdrOutputUiNits.GetFloat();
}

void idMenuScreen_Shell_HdrCalibration::idMenuDataSource_HdrSettings::CommitData() {
	cvarSystem->SetModifiedFlags( CVAR_ARCHIVE );
	LoadData();
}

bool idMenuScreen_Shell_HdrCalibration::idMenuDataSource_HdrSettings::IsDataChanged() const {
	return originalPeak != r_hdrOutputPeakNits.GetFloat() || originalPaperWhite != r_hdrOutputPaperWhite.GetFloat() ||
		   originalUiWhite != r_hdrOutputUiNits.GetFloat();
}

idSWFScriptVar idMenuScreen_Shell_HdrCalibration::idMenuDataSource_HdrSettings::GetField( const int fieldIndex ) const {
	switch ( fieldIndex ) {
		case HDR_FIELD_PEAK: {
			// 0 is what the display reports: the peak the frames went out with
			if ( r_hdrOutputPeakNits.GetFloat() > 0.0f ) {
				return va( "%d nits", idMath::Ftoi( r_hdrOutputPeakNits.GetFloat() ) );
			}
			const int peak = idMath::Ftoi( renderSystem->HdrOutputPeakNits() );
			return ( peak > 0 ) ? va( "Display (%d nits)", peak ) : "Display";
		}
		case HDR_FIELD_PAPER_WHITE:
			return va( "%d nits", idMath::Ftoi( r_hdrOutputPaperWhite.GetFloat() ) );
		case HDR_FIELD_UI_WHITE:
			return va( "%d nits", idMath::Ftoi( r_hdrOutputUiNits.GetFloat() ) );
		case HDR_FIELD_RESET:
			return "Display Defaults";
	}
	return false;
}

void idMenuScreen_Shell_HdrCalibration::idMenuDataSource_HdrSettings::AdjustField( const int fieldIndex, const int adjustAmount ) {
	switch ( fieldIndex ) {
		case HDR_FIELD_PEAK: {
			// from the display's own peak the steps start at it
			float peak = r_hdrOutputPeakNits.GetFloat();
			if ( peak <= 0.0f ) {
				peak = renderSystem->HdrOutputPeakNits();
			}
			r_hdrOutputPeakNits.SetFloat( Stepped( peak, PeakStep( peak ), adjustAmount, PEAK_MIN, PEAK_MAX ) );
			break;
		}
		case HDR_FIELD_PAPER_WHITE:
			r_hdrOutputPaperWhite.SetFloat( Stepped( r_hdrOutputPaperWhite.GetFloat(), WHITE_STEP, adjustAmount, WHITE_MIN, WHITE_MAX ) );
			break;
		case HDR_FIELD_UI_WHITE:
			r_hdrOutputUiNits.SetFloat( Stepped( r_hdrOutputUiNits.GetFloat(), WHITE_STEP, adjustAmount, WHITE_MIN, WHITE_MAX ) );
			break;
		case HDR_FIELD_RESET:
			r_hdrOutputPeakNits.SetFloat( 0.0f );
			r_hdrOutputPaperWhite.SetFloat( WHITE_DEFAULT );
			r_hdrOutputUiNits.SetFloat( WHITE_DEFAULT );
			break;
	}
	// saved once, when the screen is left
	cvarSystem->ClearModifiedFlags( CVAR_ARCHIVE );
}
