/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company. 

This file is part of the Doom 3 BFG Edition GPL Source Code ("Doom 3 BFG Edition Source Code").  

Doom 3 BFG Edition Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 BFG Edition Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 BFG Edition Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 BFG Edition Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 BFG Edition Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/
#pragma hdrstop
#include "../../idLib/precompiled.h"
#include "../Game_local.h"

const static int NUM_SYSTEM_OPTIONS_OPTIONS = 8;

extern idCVar r_motionBlur;
extern idCVar r_swapInterval;
extern idCVar s_volume_dB;
extern idCVar r_lightScale;
extern idCVar r_windowWidth;
extern idCVar r_windowHeight;
extern idCVar r_hdrTonemap;
extern idCVar r_hdrAgxLook;
extern idCVar r_hdrOutput;
extern idCVar r_rayTracing;
extern idCVar r_antiAliasing;
extern idCVar r_fsr;
extern idCVar r_fsrVersion;

// r_antiAliasing's values in its order, r_fsr's, r_hdrTonemap's, then r_hdrAgxLook's
constexpr const char * ANTI_ALIASING_LABELS[] = { "Off", "TAA" };
constexpr const char * FSR_LABELS[] = { "Off", "Native AA", "Quality", "Balanced", "Performance", "Ultra Performance" };
constexpr const char * TONEMAP_LABELS[] = { "Off", "AgX", "Film", "ACES 2.0" };
constexpr const char * COLOR_LOOK_LABELS[] = { "Base", "Punchy" };
constexpr int NUM_ANTI_ALIASING = static_cast<int>( std::size( ANTI_ALIASING_LABELS ) );
constexpr int NUM_FSR = static_cast<int>( std::size( FSR_LABELS ) );
// r_fsrVersion: 0 auto, 1 FSR 4, 2 FSR 3.1
constexpr int FSR_VERSION_FSR4 = 1;
constexpr int NUM_TONEMAPS = static_cast<int>( std::size( TONEMAP_LABELS ) );
constexpr int NUM_COLOR_LOOKS = static_cast<int>( std::size( COLOR_LOOK_LABELS ) );
constexpr int TONEMAP_AGX = 1;

[[nodiscard]] static int NextChoice( int current, int count, int adjustment ) {
	return ( ( idMath::ClampInt( 0, count - 1, current ) + adjustment ) % count + count ) % count;
}

// changing the window mode does a vid_restart, so don't let a held key repeat it
static const int WINDOW_MODE_REPEAT_TIME = 1000000;
// a choice of two or three values: a held arrow must not cycle through them
static const int CHOICE_REPEAT_TIME = 1000000;

enum windowMode_t {
	WINDOW_MODE_WINDOWED,		// window with borders
	WINDOW_MODE_BORDERLESS,		// borderless window covering the monitor at desktop resolution
	WINDOW_MODE_FULLSCREEN,		// exclusive fullscreen at r_vidMode
	NUM_WINDOW_MODES
};

/*
========================
GetWindowMode
========================
*/
static windowMode_t GetWindowMode() {
	if ( r_fullscreen.GetInteger() == 0 ) {
		return WINDOW_MODE_WINDOWED;
	}
	if ( r_fullscreen.GetInteger() < 0 || r_borderless.GetBool() ) {
		return WINDOW_MODE_BORDERLESS;
	}
	return WINDOW_MODE_FULLSCREEN;
}

// FSR resolves the frames: it takes TAA's place, so the anti-aliasing row reads "FSR" and does not change
[[nodiscard]] static bool FsrOn() {
	return renderSystem->HasFsr() && r_fsr.GetInteger() > 0;
}

// the version the frames get: FSR 4 asked of a GPU without it runs auto
[[nodiscard]] static int FsrVersionShown() {
	const int version = idMath::ClampInt( 0, 2, r_fsrVersion.GetInteger() );
	return ( version == FSR_VERSION_FSR4 && !renderSystem->HasFsr4() ) ? 0 : version;
}

// whether r_hdrOutput applies, as of the last UpdateDisabledControls: the answer asks Windows about the display
static bool hdrOutputAvailable = false;

// frames left until the output has followed a change of the option: the row reads the option meanwhile
static int hdrOutputSettle = 0;

// the frames go out past UI white, whatever the option asks: the calibration applies
[[nodiscard]] static bool HdrOutputOn() {
	return hdrOutputAvailable && renderSystem->HdrOutputPeakNits() > 0.0f;
}

static void SetControlDisabled( idMenuWidget_DynamicList & options, int field, bool disabled ) {
	if ( field >= options.GetChildren().Num() ) {
		return;
	}
	if ( auto * const control = dynamic_cast< idMenuWidget_ControlButton * >( &options.GetChildByIndex( field ) ) ) {
		control->SetDisabled( disabled );
	}
}

/*
========================
UpdateDisabledControls

Controls that cannot apply are shown dimmed, without arrows.
========================
*/
static void UpdateDisabledControls( idMenuWidget_DynamicList * options ) {
	if ( options == nullptr ) {
		return;
	}
	using fields_t = idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings;
	const bool hdr = renderSystem->HasHdrScene();
	hdrOutputAvailable = renderSystem->HasHdrOutput();
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_RESOLUTION, GetWindowMode() == WINDOW_MODE_BORDERLESS );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_FSR, !renderSystem->HasFsr() );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_FSR_VERSION, !FsrOn() );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_ANTIALIASING, !hdr || FsrOn() );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_TONEMAP, !hdr );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_COLORLOOK, !hdr || r_hdrTonemap.GetInteger() != TONEMAP_AGX );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_HDR_OUTPUT, !hdrOutputAvailable );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_HDR_CALIBRATION, !HdrOutputOn() );
	SetControlDisabled( *options, fields_t::SYSTEM_FIELD_RAYTRACING, !renderSystem->HasRayTracing() );
}

/*
========================
idMenuScreen_Shell_SystemOptions::Initialize
========================
*/
void idMenuScreen_Shell_SystemOptions::Initialize( idMenuHandler * data ) {
	idMenuScreen::Initialize( data );

	if ( data != NULL ) {
		menuGUI = data->GetGUI();
	}

	SetSpritePath( "menuSystemOptions" );

	options = new (TAG_SWF) idMenuWidget_DynamicList();
	options->SetNumVisibleOptions( NUM_SYSTEM_OPTIONS_OPTIONS );
	options->SetSpritePath( GetSpritePath(), "info", "options" );
	options->SetWrappingAllowed( true );
	options->SetControlList( true );
	options->Initialize( data );

	btnBack = new (TAG_SWF) idMenuWidget_Button();
	btnBack->Initialize( data );
	btnBack->SetLabel( "#str_swf_settings" );
	btnBack->SetSpritePath( GetSpritePath(), "info", "btnBack" );
	btnBack->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_GO_BACK );

	AddChild( options );
	AddChild( btnBack );

	// the controls are added in the order of systemSettingFields_t, there are more of
	// them than visible slots, the list scrolls
	idMenuWidget_ControlButton * control;
	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "Window Mode" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_WINDOWMODE );
	control->SetupEvents( WINDOW_MODE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_WINDOWMODE );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "#str_swf_resolution" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_RESOLUTION );
	control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_RESOLUTION );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "Max Frame Rate" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_FRAMERATE );
	control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_FRAMERATE );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "#str_04126" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_VSYNC );
	control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_VSYNC );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "AMD FSR" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_FSR );
	control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_FSR );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "FSR Version" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_FSR_VERSION );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_FSR_VERSION );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "#str_04128" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_ANTIALIASING );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_ANTIALIASING );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "#str_swf_motionblur" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_MOTIONBLUR );
	control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_MOTIONBLUR );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_BAR );
	control->SetLabel( "#str_swf_lodbias" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_LODBIAS );
	control->SetupEvents( DEFAULT_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_LODBIAS );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_BAR );
	control->SetLabel( "#str_02155" );	// Brightness
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_BRIGHTNESS );
	control->SetupEvents( 2, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_BRIGHTNESS );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "Tonemapping" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_TONEMAP );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_TONEMAP );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "Color Look" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_COLORLOOK );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_COLORLOOK );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "HDR Output" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_OUTPUT );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_OUTPUT );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "HDR Calibration" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_CALIBRATION );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_CALIBRATION );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_TEXT );
	control->SetLabel( "Ray Tracing" );
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_RAYTRACING );
	control->SetupEvents( CHOICE_REPEAT_TIME, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_RAYTRACING );
	options->AddChild( control );

	control = new (TAG_SWF) idMenuWidget_ControlButton();
	control->SetOptionType( OPTION_SLIDER_BAR );
	control->SetLabel( "#str_02163" );	// Volume
	control->SetDataSource( &systemData, idMenuDataSource_SystemSettings::SYSTEM_FIELD_VOLUME );
	control->SetupEvents( 2, options->GetChildren().Num() );
	control->AddEventAction( WIDGET_EVENT_PRESS ).Set( WIDGET_ACTION_COMMAND, idMenuDataSource_SystemSettings::SYSTEM_FIELD_VOLUME );
	options->AddChild( control );

	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_DOWN_START_REPEATER, WIDGET_EVENT_SCROLL_DOWN ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_UP_START_REPEATER, WIDGET_EVENT_SCROLL_UP ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN_RELEASE ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_DOWN_RELEASE ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP_RELEASE ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_UP_RELEASE ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN_LSTICK ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_DOWN_START_REPEATER, WIDGET_EVENT_SCROLL_DOWN_LSTICK ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP_LSTICK ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_SCROLL_UP_START_REPEATER, WIDGET_EVENT_SCROLL_UP_LSTICK ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_DOWN_LSTICK_RELEASE ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_DOWN_LSTICK_RELEASE ) );
	options->AddEventAction( WIDGET_EVENT_SCROLL_UP_LSTICK_RELEASE ).Set( new (TAG_SWF) idWidgetActionHandler( options, WIDGET_ACTION_EVENT_STOP_REPEATER, WIDGET_EVENT_SCROLL_UP_LSTICK_RELEASE ) );
}

/*
========================
idMenuScreen_Shell_SystemOptions::Update
========================
*/
void idMenuScreen_Shell_SystemOptions::Update() {

	if ( menuData != NULL ) {
		idMenuWidget_CommandBar * cmdBar = menuData->GetCmdBar();
		if ( cmdBar != NULL ) {
			cmdBar->ClearAllButtons();
			idMenuWidget_CommandBar::buttonInfo_t * buttonInfo;			
			buttonInfo = cmdBar->GetButton( idMenuWidget_CommandBar::BUTTON_JOY2 );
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
		idSWFTextInstance * heading = GetSprite()->GetScriptObject()->GetNestedText( "info", "txtHeading" );
		if ( heading != NULL ) {
			heading->SetText( "#str_00183" );	// FULLSCREEN
			heading->SetStrokeInfo( true, 0.75f, 1.75f );
		}

		idSWFSpriteInstance * gradient = GetSprite()->GetScriptObject()->GetNestedSprite( "info", "gradient" );
		if ( gradient != NULL && heading != NULL ) {
			gradient->SetXPos( heading->GetTextLength() );
		}
	}

	if ( btnBack != NULL ) {
		btnBack->BindSprite( root );
	}

	idMenuScreen::Update();
}

/*
========================
idMenuScreen_Shell_SystemOptions::ShowScreen
========================
*/
void idMenuScreen_Shell_SystemOptions::ShowScreen( const mainMenuTransition_t transitionType ) {
	
	systemData.LoadData();
	UpdateDisabledControls( options );
	shownHdrPeak = renderSystem->HdrOutputPeakNits();

	idMenuScreen::ShowScreen( transitionType );
}

void idMenuScreen_Shell_SystemOptions::PollHdrOutput() {
	const float peak = renderSystem->HdrOutputPeakNits();
	const bool settled = ( hdrOutputSettle > 0 && --hdrOutputSettle == 0 );
	if ( options == nullptr || ( peak == shownHdrPeak && !settled ) ) {
		return;
	}
	shownHdrPeak = peak;
	UpdateDisabledControls( options );
	for ( const int row : { idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_OUTPUT, idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_CALIBRATION } ) {
		if ( row < options->GetChildren().Num() ) {
			options->GetChildByIndex( row ).Update();
		}
	}
}

/*
========================
idMenuScreen_Shell_SystemOptions::HideScreen
========================
*/
void idMenuScreen_Shell_SystemOptions::HideScreen( const mainMenuTransition_t transitionType ) {

	if ( systemData.IsRestartRequired() ) {
		class idSWFScriptFunction_Restart : public idSWFScriptFunction_RefCounted {
		public:
			idSWFScriptFunction_Restart( gameDialogMessages_t _msg, bool _restart ) {
				msg = _msg;
				restart = _restart;
			}
			idSWFScriptVar Call( idSWFScriptObject * thisObject, const idSWFParmList & parms ) {
				common->Dialog().ClearDialog( msg );
				if ( restart ) {
					idStr cmdLine = Sys_GetCmdLine();
					if ( cmdLine.Find( "com_skipIntroVideos" ) < 0 ) {
						cmdLine.Append( " +set com_skipIntroVideos 1" );
					}
					Sys_ReLaunch( (void*)cmdLine.c_str(), cmdLine.Length() );
				}
				return idSWFScriptVar();
			}
		private:
			gameDialogMessages_t msg;
			bool restart;
		};
		idStaticList<idSWFScriptFunction *, 4> callbacks;
		idStaticList<idStrId, 4> optionText;
		callbacks.Append( new idSWFScriptFunction_Restart( GDM_GAME_RESTART_REQUIRED, false ) );
		callbacks.Append( new idSWFScriptFunction_Restart( GDM_GAME_RESTART_REQUIRED, true ) );
		optionText.Append( idStrId( "#str_00100113" ) ); // Continue
		optionText.Append( idStrId( "#str_02487" ) ); // Restart Now
		common->Dialog().AddDynamicDialog( GDM_GAME_RESTART_REQUIRED, callbacks, optionText, true, idStr() );
	}

	if ( systemData.IsDataChanged() ) {
		systemData.CommitData();
	}

	idMenuScreen::HideScreen( transitionType );
}

/*
========================
idMenuScreen_Shell_SystemOptions::HandleAction h
========================
*/
bool idMenuScreen_Shell_SystemOptions::HandleAction( idWidgetAction & action, const idWidgetEvent & event, idMenuWidget * widget, bool forceHandled ) {

	if ( menuData == NULL ) {
		return true;
	}
	
	if ( menuData->ActiveScreen() != SHELL_AREA_SYSTEM_OPTIONS ) {
		return false;
	}

	widgetAction_t actionType = action.GetType();
	const idSWFParmList & parms = action.GetParms();

	switch ( actionType ) {
		case WIDGET_ACTION_GO_BACK: {
			if ( menuData != NULL ) {
				menuData->SetNextScreen( SHELL_AREA_SETTINGS, MENU_TRANSITION_SIMPLE );
			}
			return true;
		}
		case WIDGET_ACTION_ADJUST_FIELD:
			if ( widget->GetDataSourceFieldIndex() == idMenuDataSource_SystemSettings::SYSTEM_FIELD_RESOLUTION ) {
				// a borderless window always uses the desktop resolution
				if ( GetWindowMode() != WINDOW_MODE_BORDERLESS ) {
					menuData->SetNextScreen( SHELL_AREA_RESOLUTION, MENU_TRANSITION_SIMPLE );
				}
				return true;
			}
			if ( widget->GetDataSourceFieldIndex() == idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_CALIBRATION ) {
				if ( HdrOutputOn() ) {
					menuData->SetNextScreen( SHELL_AREA_HDR_CALIBRATION, MENU_TRANSITION_SIMPLE );
				}
				return true;
			}
			if ( widget->GetDataSourceFieldIndex() == idMenuDataSource_SystemSettings::SYSTEM_FIELD_TONEMAP
					|| widget->GetDataSourceFieldIndex() == idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_OUTPUT
					|| widget->GetDataSourceFieldIndex() == idMenuDataSource_SystemSettings::SYSTEM_FIELD_FSR ) {
				// only the rows it changes: a whole list update while an arrow is held loses the release that stops the repeat
				const int field = widget->GetDataSourceFieldIndex();
				systemData.AdjustField( field, parms[0].ToInteger() );
				UpdateDisabledControls( options );
				widget->Update();
				const auto updateRow = [this]( int row ) {
					if ( options != nullptr && row < options->GetChildren().Num() ) {
						options->GetChildByIndex( row ).Update();
					}
				};
				if ( field == idMenuDataSource_SystemSettings::SYSTEM_FIELD_TONEMAP ) {
					updateRow( idMenuDataSource_SystemSettings::SYSTEM_FIELD_COLORLOOK );
				} else if ( field == idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_OUTPUT ) {
					updateRow( idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_CALIBRATION );
				} else {
					updateRow( idMenuDataSource_SystemSettings::SYSTEM_FIELD_FSR_VERSION );
					updateRow( idMenuDataSource_SystemSettings::SYSTEM_FIELD_ANTIALIASING );
				}
				return true;
			}
			if ( widget->GetDataSourceFieldIndex() == idMenuDataSource_SystemSettings::SYSTEM_FIELD_WINDOWMODE ) {
				// the resolution row depends on the window mode, so update the whole list
				systemData.AdjustField( idMenuDataSource_SystemSettings::SYSTEM_FIELD_WINDOWMODE, parms[0].ToInteger() );
				UpdateDisabledControls( options );
				if ( options != NULL ) {
					options->Update();
				}
				return true;
			}
			break;
		case WIDGET_ACTION_COMMAND: {

			if ( options == NULL ) {
				return true;
			}

			// parms[0] is the field, which is also the index of the control in the
			// (scrolling) list, the focus index is the visible slot
			int selectionIndex = options->GetFocusIndex();
			if ( parms.Num() > 0 ) {
				selectionIndex = parms[0].ToInteger() - options->GetViewOffset();
			}

			if ( selectionIndex >= 0 && selectionIndex < NUM_SYSTEM_OPTIONS_OPTIONS && selectionIndex != options->GetFocusIndex() ) {
				options->SetViewIndex( options->GetViewOffset() + selectionIndex );
				options->SetFocusIndex( selectionIndex );
			}

			switch ( parms[0].ToInteger() ) {
				case idMenuDataSource_SystemSettings::SYSTEM_FIELD_RESOLUTION: {
					if ( GetWindowMode() != WINDOW_MODE_BORDERLESS ) {
						menuData->SetNextScreen( SHELL_AREA_RESOLUTION, MENU_TRANSITION_SIMPLE );
					}
					return true;
				}
				case idMenuDataSource_SystemSettings::SYSTEM_FIELD_HDR_CALIBRATION: {
					if ( HdrOutputOn() ) {
						menuData->SetNextScreen( SHELL_AREA_HDR_CALIBRATION, MENU_TRANSITION_SIMPLE );
					}
					return true;
				}
				default: {
					systemData.AdjustField( parms[0].ToInteger(), 1 );
					UpdateDisabledControls( options );
					options->Update();
				}
			}

			return true;
		}
		case WIDGET_ACTION_START_REPEATER: {

			if ( options == NULL ) {
				return true;
			}

			if ( parms.Num() == 4 ) {
				// parms[3] is the index of the control, convert it to the visible slot
				int selectionIndex = parms[3].ToInteger() - options->GetViewOffset();
				if ( selectionIndex >= 0 && selectionIndex < NUM_SYSTEM_OPTIONS_OPTIONS && selectionIndex != options->GetFocusIndex() ) {
					options->SetViewIndex( options->GetViewOffset() + selectionIndex );
					options->SetFocusIndex( selectionIndex );
				}
			}
			break;
		}
	}

	return idMenuWidget::HandleAction( action, event, widget, forceHandled );
}

/////////////////////////////////
// SCREEN SETTINGS
/////////////////////////////////

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::idMenuDataSource_SystemSettings
========================
*/
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::idMenuDataSource_SystemSettings() {
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::LoadData
========================
*/
void idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::LoadData() {
	originalMaxFPS = com_maxFPS.GetInteger();
	originalMotionBlur = r_motionBlur.GetInteger();
	originalVsync = r_swapInterval.GetInteger();
	originalBrightness = r_lightScale.GetFloat();
	originalTonemap = r_hdrTonemap.GetInteger();
	originalColorLook = r_hdrAgxLook.GetInteger();
	originalHdrOutput = r_hdrOutput.GetBool();
	originalRayTracing = r_rayTracing.GetBool();
	originalAntiAliasing = r_antiAliasing.GetInteger();
	originalFsr = r_fsr.GetInteger();
	originalFsrVersion = r_fsrVersion.GetInteger();
	originalVolume = s_volume_dB.GetFloat();
	originalFullscreen = r_fullscreen.GetInteger();
	originalBorderless = r_borderless.GetBool();

	LoadModeList();
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::LoadModeList
========================
*/
void idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::LoadModeList() {
	const int fullscreen = r_fullscreen.GetInteger();
	if ( fullscreen > 0 ) {
		R_GetModeListForDisplay( fullscreen - 1, modeList );
	} else {
		modeList.Clear();
	}
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::IsRestartRequired
========================
*/
// No setting of the screen needs one now; the dialog stays for one that will.
bool idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::IsRestartRequired() const {
	return false;
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::CommitData
========================
*/
void idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::CommitData() {
	cvarSystem->SetModifiedFlags( CVAR_ARCHIVE );
}

/*
========================
AdjustOption
Given a current value in an array of possible values, returns the next n value
========================
*/
int AdjustOption( int currentValue, const int values[], int numValues, int adjustment ) {
	int index = 0;
	for ( int i = 0; i < numValues; i++ ) {
		if ( currentValue == values[i] ) {
			index = i;
			break;
		}
	}
	index += adjustment;
	while ( index < 0 ) {
		index += numValues;
	}
	index %= numValues;
	return values[index];
}

/*
========================
LinearAdjust
Linearly converts a float from one scale to another
========================
*/
float LinearAdjust( float input, float currentMin, float currentMax, float desiredMin, float desiredMax ) {
	return ( ( input - currentMin ) / ( currentMax - currentMin ) ) * ( desiredMax - desiredMin ) + desiredMin;
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::AdjustField
========================
*/
void idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::AdjustField( const int fieldIndex, const int adjustAmount ) {
	switch ( fieldIndex ) {
		case SYSTEM_FIELD_WINDOWMODE: {
			int mode = ( GetWindowMode() + adjustAmount ) % NUM_WINDOW_MODES;
			if ( mode < 0 ) {
				mode += NUM_WINDOW_MODES;
			}
			// stay on the monitor we are on
			const int monitor = Max( 1, r_fullscreen.GetInteger() );
			switch ( mode ) {
				case WINDOW_MODE_WINDOWED:
					r_fullscreen.SetInteger( 0 );
					break;
				case WINDOW_MODE_BORDERLESS:
					r_fullscreen.SetInteger( monitor );
					r_borderless.SetBool( true );
					break;
				case WINDOW_MODE_FULLSCREEN:
					r_fullscreen.SetInteger( monitor );
					r_borderless.SetBool( false );
					break;
			}
			cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "vid_restart\n" );
			LoadModeList();
			break;
		}
		case SYSTEM_FIELD_FRAMERATE: {
			// the frame rate cap: the game tics stay at com_engineHz, which is console only
			static constexpr int numValues = 7;
			static constexpr int values[numValues] = { 0, 60, 120, 144, 165, 240, 360 };
			com_maxFPS.SetInteger( AdjustOption( com_maxFPS.GetInteger(), values, numValues, adjustAmount ) );
			break;
		}
		case SYSTEM_FIELD_VSYNC: {
			static const int numValues = 3;
			static const int values[numValues] = { 0, 1, 2 };
			r_swapInterval.SetInteger( AdjustOption( r_swapInterval.GetInteger(), values, numValues, adjustAmount ) );
			break;
		}
		case SYSTEM_FIELD_FSR: {
			// takes effect at the next frame, drawn at the preset's size; the first one under FSR makes its context
			if ( renderSystem->HasFsr() ) {
				r_fsr.SetInteger( NextChoice( r_fsr.GetInteger(), NUM_FSR, adjustAmount ) );
			}
			break;
		}
		case SYSTEM_FIELD_FSR_VERSION: {
			// FSR 4 only where the GPU runs it
			if ( FsrOn() ) {
				static constexpr int all[] = { 0, 1, 2 };
				static constexpr int withoutFsr4[] = { 0, 2 };
				const bool fsr4 = renderSystem->HasFsr4();
				r_fsrVersion.SetInteger( AdjustOption( FsrVersionShown(), fsr4 ? all : withoutFsr4, fsr4 ? 3 : 2, adjustAmount ) );
			}
			break;
		}
		case SYSTEM_FIELD_ANTIALIASING: {
			// takes effect at the next frame: the history starts with it
			if ( renderSystem->HasHdrScene() && !FsrOn() ) {
				r_antiAliasing.SetInteger( NextChoice( r_antiAliasing.GetInteger(), NUM_ANTI_ALIASING, adjustAmount ) );
			}
			break;
		}
		case SYSTEM_FIELD_MOTIONBLUR: {
			static const int numValues = 5;
			static const int values[numValues] = { 0, 2, 3, 4, 5 };
			r_motionBlur.SetInteger( AdjustOption( r_motionBlur.GetInteger(), values, numValues, adjustAmount ) );
			break;
		}
		case SYSTEM_FIELD_LODBIAS: {
			const float percent = LinearAdjust( r_lodBias.GetFloat(), -1.0f, 1.0f, 0.0f, 100.0f );
			const float adjusted = percent + (float)adjustAmount * 5.0f;
			const float clamped = idMath::ClampFloat( 0.0f, 100.0f, adjusted );
			r_lodBias.SetFloat( LinearAdjust( clamped, 0.0f, 100.0f, -1.0f, 1.0f ) );
			break;
		}
		case SYSTEM_FIELD_BRIGHTNESS: {
			const float percent = LinearAdjust( r_lightScale.GetFloat(), 2.0f, 4.0f, 0.0f, 100.0f );
			const float adjusted = percent + (float)adjustAmount;
			const float clamped = idMath::ClampFloat( 0.0f, 100.0f, adjusted );
			r_lightScale.SetFloat( LinearAdjust( clamped, 0.0f, 100.0f, 2.0f, 4.0f ) );
			break;
		}
		case SYSTEM_FIELD_TONEMAP: {
			if ( renderSystem->HasHdrScene() ) {
				r_hdrTonemap.SetInteger( NextChoice( r_hdrTonemap.GetInteger(), NUM_TONEMAPS, adjustAmount ) );
			}
			break;
		}
		case SYSTEM_FIELD_COLORLOOK: {
			if ( renderSystem->HasHdrScene() && r_hdrTonemap.GetInteger() == TONEMAP_AGX ) {
				r_hdrAgxLook.SetInteger( NextChoice( r_hdrAgxLook.GetInteger(), NUM_COLOR_LOOKS, adjustAmount ) );
			}
			break;
		}
		case SYSTEM_FIELD_HDR_OUTPUT: {
			// the next frame switches the display's HDR in Windows on when it is off, and off again with the option
			if ( hdrOutputAvailable && ( adjustAmount & 1 ) != 0 ) {
				r_hdrOutput.SetBool( !r_hdrOutput.GetBool() );
				hdrOutputSettle = 3;
			}
			break;
		}
		case SYSTEM_FIELD_RAYTRACING: {
			// two values: either arrow, and a press, flips it
			if ( renderSystem->HasRayTracing() && ( adjustAmount & 1 ) != 0 ) {
				r_rayTracing.SetBool( !r_rayTracing.GetBool() );
			}
			break;
		}
		case SYSTEM_FIELD_VOLUME: {
			const float percent = 100.0f * Square( 1.0f - ( s_volume_dB.GetFloat() / DB_SILENCE ) );
			const float adjusted = percent + (float)adjustAmount;
			const float clamped = idMath::ClampFloat( 0.0f, 100.0f, adjusted );
			s_volume_dB.SetFloat( DB_SILENCE - ( idMath::Sqrt( clamped / 100.0f ) * DB_SILENCE ) );
			break;
		}
	}
	cvarSystem->ClearModifiedFlags( CVAR_ARCHIVE );
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::GetField	
========================
*/
idSWFScriptVar idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::GetField( const int fieldIndex ) const {
	switch ( fieldIndex ) {
		case SYSTEM_FIELD_WINDOWMODE:
			switch ( GetWindowMode() ) {
				case WINDOW_MODE_WINDOWED:		return "Windowed";
				case WINDOW_MODE_BORDERLESS:	return "Borderless";
				default:						return "#str_02154";	// Fullscreen
			}
		case SYSTEM_FIELD_RESOLUTION: {
			const int fullscreen = r_fullscreen.GetInteger();
			const int vidmode = r_vidMode.GetInteger();
			const windowMode_t windowMode = GetWindowMode();
			if ( windowMode == WINDOW_MODE_WINDOWED ) {
				return va( "%4i x %4i", r_windowWidth.GetInteger(), r_windowHeight.GetInteger() );
			}
			if ( windowMode == WINDOW_MODE_BORDERLESS ) {
				int width, height;
				if ( fullscreen > 0 && R_GetDesktopResolution( fullscreen - 1, width, height ) ) {
					return va( "%4i x %4i", width, height );
				}
				return va( "%4i x %4i", screenConfig.nativeScreenWidth, screenConfig.nativeScreenHeight );
			}
			if ( vidmode < 0 || vidmode >= modeList.Num() ) {
				return "???";
			}
			if ( modeList[vidmode].displayHz == 60 ) {
				return va( "%4i x %4i", modeList[vidmode].width, modeList[vidmode].height );
			} else {
				return va( "%4i x %4i @ %dhz", modeList[vidmode].width, modeList[vidmode].height, modeList[vidmode].displayHz );
			}
		}
		case SYSTEM_FIELD_FRAMERATE:
			if ( com_maxFPS.GetInteger() <= 0 ) {
				return "Unlimited";
			}
			return va( "%d FPS", com_maxFPS.GetInteger() );
		case SYSTEM_FIELD_VSYNC:
			if ( r_swapInterval.GetInteger() == 1 ) {
				return "#str_swf_smart";
			} else if ( r_swapInterval.GetInteger() == 2 ) {
				return "#str_swf_enabled";
			} else {
				return "#str_swf_disabled";
			}
		case SYSTEM_FIELD_FSR:
			return renderSystem->HasFsr() ? FSR_LABELS[idMath::ClampInt( 0, NUM_FSR - 1, r_fsr.GetInteger() )] : "Not available";
		case SYSTEM_FIELD_FSR_VERSION: {
			const int version = FsrVersionShown();
			if ( version == 0 ) {
				const char * name = renderSystem->FsrAutoVersion();
				return ( name[0] != '\0' ) ? va( "Auto (%s)", name ) : "Auto";
			}
			return ( version == FSR_VERSION_FSR4 ) ? "FSR 4" : "FSR 3";
		}
		case SYSTEM_FIELD_ANTIALIASING:
			// what the frames get: without an HDR scene none, under FSR FSR's
			if ( FsrOn() ) {
				return "FSR";
			}
			return renderSystem->HasHdrScene() ? ANTI_ALIASING_LABELS[idMath::ClampInt( 0, NUM_ANTI_ALIASING - 1, r_antiAliasing.GetInteger() )] : "Off";
		case SYSTEM_FIELD_MOTIONBLUR:
			if ( r_motionBlur.GetInteger() == 0 ) {
				return "#str_swf_disabled";
			}
			return va( "%dx", idMath::IPow( 2, r_motionBlur.GetInteger() ) );
		case SYSTEM_FIELD_LODBIAS:
			return LinearAdjust( r_lodBias.GetFloat(), -1.0f, 1.0f, 0.0f, 100.0f );
		case SYSTEM_FIELD_BRIGHTNESS:
			return LinearAdjust( r_lightScale.GetFloat(), 2.0f, 4.0f, 0.0f, 100.0f );
		case SYSTEM_FIELD_TONEMAP:
			return TONEMAP_LABELS[idMath::ClampInt( 0, NUM_TONEMAPS - 1, r_hdrTonemap.GetInteger() )];
		case SYSTEM_FIELD_COLORLOOK:
			return COLOR_LOOK_LABELS[idMath::ClampInt( 0, NUM_COLOR_LOOKS - 1, r_hdrAgxLook.GetInteger() )];
		case SYSTEM_FIELD_HDR_OUTPUT:
			if ( !hdrOutputAvailable ) {
				return "Not available";
			}
			if ( !r_hdrOutput.GetBool() ) {
				return "#str_swf_disabled";
			}
			// the option asks, the display decides: its HDR may be off in Windows, as after a move to another one
			return ( hdrOutputSettle > 0 || renderSystem->HdrOutputPeakNits() > 0.0f ) ? "#str_swf_enabled" : "Display HDR off";
		case SYSTEM_FIELD_HDR_CALIBRATION: {
			// the peak in use, once a frame went out with it
			const int peak = idMath::Ftoi( renderSystem->HdrOutputPeakNits() );
			return ( HdrOutputOn() && peak > 0 ) ? va( "Peak %d nits", peak ) : "...";
		}
		case SYSTEM_FIELD_RAYTRACING:
			// what the frames get, so a GPU that cannot trace reads as off whatever the cvar holds
			return ( renderSystem->HasRayTracing() && r_rayTracing.GetBool() ) ? "#str_swf_enabled" : "#str_swf_disabled";
		case SYSTEM_FIELD_VOLUME: {
			return 100.0f * Square( 1.0f - ( s_volume_dB.GetFloat() / DB_SILENCE ) );
		}
	}
	return false;
}

/*
========================
idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::IsDataChanged	
========================
*/
bool idMenuScreen_Shell_SystemOptions::idMenuDataSource_SystemSettings::IsDataChanged() const {
	if ( originalFullscreen != r_fullscreen.GetInteger() ) {
		return true;
	}
	if ( originalBorderless != r_borderless.GetBool() ) {
		return true;
	}
	if ( originalMaxFPS != com_maxFPS.GetInteger() ) {
		return true;
	}
	if ( originalMotionBlur != r_motionBlur.GetInteger() ) {
		return true;
	}
	if ( originalVsync != r_swapInterval.GetInteger() ) {
		return true;
	}
	if ( originalBrightness != r_lightScale.GetFloat() ) {
		return true;
	}
	if ( originalTonemap != r_hdrTonemap.GetInteger() || originalColorLook != r_hdrAgxLook.GetInteger() ) {
		return true;
	}
	if ( originalHdrOutput != r_hdrOutput.GetBool() ) {
		return true;
	}
	if ( originalRayTracing != r_rayTracing.GetBool() ) {
		return true;
	}
	if ( originalAntiAliasing != r_antiAliasing.GetInteger() ) {
		return true;
	}
	if ( originalFsr != r_fsr.GetInteger() || originalFsrVersion != r_fsrVersion.GetInteger() ) {
		return true;
	}
	if ( originalVolume != s_volume_dB.GetFloat() ) {
		return true;
	}
	return false;
}
