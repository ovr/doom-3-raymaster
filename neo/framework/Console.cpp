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
#include "../idlib/precompiled.h"
#include "ConsoleHistory.h"
#include "../renderer/ResolutionScale.h"
#include "Common_local.h"
#include "../renderer/Font.h"

#include "../renderer/MonoFont.h"

#define	CON_TEXTSIZE			0x80000
#define	NUM_CON_TIMES			4
#define CONSOLE_FIRSTREPEAT		200
#define CONSOLE_REPEAT			16		// the old rate: it repeated once per drawn frame at 60 Hz

static const int	CON_MIN_LINE_WIDTH		= 40;
static const int	CON_MAX_LINE_WIDTH		= 320;
static const int	CON_DEFAULT_LINE_WIDTH	= 160;		// until the first frame knows the screen
static const int	CON_WHEEL_LINES			= 3;
static const int	CON_CURSOR_BLINK_MSEC	= 530;
static const int	CON_SUGGEST_ROWS		= 10;
static const int	CON_SUGGEST_NAME_CHARS	= 48;
static const int	CON_SUGGEST_VALUE_CHARS	= 24;
static const int	CON_SUGGEST_INFO_CHARS	= 96;
static const int	CON_SUGGEST_INFO_LINES	= 3;

// a cell of the scrollback: a Unicode code point, the colour index above it
static const int	CON_CHAR_MASK			= 0x1FFFFF;
static const int	CON_COLOR_SHIFT			= 24;

static const idVec4	conColorPanel( 0.035f, 0.040f, 0.050f, 0.92f );
static const idVec4	conColorInputBar( 1.0f, 1.0f, 1.0f, 0.045f );
static const idVec4	conColorHairline( 1.0f, 1.0f, 1.0f, 0.09f );
static const idVec4	conColorAccent( 1.0f, 0.58f, 0.16f, 1.0f );
static const idVec4	conColorAccentDim( 1.0f, 0.58f, 0.16f, 0.14f );
static const idVec4	conColorText( 0.82f, 0.84f, 0.87f, 1.0f );
static const idVec4	conColorBright( 1.0f, 1.0f, 1.0f, 1.0f );
static const idVec4	conColorDim( 0.56f, 0.59f, 0.64f, 1.0f );
static const idVec4	conColorGhost( 0.40f, 0.43f, 0.48f, 1.0f );
static const idVec4	conColorCommand( 0.47f, 0.80f, 1.0f, 1.0f );
static const idVec4	conColorValue( 0.62f, 0.87f, 0.55f, 1.0f );
static const idVec4	conColorShadow( 0.0f, 0.0f, 0.0f, 0.85f );
static const idVec4	conColorPopup( 0.07f, 0.08f, 0.10f, 0.97f );
static const idVec4	conColorPopupBorder( 1.0f, 1.0f, 1.0f, 0.16f );
static const idVec4	conColorSelected( 1.0f, 0.58f, 0.16f, 0.22f );
static const idVec4	conColorScrollThumb( 1.0f, 1.0f, 1.0f, 0.28f );

// the colour escapes on a dark panel: index 0 is text printed without one
static const idVec4	conTextColors[10] = {
	conColorText,
	idVec4( 1.00f, 0.38f, 0.34f, 1.0f ),	// S_COLOR_RED
	idVec4( 0.45f, 0.87f, 0.48f, 1.0f ),	// S_COLOR_GREEN
	idVec4( 1.00f, 0.84f, 0.36f, 1.0f ),	// S_COLOR_YELLOW
	idVec4( 0.44f, 0.63f, 1.00f, 1.0f ),	// S_COLOR_BLUE
	idVec4( 0.40f, 0.85f, 0.92f, 1.0f ),	// S_COLOR_CYAN
	idVec4( 1.00f, 0.62f, 0.25f, 1.0f ),	// S_COLOR_ORANGE
	idVec4( 1.00f, 1.00f, 1.00f, 1.0f ),	// S_COLOR_WHITE
	idVec4( 0.56f, 0.58f, 0.62f, 1.0f ),	// S_COLOR_GRAY
	idVec4( 0.30f, 0.31f, 0.34f, 1.0f ),	// S_COLOR_BLACK
};

struct overlayText_t {
	idStr			text;
	justify_t		justify;
	int				time;
};

enum conSuggestKind_t {
	CON_SUGGEST_COMMAND,
	CON_SUGGEST_CVAR,
	CON_SUGGEST_ARGUMENT
};

struct conSuggestion_t {
	idStr				text;			// what the input line becomes
	conSuggestKind_t	kind;
	int					matchStart;		// where the typed text sits in the part that is listed
};

// the console's sizes in screen pixels
struct conMetrics_t {
	int		screenW;
	int		screenH;
	int		cw;				// a font cell
	int		ch;
	int		padX;			// left and right of the text
	int		padY;			// above and below the input line
	int		line;			// a hairline
	int		accent;			// the bar under the console
	int		scrollbar;
};

/*
========================
Con_Metrics
========================
*/
static conMetrics_t Con_Metrics() {
	conMetrics_t m;
	m.screenW = Max( 1, renderSystem->GetWidth() );
	m.screenH = Max( 1, renderSystem->GetHeight() );
	m.cw = monoFont.CellWidth();
	m.ch = monoFont.CellHeight();
	m.padX = m.cw * 2;
	m.padY = Max( 2, m.ch / 3 );
	m.line = Max( 1, ( m.screenH + 540 ) / 1080 );
	m.accent = m.line * 2;
	m.scrollbar = Max( 3, m.cw / 2 );
	return m;
}

/*
========================
Con_NextChar

The next character of UTF-8 text, as a code point. A byte that is not UTF-8 is read in the
system's ANSI code page: file paths and system messages come like that.
========================
*/
static int Con_NextChar( const char * & s ) {
	const byte * p = reinterpret_cast<const byte *>( s );
	const int lead = p[0];
	const int trailing = ( lead >= 0xF8 ) ? 0 : ( lead >= 0xF0 ) ? 3 : ( lead >= 0xE0 ) ? 2 : ( lead >= 0xC2 ) ? 1 : 0;
	if ( trailing > 0 ) {
		int c = lead & ( 0x3F >> trailing );
		int i = 1;
		for ( ; i <= trailing && ( p[i] & 0xC0 ) == 0x80; i++ ) {
			c = ( c << 6 ) | ( p[i] & 0x3F );
		}
		if ( i > trailing ) {
			s += trailing + 1;
			return c;
		}
	}
	s++;
	return ( lead < 0x80 ) ? lead : Sys_AnsiToUnicode( lead );
}

/*
========================
Con_Columns

The number of characters that start in the first maxBytes bytes of the text.
========================
*/
static int Con_Columns( const char * text, int maxBytes = INT_MAX ) {
	int columns = 0;
	for ( const char * s = text; *s != '\0' && s - text < maxBytes; columns++ ) {
		Con_NextChar( s );
	}
	return columns;
}

/*
========================
idConsolePainter

Boxes and text of the fixed-pitch font, placed in whole screen pixels.
========================
*/
class idConsolePainter {
public:
	explicit idConsolePainter( const conMetrics_t & m ) :
		toVirtualX( static_cast<float>( SCREEN_WIDTH ) / m.screenW ),
		toVirtualY( static_cast<float>( SCREEN_HEIGHT ) / m.screenH ),
		cw( m.cw ),
		ch( m.ch ) {
	}

	void Fill( int x, int y, int w, int h, const idVec4 & color ) const {
		if ( w <= 0 || h <= 0 ) {
			return;
		}
		renderSystem->DrawFilled( color, x * toVirtualX, y * toVirtualY, w * toVirtualX, h * toVirtualY );
	}

	void Frame( int x, int y, int w, int h, int thickness, const idVec4 & color ) const {
		Fill( x, y, w, thickness, color );
		Fill( x, y + h - thickness, w, thickness, color );
		Fill( x, y + thickness, thickness, h - thickness * 2, color );
		Fill( x + w - thickness, y + thickness, thickness, h - thickness * 2, color );
	}

	// in the colour the caller set
	void Glyph( int x, int y, int c ) const {
		float s1, t1, s2, t2;
		if ( !monoFont.GlyphTexCoords( c, s1, t1, s2, t2 ) ) {
			return;
		}
		renderSystem->DrawStretchPic( x * toVirtualX, y * toVirtualY, cw * toVirtualX, ch * toVirtualY, s1, t1, s2, t2, monoFont.Material() );
	}

	// UTF-8; returns the x after the text
	int Text( int x, int y, const idVec4 & color, const char * text, int maxChars = INT_MAX ) const {
		renderSystem->SetColor( color );
		for ( int i = 0; i < maxChars && *text != '\0'; i++, x += cw ) {
			Glyph( x, y, Con_NextChar( text ) );
		}
		return x;
	}

private:
	float	toVirtualX;
	float	toVirtualY;
	int		cw;
	int		ch;
};

/*
========================
Con_Describe

What the engine says about a cvar or a command; empty for a name it does not know.
========================
*/
static void Con_Describe( const char * name, idStr & out ) {
	out.Clear();
	if ( const idCVar * cvar = cvarSystem->Find( name ) ) {
		out = cvar->GetDescription();
		out += out.IsEmpty() ? "(" : "  (";
		if ( idStr::Icmp( cvar->GetString(), cvar->GetDefaultString() ) != 0 ) {
			out += va( "now \"%s\", ", cvar->GetString() );
		}
		out += va( "default \"%s\"", cvar->GetDefaultString() );
		if ( cvar->GetMinValue() < cvar->GetMaxValue() ) {
			out += va( ", %g..%g", cvar->GetMinValue(), cvar->GetMaxValue() );
		}
		out += ")";
	} else if ( const char * description = cmdSystem->CommandDescription( name ) ) {
		out = description;
	}
}

/*
========================
Con_WrapText

Breaks at spaces into at most maxLines lines; what does not fit ends in "...".
========================
*/
static void Con_WrapText( const idStr & text, int width, int maxLines, idStrList & lines ) {
	lines.Clear();
	width = Max( 4, width );
	int start = 0;
	while ( start < text.Length() && lines.Num() < maxLines ) {
		int count = Min( width, text.Length() - start );
		if ( start + count < text.Length() ) {
			if ( lines.Num() == maxLines - 1 ) {
				lines.Append( text.Mid( start, width - 3 ) + "..." );
				return;
			}
			for ( int i = count; i > width / 2; i-- ) {
				if ( text[start + i] == ' ' ) {
					count = i;
					break;
				}
			}
		}
		lines.Append( text.Mid( start, count ) );
		start += count;
		while ( start < text.Length() && text[start] == ' ' ) {
			start++;
		}
	}
}

// the console will query the cvar and command systems for
// command completion information

class idConsoleLocal : public idConsole {
public:
	virtual	void		Init();
	virtual void		Shutdown();
	virtual	bool		ProcessEvent( const sysEvent_t * event, bool forceAccept );
	virtual	bool		Active();
	virtual	void		ClearNotifyLines();
	virtual	void		Close();
	virtual	void		Print( const char *text );
	void				BeginFrame() override;
	virtual	void		Draw( bool forceFullScreen );

	virtual void		PrintOverlay( idOverlayHandle &handle, justify_t justify, const char *text, ... );

	virtual idDebugGraph *	CreateGraph( int numItems );
	virtual void			DestroyGraph( idDebugGraph * graph );

	void				Dump( const char *toFile );
	void				Clear();
	void				Input( const char * keys );

private:
	void				KeyDownEvent( int key );

	void				Linefeed();
	void				PutChar( int c );
	void				SetLineWidth( int width );

	void				ScrollLines( int lines );
	void				PageUp();
	void				PageDown();
	void				Top();
	void				Bottom();

	void				SetHistoryLine( const idStr & line );

	static void			SuggestCommand( const char * s );
	static void			SuggestCvar( const char * s );
	static void			SuggestArgument( const char * s );
	void				AddNameSuggestion( const char * name, conSuggestKind_t kind );
	void				BuildSuggestions();
	void				RefreshSuggestions();
	bool				SuggestionsVisible() const { return !suggestHidden && suggestions.Num() > 0; }
	void				SelectSuggestion( int delta );
	void				AcceptSuggestion();

	void				DrawLine( const idConsolePainter & p, int left, int y, const int * line, const idVec4 * forceColor ) const;
	void				DrawInput( const idConsolePainter & p, const conMetrics_t & m, int inputTop );
	void				DrawSuggestions( const idConsolePainter & p, const conMetrics_t & m, int inputTop, int panelBottom ) const;
	void				DrawNotify();
	void				DrawSolidConsole( float frac );

	void				Scroll();
	void				SetDisplayFraction( float frac );
	void				UpdateDisplayFraction();

	void				DrawTextLeftAlign( float x, float &y, const char *text, ... );
	void				DrawTextRightAlign( float x, float &y, const char *text, ... );

	float				DrawFPS( float y );
	float				DrawMemoryUsage( float y );

	void				DrawOverlayText( float & leftY, float & rightY, float & centerY );
	void				DrawDebugGraphs();

	//============================

	// allow these constants to be adjusted for HMD
	int					LOCALSAFE_LEFT;
	int					LOCALSAFE_RIGHT;
	int					LOCALSAFE_TOP;
	int					LOCALSAFE_BOTTOM;
	int					LOCALSAFE_WIDTH;
	int					LOCALSAFE_HEIGHT;
	int					LINE_WIDTH;
	int					TOTAL_LINES;

	bool				keyCatching;

	int					text[CON_TEXTSIZE];
	int					current;		// line where next message will be printed
	int					x;				// offset in current line for next print
	int					display;		// bottom of console displays this line
	int					lastKeyEvent;	// time of last key event for scroll delay
	int					nextKeyEvent;	// keyboard repeat rate

	float				displayFrac;	// approaches finalFrac at con_speed
	float				finalFrac;		// 0.0 to 1.0 lines of console to display
	int					fracTime;		// time of last displayFrac update

	int					visibleRows;	// rows of the scrollback the last draw had room for

	int					times[NUM_CON_TIMES];	// cls.realtime time the line was generated
									// for transparent notify lines

	idEditField			consoleField;
	int					inputScroll;	// first character of the input line that is drawn
	int					lastInputTime;	// the cursor stays lit right after a key
	bool				englishLayout;	// the keyboard layout was switched for the open console

	// Completion. Built on the main thread between two frames, read by the draw.
	idList< conSuggestion_t >	suggestions;
	idStr				suggestTyped;	// the text the list was built for
	idStr				suggestApplied;	// the input line as the console left it: typed, or a suggestion tried on
	int					suggestShowFrom;// arguments are listed without the command in front
	int					suggestSelected;// -1 until an arrow key picks one
	int					suggestTop;		// first listed row
	bool				suggestHidden;	// escape puts the list away until the text changes

	idList< overlayText_t >	overlayText;
	idList< idDebugGraph *> debugGraphs;

	static idCVar		con_speed;
	static idCVar		con_notifyTime;
	static idCVar		con_noPrint;
	static idCVar		con_font;
	static idCVar		con_fontSize;
	static idCVar		con_englishLayout;
};

static idConsoleLocal localConsole;
idConsole * console = &localConsole;

idCVar idConsoleLocal::con_speed( "con_speed", "3", CVAR_SYSTEM, "speed at which the console moves up and down" );
idCVar idConsoleLocal::con_notifyTime( "con_notifyTime", "3", CVAR_SYSTEM, "time messages are displayed onscreen when console is pulled up" );
#ifdef DEBUG
idCVar idConsoleLocal::con_noPrint( "con_noPrint", "0", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "print on the console but not onscreen when console is pulled up" );
#else
idCVar idConsoleLocal::con_noPrint( "con_noPrint", "1", CVAR_BOOL|CVAR_SYSTEM|CVAR_NOCHEAT, "print on the console but not onscreen when console is pulled up" );
#endif
idCVar idConsoleLocal::con_font( "con_font", "Consolas", CVAR_SYSTEM | CVAR_ARCHIVE, "fixed-pitch system font of the console" );
idCVar idConsoleLocal::con_englishLayout( "con_englishLayout", "1", CVAR_SYSTEM | CVAR_ARCHIVE | CVAR_BOOL, "switch the keyboard to an English layout while the console is open" );
idCVar idConsoleLocal::con_fontSize( "con_fontSize", "18", CVAR_SYSTEM | CVAR_ARCHIVE | CVAR_FLOAT, "height of a console line in pixels of a 1080 lines high screen", 10.0f, 48.0f );


/*
=============================================================================

	Misc stats

=============================================================================
*/

/*
==================
idConsoleLocal::DrawTextLeftAlign
==================
*/
void idConsoleLocal::DrawTextLeftAlign( float x, float &y, const char *text, ... ) {
	char string[MAX_STRING_CHARS];
	va_list argptr;
	va_start( argptr, text );
	idStr::vsnPrintf( string, sizeof( string ), text, argptr );
	va_end( argptr );
	renderSystem->DrawSmallStringExt( x, y + 2, string, colorWhite, true );
	y += SMALLCHAR_HEIGHT + 4;
}

/*
==================
idConsoleLocal::DrawTextRightAlign
==================
*/
void idConsoleLocal::DrawTextRightAlign( float x, float &y, const char *text, ... ) {
	char string[MAX_STRING_CHARS];
	va_list argptr;
	va_start( argptr, text );
	int i = idStr::vsnPrintf( string, sizeof( string ), text, argptr );
	va_end( argptr );
	renderSystem->DrawSmallStringExt( x - i * SMALLCHAR_WIDTH, y + 2, string, colorWhite, true );
	y += SMALLCHAR_HEIGHT + 4;
}




/*
=============================================================================

	Performance overlay (com_showFPS)

	Drawn in real screen pixels (converted to the virtual 640x480 space),
	so it keeps its proportions at any resolution and aspect ratio.

=============================================================================
*/

idCVar com_showFPSScale( "com_showFPSScale", "1", CVAR_SYSTEM | CVAR_ARCHIVE | CVAR_FLOAT, "size of the com_showFPS overlay", 0.5f, 3.0f );

static const int	PERF_GRAPH_FRAMES		= 120;		// frame time history shown in the graph
static const int	PERF_REFRESH_MSEC		= 250;		// how often the numbers are refreshed

static const idVec4	perfColorPanel( 0.02f, 0.02f, 0.03f, 0.72f );
static const idVec4	perfColorGraphBg( 1.0f, 1.0f, 1.0f, 0.05f );
static const idVec4	perfColorSeparator( 1.0f, 1.0f, 1.0f, 0.10f );
static const idVec4	perfColorText( 1.0f, 1.0f, 1.0f, 1.0f );
static const idVec4	perfColorLabel( 0.68f, 0.70f, 0.74f, 1.0f );
static const idVec4	perfColorShadow( 0.0f, 0.0f, 0.0f, 0.55f );
static const idVec4	perfColorBudget( 1.0f, 1.0f, 1.0f, 0.35f );
static const idVec4	perfColorGood( 0.40f, 0.88f, 0.50f, 1.0f );
static const idVec4	perfColorWarn( 1.0f, 0.78f, 0.28f, 1.0f );
static const idVec4	perfColorBad( 1.0f, 0.34f, 0.30f, 1.0f );

/*
========================
idPerfOverlayPainter

Small helper that draws boxes and text with a real font in screen pixels.
========================
*/
class idPerfOverlayPainter {
public:
	void Begin() {
		const float w = (float)Max( 1, renderSystem->GetWidth() );
		const float h = (float)Max( 1, renderSystem->GetHeight() );
		screenWidth = w;
		toVirtualX = SCREEN_WIDTH / w;
		toVirtualY = SCREEN_HEIGHT / h;
		ui = ( h / 1080.0f ) * com_showFPSScale.GetFloat();
		font = renderSystem->RegisterFont( "Arial_Narrow" );
	}

	float	UI( float referencePixels ) const { return referencePixels * ui; }
	float	ScreenWidth() const { return screenWidth; }
	float	ToVirtualY( float y ) const { return y * toVirtualY; }

	void Fill( float x, float y, float w, float h, const idVec4 & color ) const {
		if ( w <= 0.0f || h <= 0.0f ) {
			return;
		}
		renderSystem->DrawFilled( color, x * toVirtualX, y * toVirtualY, w * toVirtualX, h * toVirtualY );
	}

	float TextWidth( const char * text, float size ) const {
		const float scale = size * ui / 48.0f;
		float w = 0.0f;
		for ( const char * c = text; *c != 0; c++ ) {
			w += font->GetGlyphWidth( scale, (unsigned char)*c );
		}
		return w;
	}

	// y is the top of the text line; returns the width of the text
	float Text( float x, float y, float size, const idVec4 & color, const char * text, bool alignRight = false ) const {
		const float width = TextWidth( text, size );
		if ( alignRight ) {
			x -= width;
		}
		const float shadow = Max( 1.0f, idMath::Floor( ui + 0.5f ) );
		DrawString( x + shadow, y + shadow, size, perfColorShadow, text );
		DrawString( x, y, size, color, text );
		return width;
	}

private:
	void DrawString( float x, float y, float size, const idVec4 & color, const char * text ) const {
		const float scale = size * ui / 48.0f;
		const float baseline = idMath::Floor( y + size * ui * 0.82f + 0.5f );
		renderSystem->SetColor( color );
		float penX = x;
		for ( const char * c = text; *c != 0; c++ ) {
			scaledGlyphInfo_t glyph;
			font->GetScaledGlyph( scale, (unsigned char)*c, glyph );
			if ( glyph.material != NULL && glyph.width > 0.0f ) {
				const float gx = idMath::Floor( penX + glyph.left + 0.5f );
				const float gy = baseline - glyph.top;
				renderSystem->DrawStretchPic( gx * toVirtualX, gy * toVirtualY, glyph.width * toVirtualX, glyph.height * toVirtualY,
					glyph.s1, glyph.t1, glyph.s2, glyph.t2, glyph.material );
			}
			penX += glyph.xSkip;
		}
		renderSystem->SetColor( colorWhite );
	}

	idFont *	font;
	float		screenWidth;
	float		toVirtualX;
	float		toVirtualY;
	float		ui;
};

/*
========================
PerfFormatCount

1234567 -> "1 234 567"
========================
*/
static const char * PerfFormatCount( int value ) {
	static char buffers[4][32];
	static int next;
	char * out = buffers[next++ & 3];
	char digits[16];
	idStr::snPrintf( digits, sizeof( digits ), "%d", Max( 0, value ) );
	const int len = idStr::Length( digits );
	int o = 0;
	for ( int i = 0; i < len; i++ ) {
		if ( i > 0 && ( len - i ) % 3 == 0 ) {
			out[o++] = ' ';
		}
		out[o++] = digits[i];
	}
	out[o] = 0;
	return out;
}

/*
========================
PerfStatusColor

ratio = time / frame budget
========================
*/
static const idVec4 & PerfStatusColor( float ratio ) {
	if ( ratio <= 1.05f ) {
		return perfColorGood;
	}
	if ( ratio <= 1.6f ) {
		return perfColorWarn;
	}
	return perfColorBad;
}

enum perfStat_t {
	PERF_FRAME,
	PERF_GAME,
	PERF_FRONTEND,
	PERF_BACKEND,
	PERF_SHADOWS,
	PERF_GPU,
	PERF_SYNC,
	PERF_NUM_STATS
};

/*
==================
idConsoleLocal::DrawFPS
==================
*/
float idConsoleLocal::DrawFPS( float y ) {
	// frame time history, sampled from the main thread frame timing
	static float	frameHistory[PERF_GRAPH_FRAMES];
	static int		frameHistoryCount;
	static uint64	lastFrameStart;

	// accumulated and displayed (averaged) values
	static double	accum[PERF_NUM_STATS];
	static double	accumMax;
	static int		accumFrames;
	static int		lastRefreshTime;
	static float	shown[PERF_NUM_STATS];
	static float	shownMax;

	const frameTiming_t & timing = commonLocal.mainFrameTiming;
	if ( timing.startSyncTime != lastFrameStart ) {
		if ( lastFrameStart != 0 && timing.startSyncTime > lastFrameStart ) {
			const float frameMs = ( timing.startSyncTime - lastFrameStart ) / 1000.0f;
			frameHistory[frameHistoryCount % PERF_GRAPH_FRAMES] = frameMs;
			frameHistoryCount++;

			accum[PERF_FRAME] += frameMs;
			accum[PERF_GAME] += ( timing.finishGameTime - timing.startGameTime ) / 1000.0;
			accum[PERF_FRONTEND] += ( timing.finishDrawTime - timing.finishGameTime ) / 1000.0;
			accum[PERF_BACKEND] += commonLocal.GetRendererBackEndMicroseconds() / 1000.0;
			accum[PERF_SHADOWS] += commonLocal.GetRendererShadowsMicroseconds() / 1000.0;
			accum[PERF_GPU] += commonLocal.GetRendererGPUMicroseconds() / 1000.0;
			accum[PERF_SYNC] += ( timing.finishSyncTime - timing.startSyncTime ) / 1000.0;
			accumMax = Max( accumMax, (double)frameMs );
			accumFrames++;
		}
		lastFrameStart = timing.startSyncTime;
	}

	const int now = Sys_Milliseconds();
	if ( accumFrames > 0 && ( now - lastRefreshTime >= PERF_REFRESH_MSEC || lastRefreshTime == 0 ) ) {
		for ( int i = 0; i < PERF_NUM_STATS; i++ ) {
			shown[i] = (float)( accum[i] / accumFrames );
			accum[i] = 0.0;
		}
		shownMax = (float)accumMax;
		accumMax = 0.0;
		accumFrames = 0;
		lastRefreshTime = now;
	}

	int numDraws = 0;
	int numTris = 0;
	int numShadowTris = 0;
	renderSystem->GetLastFrameDrawStats( numDraws, numTris, numShadowTris );

	// frames no longer wait for a tic, so the budget is the frame rate the loop aims for
	const float targetHz = Max( 1.0f, commonLocal.GetTargetFrameRate() );
	const float budgetMs = 1000.0f / targetHz;

	idPerfOverlayPainter p;
	p.Begin();

	// layout in screen pixels (reference values are for a 1080p screen)
	const float pad = p.UI( 14 );
	const float panelW = p.UI( 270 );
	const float panelX = p.ScreenWidth() - p.UI( 16 ) - panelW;
	const float panelY = p.UI( 16 );
	const float innerX = panelX + pad;
	const float innerW = panelW - pad * 2.0f;
	const float innerR = innerX + innerW;
	const float rowH = p.UI( 21 );
	const float graphH = p.UI( 46 );
	const float lineH = Max( 1.0f, p.UI( 1 ) );

	idStr resolutionText;
	resolutionScale.GetConsoleText( resolutionText );
	const bool showResolution = resolutionText.Icmp( "rs-off" ) != 0;

	// with r_pix 1, the render passes with the most GPU time
	static const int MAX_PASS_ROWS = 3;
	renderPassTiming_t passes[MAX_PASS_ROWS];
	const int numPassRows = renderSystem->GetRenderPassTimings( passes );
	const float passRowH = p.UI( 18 );

	// render interpolation (r_interpolate), when the last frame used it
	renderInterpStats_t interp;
	renderSystem->GetLastFrameInterpStats( interp );
	idStr interpText;
	idStr interpMoreText;
	if ( interp.active ) {
		interpText = va( "%d/%d  snap %d  a %.2f", interp.entities, interp.listed, interp.snapped, interp.alpha );
		if ( interp.attached + interp.lights + interp.skeletons > 0 ) {
			interpMoreText = va( "attached %d  lights %d  skel %d", interp.attached, interp.lights, interp.skeletons );
		}
		if ( interp.lateYaw != 0.0f || interp.latePitch != 0.0f ) {
			interpMoreText += va( "%slate %.1f %.1f", interpMoreText.IsEmpty() ? "" : "  ", interp.lateYaw, interp.latePitch );
		}
	}

	// a line of the render API, e.g. r_d3d12Stats: buffer memory and uploads per frame
	const char * const backendText = renderSystem->GetBackendStats();
	const bool showBackend = backendText[0] != '\0';

	static const int NUM_TIMING_ROWS = 6;
	const int numCountRows = ( showResolution ? 3 : 2 ) + ( interp.active ? 1 : 0 ) + ( interpMoreText.IsEmpty() ? 0 : 1 ) + ( showBackend ? 1 : 0 );
	const float panelH = pad
		+ p.UI( 48 )						// fps header
		+ graphH + p.UI( 6 )				// graph
		+ rowH + p.UI( 10 )					// avg / max line + separator
		+ NUM_TIMING_ROWS * rowH + p.UI( 10 )	// timings + separator
		+ ( numPassRows > 0 ? numPassRows * passRowH + p.UI( 10 ) : 0.0f )	// GPU passes + separator
		+ numCountRows * rowH
		+ pad - p.UI( 4 );

	const idVec4 & frameColor = PerfStatusColor( shown[PERF_FRAME] / budgetMs );

	p.Fill( panelX, panelY, panelW, panelH, perfColorPanel );
	p.Fill( panelX, panelY, panelW, Max( 1.0f, p.UI( 2 ) ), frameColor );

	float cy = panelY + pad;

	// big FPS number + frame time
	const float fps = shown[PERF_FRAME] > 0.0f ? 1000.0f / shown[PERF_FRAME] : 0.0f;
	const float fpsW = p.Text( innerX, cy - p.UI( 4 ), 40, frameColor, va( "%d", idMath::Ftoi( fps + 0.5f ) ) );
	p.Text( innerX + fpsW + p.UI( 6 ), cy + p.UI( 15 ), 16, perfColorLabel, "FPS" );
	p.Text( innerR, cy + p.UI( 1 ), 20, perfColorText, va( "%.2f ms", shown[PERF_FRAME] ), true );
	p.Text( innerR, cy + p.UI( 23 ), 13, perfColorLabel, va( "target %d Hz", idMath::Ftoi( targetHz + 0.5f ) ), true );
	cy += p.UI( 48 );

	// frame time graph, newest frame on the right
	p.Fill( innerX, cy, innerW, graphH, perfColorGraphBg );
	const float graphMaxMs = budgetMs * 2.5f;
	const int numBars = Min( frameHistoryCount, PERF_GRAPH_FRAMES );
	const float barW = innerW / PERF_GRAPH_FRAMES;
	float windowMax = 0.0f;
	for ( int i = 0; i < numBars; i++ ) {
		const float ms = frameHistory[( frameHistoryCount - 1 - i ) % PERF_GRAPH_FRAMES];
		windowMax = Max( windowMax, ms );
		const float h = Max( lineH, graphH * Min( ms / graphMaxMs, 1.0f ) );
		const float bx = innerR - ( i + 1 ) * barW;
		idVec4 graphColor = PerfStatusColor( ms / budgetMs );
		graphColor.w = 0.85f;
		p.Fill( bx, cy + graphH - h, Max( 1.0f, barW - lineH * 0.5f ), h, graphColor );
	}
	const float budgetY = cy + graphH - graphH * ( budgetMs / graphMaxMs );
	p.Fill( innerX, budgetY, innerW, lineH, perfColorBudget );
	cy += graphH + p.UI( 6 );

	p.Text( innerX, cy, 14, perfColorLabel, va( "avg %.2f", shown[PERF_FRAME] ) );
	p.Text( innerX + innerW * 0.34f, cy, 14, shownMax > budgetMs * 1.6f ? perfColorBad : perfColorLabel, va( "max %.1f", shownMax ) );
	p.Text( innerR, cy, 14, windowMax > budgetMs * 1.6f ? perfColorBad : perfColorLabel, va( "graph max %.1f ms", windowMax ), true );
	cy += rowH + p.UI( 4 );

	p.Fill( innerX, cy, innerW, lineH, perfColorSeparator );
	cy += p.UI( 6 );

	// timing breakdown with small bars relative to the frame budget
	struct timingRow_t {
		const char *	label;
		perfStat_t		stat;
	};
	static const timingRow_t rows[NUM_TIMING_ROWS] = {
		{ "Game logic",		PERF_GAME },
		{ "Render front",	PERF_FRONTEND },
		{ "Render back",	PERF_BACKEND },
		{ "Shadows",		PERF_SHADOWS },
		{ "GPU",			PERF_GPU },
		{ "GPU wait",		PERF_SYNC },
	};
	const float barX = innerX + p.UI( 96 );
	const float barMaxW = innerW - p.UI( 96 ) - p.UI( 58 );
	for ( int i = 0; i < NUM_TIMING_ROWS; i++ ) {
		const float ms = shown[rows[i].stat];
		p.Text( innerX, cy, 16, perfColorLabel, rows[i].label );
		p.Fill( barX, cy + p.UI( 8 ), barMaxW, p.UI( 5 ), perfColorGraphBg );
		idVec4 barColor = PerfStatusColor( ms / budgetMs );
		barColor.w = 0.9f;
		p.Fill( barX, cy + p.UI( 8 ), barMaxW * Min( ms / budgetMs, 1.0f ), p.UI( 5 ), barColor );
		p.Text( innerR, cy, 16, perfColorText, va( "%.2f", ms ), true );
		cy += rowH;
	}
	cy += p.UI( 4 );

	p.Fill( innerX, cy, innerW, lineH, perfColorSeparator );
	cy += p.UI( 6 );

	if ( numPassRows > 0 ) {
		for ( int i = 0; i < numPassRows; i++ ) {
			p.Text( innerX, cy, 14, perfColorLabel, va( "GPU  %s", passes[i].name ) );
			p.Text( innerR, cy, 14, perfColorText, va( "%.2f", passes[i].gpuMilliseconds ), true );
			cy += passRowH;
		}
		cy += p.UI( 4 );

		p.Fill( innerX, cy, innerW, lineH, perfColorSeparator );
		cy += p.UI( 6 );
	}

	// scene counters
	p.Text( innerX, cy, 16, perfColorLabel, "Draw calls" );
	p.Text( innerR, cy, 16, perfColorText, PerfFormatCount( numDraws ), true );
	cy += rowH;
	p.Text( innerX, cy, 16, perfColorLabel, "Triangles" );
	p.Text( innerR, cy, 16, perfColorText, va( "%s  (%s shadow)", PerfFormatCount( numTris ), PerfFormatCount( numShadowTris ) ), true );
	cy += rowH;
	if ( showResolution ) {
		p.Text( innerX, cy, 16, perfColorLabel, "Resolution scale" );
		p.Text( innerR, cy, 16, perfColorText, resolutionText.c_str(), true );
		cy += rowH;
	}
	if ( interp.active ) {
		p.Text( innerX, cy, 16, perfColorLabel, "Interpolated" );
		p.Text( innerR, cy, 14, perfColorText, interpText.c_str(), true );
		cy += rowH;
	}
	if ( !interpMoreText.IsEmpty() ) {
		p.Text( innerR, cy, 14, perfColorText, interpMoreText.c_str(), true );
		cy += rowH;
	}
	if ( showBackend ) {
		p.Text( innerX, cy, 16, perfColorLabel, "GPU buffers" );
		p.Text( innerR, cy, 14, perfColorText, backendText, true );
		cy += rowH;
	}

	return p.ToVirtualY( panelY + panelH ) + 8.0f;
}

/*
==================
idConsoleLocal::DrawMemoryUsage
==================
*/
float idConsoleLocal::DrawMemoryUsage( float y ) {
	return y;
}

//=========================================================================

/*
==============
Con_Clear_f
==============
*/
static void Con_Clear_f( const idCmdArgs &args ) {
	localConsole.Clear();
}

/*
==============
Con_Dump_f
==============
*/
static void Con_Dump_f( const idCmdArgs &args ) {
	if ( args.Argc() != 2 ) {
		common->Printf( "usage: conDump <filename>\n" );
		return;
	}

	idStr fileName = args.Argv(1);
	fileName.DefaultFileExtension(".txt");

	common->Printf( "Dumped console text to %s.\n", fileName.c_str() );

	localConsole.Dump( fileName.c_str() );
}

/*
==============
Con_Input_f
==============
*/
static void Con_Input_f( const idCmdArgs &args ) {
	if ( args.Argc() < 2 ) {
		common->Printf( "usage: conInput <text and keys>\n  keys: {tab} {enter} {esc} {up} {down} {left} {right} {home} {end} {del} {backspace} {pgup} {pgdn}\n" );
		return;
	}
	localConsole.Input( args.Args() );
}

/*
==============
idConsoleLocal::Input

Opens the console and feeds it text and {keys} as the keyboard would, so that a script can
drive the input line and the completion.
==============
*/
void idConsoleLocal::Input( const char * keys ) {
	struct namedKey_t {
		const char *	name;
		sysEventType_t	type;
		int				value;
	};
	static const namedKey_t namedKeys[] = {
		{ "{tab}", SE_KEY, K_TAB },				{ "{enter}", SE_KEY, K_ENTER },		{ "{esc}", SE_KEY, K_ESCAPE },
		{ "{up}", SE_KEY, K_UPARROW },			{ "{down}", SE_KEY, K_DOWNARROW },	{ "{left}", SE_KEY, K_LEFTARROW },
		{ "{right}", SE_KEY, K_RIGHTARROW },	{ "{home}", SE_KEY, K_HOME },		{ "{end}", SE_KEY, K_END },
		{ "{del}", SE_KEY, K_DEL },				{ "{pgup}", SE_KEY, K_PGUP },		{ "{pgdn}", SE_KEY, K_PGDN },
		{ "{backspace}", SE_CHAR, K_BACKSPACE },
	};

	if ( !keyCatching ) {
		consoleField.Clear();
		keyCatching = true;
		SetDisplayFraction( 0.5f );
	}
	while ( *keys != '\0' ) {
		sysEvent_t event = {};
		event.evType = SE_NONE;
		event.evValue2 = 1;
		for ( const namedKey_t & named : namedKeys ) {
			const int nameLength = idStr::Length( named.name );
			if ( idStr::Icmpn( keys, named.name, nameLength ) == 0 ) {
				event.evType = named.type;
				event.evValue = named.value;
				keys += nameLength;
				break;
			}
		}
		if ( event.evType == SE_NONE ) {
			event.evType = SE_CHAR;
			event.evValue = Con_NextChar( keys );
		}
		ProcessEvent( &event, true );
	}
}

/*
==============
idConsoleLocal::Init
==============
*/
void idConsoleLocal::Init() {
	keyCatching = false;

	LOCALSAFE_LEFT		= 32;
	LOCALSAFE_RIGHT		= 608;
	LOCALSAFE_TOP		= 24;
	LOCALSAFE_BOTTOM	= 456;
	LOCALSAFE_WIDTH		= LOCALSAFE_RIGHT - LOCALSAFE_LEFT;
	LOCALSAFE_HEIGHT	= LOCALSAFE_BOTTOM - LOCALSAFE_TOP;

	LINE_WIDTH = CON_DEFAULT_LINE_WIDTH;
	TOTAL_LINES = CON_TEXTSIZE / LINE_WIDTH;
	Clear();

	lastKeyEvent = -1;
	nextKeyEvent = CONSOLE_FIRSTREPEAT;

	consoleField.Clear();
	consoleField.SetWidthInChars( MAX_EDIT_LINE - 1 );
	inputScroll = 0;
	lastInputTime = 0;
	englishLayout = false;

	suggestions.Clear();
	suggestTyped.Clear();
	suggestApplied.Clear();
	suggestShowFrom = 0;
	suggestSelected = -1;
	suggestTop = 0;
	suggestHidden = false;

	cmdSystem->AddCommand( "clear", Con_Clear_f, CMD_FL_SYSTEM, "clears the console" );
	cmdSystem->AddCommand( "conDump", Con_Dump_f, CMD_FL_SYSTEM, "dumps the console text to a file" );
	cmdSystem->AddCommand( "conInput", Con_Input_f, CMD_FL_SYSTEM, "opens the console and types text and {keys} into it" );
}

/*
==============
idConsoleLocal::Shutdown
==============
*/
void idConsoleLocal::Shutdown() {
	cmdSystem->RemoveCommand( "clear" );
	cmdSystem->RemoveCommand( "conDump" );
	cmdSystem->RemoveCommand( "conInput" );

	suggestions.Clear();
	debugGraphs.DeleteContents( true );
}

/*
================
idConsoleLocal::Active
================
*/
bool	idConsoleLocal::Active() {
	return keyCatching;
}

/*
================
idConsoleLocal::ClearNotifyLines
================
*/
void	idConsoleLocal::ClearNotifyLines() {
	int		i;

	for ( i = 0 ; i < NUM_CON_TIMES ; i++ ) {
		times[i] = 0;
	}
}

/*
================
idConsoleLocal::Close
================
*/
void	idConsoleLocal::Close() {
	keyCatching = false;
	SetDisplayFraction( 0 );
	displayFrac = 0;	// don't scroll to that point, go immediately
	ClearNotifyLines();
}

/*
================
idConsoleLocal::Clear
================
*/
void idConsoleLocal::Clear() {
	int		i;

	for ( i = 0 ; i < CON_TEXTSIZE ; i++ ) {
		text[i] = ' ';
	}

	Bottom();		// go to end
}

/*
================
idConsoleLocal::Dump

Save the console contents out to a file
================
*/
void idConsoleLocal::Dump( const char *fileName ) {
	int		l, x, i;
	int *	line;
	idFile *f;

	f = fileSystem->OpenFileWrite( fileName );
	if ( !f ) {
		common->Warning( "couldn't open %s", fileName );
		return;
	}

	// skip empty lines
	l = current - TOTAL_LINES + 1;
	if ( l < 0 ) {
		l = 0;
	}
	for ( ; l <= current ; l++ )
	{
		line = text + ( l % TOTAL_LINES ) * LINE_WIDTH;
		for ( x = 0; x < LINE_WIDTH; x++ )
			if ( ( line[x] & CON_CHAR_MASK ) > ' ' )
				break;
		if ( x != LINE_WIDTH )
			break;
	}

	// write the remaining lines, as UTF-8
	idStr out;
	for ( ; l <= current; l++ ) {
		line = text + ( l % TOTAL_LINES ) * LINE_WIDTH;
		for ( x = LINE_WIDTH; x > 0 && ( line[x - 1] & CON_CHAR_MASK ) <= ' '; x-- ) {
		}
		out.Clear();
		for ( i = 0; i < x; i++ ) {
			out.AppendUTF8Char( line[i] & CON_CHAR_MASK );
		}
		out += "\r\n";
		f->Write( out.c_str(), out.Length() );
	}

	fileSystem->CloseFile( f );
}

/*
================
idConsoleLocal::SetLineWidth

Lays the scrollback out again for another number of columns. A line that was wrapped stays in
its pieces.
================
*/
void idConsoleLocal::SetLineWidth( int width ) {
	if ( width == LINE_WIDTH || TOTAL_LINES == 0 ) {
		return;
	}
	const int oldWidth = LINE_WIDTH;
	const int oldTotal = TOTAL_LINES;
	const int oldCurrent = current;
	const int oldX = x;

	int * old = static_cast<int *>( Mem_Alloc( sizeof( text ), TAG_TEMP ) );
	memcpy( old, text, sizeof( text ) );

	LINE_WIDTH = width;
	TOTAL_LINES = CON_TEXTSIZE / LINE_WIDTH;
	current = 0;
	x = 0;
	Clear();

	for ( int l = Max( 0, oldCurrent - oldTotal + 1 ); l <= oldCurrent; l++ ) {
		const int * line = old + ( l % oldTotal ) * oldWidth;
		int length = ( l == oldCurrent ) ? oldX : oldWidth;
		while ( length > 0 && ( line[length - 1] & CON_CHAR_MASK ) <= ' ' ) {
			length--;
		}
		// a full line already moved on to the next one
		for ( int i = 0; i < length; i++ ) {
			PutChar( line[i] );
		}
		if ( l != oldCurrent && !( length > 0 && x == 0 ) ) {
			Linefeed();
		}
	}
	Mem_Free( old );

	Bottom();
	ClearNotifyLines();
}

/*
================
idConsoleLocal::BeginFrame
================
*/
void idConsoleLocal::BeginFrame() {
	// Once per opening: commands are Latin, and the user may still switch back to type other text.
	const bool wantEnglish = keyCatching && con_englishLayout.GetBool();
	if ( wantEnglish != englishLayout ) {
		englishLayout = wantEnglish;
		Sys_ForceEnglishKeyboard( wantEnglish );
	}

	const int screenHeight = renderSystem->GetHeight();
	if ( screenHeight <= 0 ) {
		return;
	}
	const int pixelHeight = Max( 8, idMath::Ftoi( con_fontSize.GetFloat() * screenHeight / 1080.0f + 0.5f ) );
	monoFont.Update( con_font.GetString(), pixelHeight );
	if ( !monoFont.IsReady() ) {
		return;
	}
	const conMetrics_t m = Con_Metrics();
	SetLineWidth( idMath::ClampInt( CON_MIN_LINE_WIDTH, CON_MAX_LINE_WIDTH, ( m.screenW - m.padX * 2 - m.scrollbar ) / m.cw ) );
}

/*
================
idConsoleLocal::ScrollLines

A positive number scrolls towards the newest line.
================
*/
void idConsoleLocal::ScrollLines( int lines ) {
	const int oldest = Max( 0, current - TOTAL_LINES + 1 );
	// the oldest line stops at the top of the view, not at its bottom
	const int top = Min( current, oldest + Max( 0, visibleRows - 1 ) );
	display = idMath::ClampInt( top, current, display + lines );
}

/*
================
idConsoleLocal::PageUp
================
*/
void idConsoleLocal::PageUp() {
	ScrollLines( -2 );
}

/*
================
idConsoleLocal::PageDown
================
*/
void idConsoleLocal::PageDown() {
	ScrollLines( 2 );
}

/*
================
idConsoleLocal::Top
================
*/
void idConsoleLocal::Top() {
	ScrollLines( -TOTAL_LINES );
}

/*
================
idConsoleLocal::Bottom
================
*/
void idConsoleLocal::Bottom() {
	display = current;
}


/*
=============================================================================

COMPLETION

A list of what the typed text can become, built again whenever the text changes: the commands
and cvars with the text in their name, or, after a space, the arguments the command offers.

==============================================================================
*/

/*
================
idConsoleLocal::AddNameSuggestion
================
*/
void idConsoleLocal::AddNameSuggestion( const char * name, conSuggestKind_t kind ) {
	const int matchStart = idStr::FindText( name, suggestTyped.c_str(), false );
	if ( matchStart < 0 ) {
		return;
	}
	conSuggestion_t & suggestion = suggestions.Alloc();
	suggestion.text = name;
	suggestion.kind = kind;
	suggestion.matchStart = matchStart;
}

/*
================
idConsoleLocal::SuggestCommand
================
*/
void idConsoleLocal::SuggestCommand( const char * s ) {
	localConsole.AddNameSuggestion( s, CON_SUGGEST_COMMAND );
}

/*
================
idConsoleLocal::SuggestCvar
================
*/
void idConsoleLocal::SuggestCvar( const char * s ) {
	localConsole.AddNameSuggestion( s, CON_SUGGEST_CVAR );
}

/*
================
idConsoleLocal::SuggestArgument

The argument callbacks hand over whole lines: "map game/mars_city1".
================
*/
void idConsoleLocal::SuggestArgument( const char * s ) {
	const idStr & typed = localConsole.suggestTyped;
	if ( idStr::Icmpn( s, typed.c_str(), typed.Length() ) != 0 || idStr::Length( s ) <= typed.Length() ) {
		return;
	}
	conSuggestion_t & suggestion = localConsole.suggestions.Alloc();
	suggestion.text = s;
	suggestion.kind = CON_SUGGEST_ARGUMENT;
	suggestion.matchStart = 0;
}

/*
================
idConsoleLocal::BuildSuggestions
================
*/
void idConsoleLocal::BuildSuggestions() {
	suggestions.SetNum( 0 );
	suggestShowFrom = 0;
	suggestSelected = -1;
	suggestTop = 0;

	if ( suggestTyped.IsEmpty() ) {
		return;
	}
	const int space = suggestTyped.Find( ' ' );
	if ( space < 0 ) {
		cmdSystem->CommandCompletion( SuggestCommand );
		cvarSystem->CommandCompletion( SuggestCvar );
	} else {
		suggestShowFrom = space + 1;
		cmdSystem->ArgCompletion( suggestTyped.c_str(), SuggestArgument );
		cvarSystem->ArgCompletion( suggestTyped.c_str(), SuggestArgument );
	}
	// names that start with the text come before those that only hold it
	std::sort( suggestions.Ptr(), suggestions.Ptr() + suggestions.Num(), []( const conSuggestion_t & a, const conSuggestion_t & b ) {
		if ( ( a.matchStart == 0 ) != ( b.matchStart == 0 ) ) {
			return a.matchStart == 0;
		}
		return a.text.Icmp( b.text ) < 0;
	} );
}

/*
================
idConsoleLocal::RefreshSuggestions

After every key: builds the list again once the input line is not what the console left there.
================
*/
void idConsoleLocal::RefreshSuggestions() {
	const char * buffer = consoleField.GetBuffer();
	if ( suggestApplied.Cmp( buffer ) == 0 ) {
		return;
	}
	suggestApplied = buffer;
	suggestTyped = buffer;
	suggestHidden = false;
	BuildSuggestions();
}

/*
================
idConsoleLocal::SelectSuggestion

Tries the next or the previous suggestion on in the input line; above the first one the typed
text comes back.
================
*/
void idConsoleLocal::SelectSuggestion( int delta ) {
	int next = suggestSelected + delta;
	if ( next >= suggestions.Num() ) {
		next = 0;
	}
	suggestSelected = Max( -1, next );

	suggestApplied = ( suggestSelected >= 0 ) ? suggestions[suggestSelected].text : suggestTyped;
	consoleField.SetBuffer( suggestApplied.c_str() );

	if ( suggestSelected >= 0 ) {
		suggestTop = idMath::ClampInt( Max( 0, suggestSelected - CON_SUGGEST_ROWS + 1 ), suggestSelected, suggestTop );
	} else {
		suggestTop = 0;
	}
}

/*
================
idConsoleLocal::AcceptSuggestion

Tab: takes the selected suggestion, or the first one.
================
*/
void idConsoleLocal::AcceptSuggestion() {
	if ( !SuggestionsVisible() ) {
		return;
	}
	idStr line = suggestions[Max( 0, suggestSelected )].text;
	// a folder goes on with what is in it
	if ( line.Length() == 0 || line[line.Length() - 1] != '/' ) {
		line += " ";
	}
	consoleField.SetBuffer( line.c_str() );
	RefreshSuggestions();
}

/*
================
idConsoleLocal::SetHistoryLine
================
*/
void idConsoleLocal::SetHistoryLine( const idStr & line ) {
	if ( line.IsEmpty() ) {
		return;
	}
	consoleField.SetBuffer( line.c_str() );
	// no list over a line of the history, so that the arrows keep walking it
	suggestTyped = line;
	suggestApplied = line;
	suggestions.SetNum( 0 );
	suggestShowFrom = 0;
	suggestSelected = -1;
	suggestTop = 0;
	suggestHidden = true;
}


/*
=============================================================================

CONSOLE LINE EDITING

==============================================================================
*/

/*
====================
KeyDownEvent

Handles history and console scrollback
====================
*/
void idConsoleLocal::KeyDownEvent( int key ) {
	const bool ctrlDown = idKeyInput::IsDown( K_LCTRL ) || idKeyInput::IsDown( K_RCTRL );

	// Execute F key bindings
	if ( key >= K_F1 && key <= K_F12 ) {
		idKeyInput::ExecKeyBinding( key );
		return;
	}

	// ctrl-L clears screen
	if ( key == K_L && ctrlDown ) {
		Clear();
		return;
	}

	// enter finishes the line
	if ( key == K_ENTER || key == K_KP_ENTER ) {

		common->Printf ( "]%s\n", consoleField.GetBuffer() );

		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, consoleField.GetBuffer() );	// valid command
		cmdSystem->BufferCommandText( CMD_EXEC_APPEND, "\n" );

		// copy line to history buffer

		if ( consoleField.GetBuffer()[ 0 ] != '\n' && consoleField.GetBuffer()[ 0 ] != '\0' ) {
			consoleHistory.AddToHistory( consoleField.GetBuffer() );
		}

		consoleField.Clear();
		RefreshSuggestions();
		Bottom();

		const bool captureToImage = false;
		common->UpdateScreen( captureToImage );// force an update, because the command
								// may take some time
		return;
	}

	// command completion

	if ( key == K_TAB ) {
		AcceptSuggestion();
		return;
	}

	// escape puts the list away and gives the typed text back
	if ( key == K_ESCAPE && SuggestionsVisible() ) {
		suggestSelected = -1;
		suggestApplied = suggestTyped;
		suggestHidden = true;
		consoleField.SetBuffer( suggestTyped.c_str() );
		return;
	}

	// The arrows walk the list while it is open. Up does so only from inside it: before that it
	// is the history, as ctrl-p and ctrl-n always are.
	if ( SuggestionsVisible() && ( key == K_DOWNARROW || ( key == K_UPARROW && suggestSelected >= 0 ) ) ) {
		SelectSuggestion( key == K_DOWNARROW ? 1 : -1 );
		return;
	}

	if ( key == K_UPARROW || ( key == K_P && ctrlDown ) ) {
		SetHistoryLine( consoleHistory.RetrieveFromHistory( true ) );
		return;
	}

	if ( key == K_DOWNARROW || ( key == K_N && ctrlDown ) ) {
		SetHistoryLine( consoleHistory.RetrieveFromHistory( false ) );
		return;
	}

	// console scrolling
	if ( key == K_PGUP ) {
		PageUp();
		lastKeyEvent = eventLoop->Milliseconds();
		nextKeyEvent = CONSOLE_FIRSTREPEAT;
		return;
	}

	if ( key == K_PGDN ) {
		PageDown();
		lastKeyEvent = eventLoop->Milliseconds();
		nextKeyEvent = CONSOLE_FIRSTREPEAT;
		return;
	}

	if ( key == K_MWHEELUP ) {
		ScrollLines( -CON_WHEEL_LINES );
		return;
	}

	if ( key == K_MWHEELDOWN ) {
		ScrollLines( CON_WHEEL_LINES );
		return;
	}

	// ctrl-home = top of console
	if ( key == K_HOME && ctrlDown ) {
		Top();
		return;
	}

	// ctrl-end = bottom of console
	if ( key == K_END && ctrlDown ) {
		Bottom();
		return;
	}

	// pass to the normal editline routine
	consoleField.KeyDownEvent( key );
}

/*
==============
Scroll
deals with scrolling text because we don't have key repeat
==============
*/
void idConsoleLocal::Scroll( ) {
	// Draw calls this every frame, so the repeat has to be timed
	const int now = eventLoop->Milliseconds();
	if ( lastKeyEvent == -1 || now < lastKeyEvent + nextKeyEvent ) {
		return;
	}
	// console scrolling
	if ( idKeyInput::IsDown( K_PGUP ) ) {
		PageUp();
		lastKeyEvent = now;
		nextKeyEvent = CONSOLE_REPEAT;
		return;
	}

	if ( idKeyInput::IsDown( K_PGDN ) ) {
		PageDown();
		lastKeyEvent = now;
		nextKeyEvent = CONSOLE_REPEAT;
		return;
	}
}

/*
==============
SetDisplayFraction

Causes the console to start opening the desired amount.
==============
*/
void idConsoleLocal::SetDisplayFraction( float frac ) {
	finalFrac = frac;
	fracTime = Sys_Milliseconds();
}

/*
==============
UpdateDisplayFraction

Scrolls the console up or down based on conspeed
==============
*/
void idConsoleLocal::UpdateDisplayFraction() {
	if ( con_speed.GetFloat() <= 0.1f ) {
		fracTime = Sys_Milliseconds();
		displayFrac = finalFrac;
		return;
	}

	// scroll towards the destination height
	if ( finalFrac < displayFrac ) {
		displayFrac -= con_speed.GetFloat() * ( Sys_Milliseconds() - fracTime ) * 0.001f;
		if ( finalFrac > displayFrac ) {
			displayFrac = finalFrac;
		}
		fracTime = Sys_Milliseconds();
	} else if ( finalFrac > displayFrac ) {
		displayFrac += con_speed.GetFloat() * ( Sys_Milliseconds() - fracTime ) * 0.001f;
		if ( finalFrac < displayFrac ) {
			displayFrac = finalFrac;
		}
		fracTime = Sys_Milliseconds();
	}
}

/*
==============
ProcessEvent
==============
*/
bool	idConsoleLocal::ProcessEvent( const sysEvent_t *event, bool forceAccept ) {
	const bool consoleKey = event->evType == SE_KEY && event->evValue == K_GRAVE && com_allowConsole.GetBool();

	// we always catch the console key event
	if ( !forceAccept && consoleKey ) {
		// ignore up events
		if ( event->evValue2 == 0 ) {
			return true;
		}

		// a down event will toggle the destination lines
		if ( keyCatching ) {
			Close();
			Sys_GrabMouseCursor( true );
		} else {
			consoleField.Clear();
			RefreshSuggestions();
			lastInputTime = Sys_Milliseconds();
			keyCatching = true;
			if ( idKeyInput::IsDown( K_LSHIFT ) || idKeyInput::IsDown( K_RSHIFT ) ) {
				// if the shift key is down, don't open the console as much
				SetDisplayFraction( 0.2f );
			} else {
				SetDisplayFraction( 0.5f );
			}
		}
		return true;
	}

	// if we aren't key catching, dump all the other events
	if ( !forceAccept && !keyCatching ) {
		return false;
	}

	// handle key and character events
	if ( event->evType == SE_CHAR ) {
		// never send the console key as a character
		if ( event->evValue != '`' && event->evValue != '~' ) {
			consoleField.CharEvent( event->evValue );
			RefreshSuggestions();
			lastInputTime = Sys_Milliseconds();
		}
		return true;
	}

	if ( event->evType == SE_KEY ) {
		// ignore up key events
		if ( event->evValue2 == 0 ) {
			return true;
		}

		KeyDownEvent( event->evValue );
		RefreshSuggestions();
		lastInputTime = Sys_Milliseconds();
		return true;
	}

	// we don't handle things like mouse, joystick, and network packets
	return false;
}

/*
==============================================================================

PRINTING

==============================================================================
*/

/*
===============
Linefeed
===============
*/
void idConsoleLocal::Linefeed() {
	int		i;

	// mark time for transparent overlay
	if ( current >= 0 ) {
		times[current % NUM_CON_TIMES] = Sys_Milliseconds();
	}

	x = 0;
	if ( display == current ) {
		display++;
	}
	current++;
	for ( i = 0; i < LINE_WIDTH; i++ ) {
		int offset = ( (unsigned int)current % TOTAL_LINES ) * LINE_WIDTH + i;
		text[offset] = ' ';
	}
}

/*
===============
PutChar

A character with its colour above it, at the cursor.
===============
*/
void idConsoleLocal::PutChar( int c ) {
	text[( current % TOTAL_LINES ) * LINE_WIDTH + x] = c;
	x++;
	if ( x >= LINE_WIDTH ) {
		Linefeed();
	}
}


/*
================
Print

Handles cursor positioning, line wrapping, etc
================
*/
void idConsoleLocal::Print( const char *txt ) {
	int		y;
	int		c, l;
	int		color;

	if ( TOTAL_LINES == 0 ) {
		// not yet initialized
		return;
	}

	color = idStr::ColorIndex( C_COLOR_DEFAULT );

	while ( (c = *(const unsigned char*)txt) != 0 ) {
		if ( idStr::IsColor( txt ) ) {
			color = idStr::ColorIndex( *(txt+1) );
			txt += 2;
			continue;
		}

		y = current % TOTAL_LINES;

		// if we are about to print a new word, check to see
		// if we should wrap to the new line
		if ( c > ' ' && ( x == 0 || ( text[y*LINE_WIDTH+x-1] & CON_CHAR_MASK ) <= ' ' ) ) {
			// count word length in characters: the text is UTF-8
			l = 0;
			for ( const unsigned char * word = (const unsigned char *)txt; *word > ' ' && l < LINE_WIDTH; word++ ) {
				if ( ( *word & 0xC0 ) != 0x80 ) {
					l++;
				}
			}

			// word wrap
			if (l != LINE_WIDTH && (x + l >= LINE_WIDTH) ) {
				Linefeed();
			}
		}

		c = Con_NextChar( txt );

		switch( c ) {
			case '\n':
				Linefeed ();
				break;
			case '\t':
				do {
					PutChar( ( color << CON_COLOR_SHIFT ) | ' ' );
				} while ( x & 3 );
				break;
			case '\r':
				x = 0;
				break;
			default:	// display character and advance
				PutChar( ( color << CON_COLOR_SHIFT ) | ( c & CON_CHAR_MASK ) );
				break;
		}
	}


	// mark time for transparent overlay
	if ( current >= 0 ) {
		times[current % NUM_CON_TIMES] = Sys_Milliseconds();
	}
}


/*
==============================================================================

DRAWING

In screen pixels, with the font rasterized for the height of the screen: sharp at any resolution.

==============================================================================
*/

/*
================
DrawLine

One line of the scrollback, in its own colours or in the one given.
================
*/
void idConsoleLocal::DrawLine( const idConsolePainter & p, int left, int y, const int * line, const idVec4 * forceColor ) const {
	const int cellWidth = monoFont.CellWidth();
	int currentColor = -1;
	if ( forceColor != nullptr ) {
		renderSystem->SetColor( *forceColor );
	}
	for ( int col = 0; col < LINE_WIDTH; col++, left += cellWidth ) {
		const int c = line[col] & CON_CHAR_MASK;
		if ( c <= ' ' ) {
			continue;
		}
		const int color = ( line[col] >> CON_COLOR_SHIFT ) & 15;
		if ( forceColor == nullptr && color != currentColor ) {
			currentColor = color;
			renderSystem->SetColor( color < 10 ? conTextColors[color] : conColorText );
		}
		p.Glyph( left, y, c );
	}
}

/*
================
DrawInput

The prompt, the edit line with its cursor, and in grey what Tab would add.
================
*/
void idConsoleLocal::DrawInput( const idConsolePainter & p, const conMetrics_t & m, int inputTop ) {
	const int y = inputTop + m.padY;
	const int textX = m.padX + m.cw * 2;
	const char * buffer = consoleField.GetBuffer();
	const int bytes = idStr::Length( buffer );
	const int cursorByte = idMath::ClampInt( 0, bytes, consoleField.GetCursor() );

	// the buffer is UTF-8 and the cursor a byte in it: the columns are characters
	int chars[MAX_EDIT_LINE];
	int length = 0;
	int cursor = 0;
	for ( const char * s = buffer; *s != '\0'; length++ ) {
		if ( s - buffer < cursorByte ) {
			cursor = length + 1;
		}
		chars[length] = Con_NextChar( s );
	}

	p.Text( m.padX, y, conColorAccent, ">" );

	// keep the cursor in view
	const int inputCols = Max( 8, ( m.screenW - m.padX - textX ) / m.cw - 1 );
	if ( cursor < inputScroll || length < inputCols ) {
		inputScroll = ( length < inputCols ) ? 0 : cursor;
	}
	if ( cursor >= inputScroll + inputCols ) {
		inputScroll = cursor - inputCols + 1;
	}
	const int end = Min( length, inputScroll + inputCols );

	// the name turns white once it is one the engine knows
	int nameBytes = idStr::FindChar( buffer, ' ' );
	if ( nameBytes < 0 ) {
		nameBytes = bytes;
	}
	const idStr name( buffer, 0, nameBytes );
	const int nameLength = Con_Columns( name.c_str() );
	const bool known = nameLength > 0 && ( cvarSystem->Find( name.c_str() ) != nullptr || cmdSystem->CommandDescription( name.c_str() ) != nullptr );

	int penX = textX;
	for ( int i = inputScroll; i < end; i++, penX += m.cw ) {
		if ( i == inputScroll || i == nameLength ) {
			renderSystem->SetColor( ( known && i < nameLength ) ? conColorBright : conColorText );
		}
		p.Glyph( penX, y, chars[i] );
	}

	if ( cursor == length && SuggestionsVisible() ) {
		const idStr & suggestion = suggestions[Max( 0, suggestSelected )].text;
		if ( suggestion.Length() > bytes && idStr::Icmpn( suggestion.c_str(), buffer, bytes ) == 0 ) {
			penX = p.Text( penX, y, conColorGhost, suggestion.c_str() + bytes, inputCols - ( length - inputScroll ) );
		}
	}

	// the version, while the line leaves it room
	const idStr version = va( "%s.%i.%i", ENGINE_VERSION, BUILD_NUMBER, BUILD_NUMBER_MINOR );
	const int versionX = m.screenW - m.padX - m.scrollbar - version.Length() * m.cw;
	if ( penX + m.cw * 2 < versionX ) {
		p.Text( versionX, y, conColorGhost, version.c_str() );
	}

	if ( ( ( ( Sys_Milliseconds() - lastInputTime ) / CON_CURSOR_BLINK_MSEC ) & 1 ) == 0 ) {
		const int cursorX = textX + ( cursor - inputScroll ) * m.cw;
		if ( idKeyInput::GetOverstrikeMode() ) {
			p.Fill( cursorX, y, m.cw, m.ch, idVec4( conColorAccent.x, conColorAccent.y, conColorAccent.z, 0.55f ) );
		} else {
			p.Fill( cursorX, y, Max( m.line, m.cw / 6 ), m.ch, conColorAccent );
		}
	}
}

/*
================
DrawSuggestions

The list under the word that is typed, and below it what the engine says about the selected
name, or about the command whose arguments are listed. A known name alone gets the text only.
================
*/
void idConsoleLocal::DrawSuggestions( const idConsolePainter & p, const conMetrics_t & m, int inputTop, int panelBottom ) const {
	if ( suggestHidden || suggestTyped.IsEmpty() ) {
		return;
	}
	const int num = suggestions.Num();
	const bool arguments = suggestShowFrom > 0;

	idStr subject;
	if ( arguments ) {
		subject = suggestTyped.Left( suggestShowFrom - 1 );
	} else if ( num > 0 ) {
		subject = suggestions[Max( 0, suggestSelected )].text;
	}
	idStr info;
	Con_Describe( subject.c_str(), info );
	if ( num == 0 && info.IsEmpty() ) {
		return;
	}

	const int rows = Min( num, CON_SUGGEST_ROWS );
	const int typedBytes = suggestTyped.Length() - suggestShowFrom;
	const int maxChars = Max( 16, ( m.screenW - m.padX * 2 ) / m.cw - 2 );

	int nameChars = 0;
	for ( int i = 0; i < num; i++ ) {
		nameChars = Max( nameChars, Con_Columns( suggestions[i].text.c_str() + Min( suggestShowFrom, suggestions[i].text.Length() ) ) );
	}
	nameChars = Min( nameChars, CON_SUGGEST_NAME_CHARS );

	const idStr counter = ( num > rows ) ? va( "%d/%d", Max( 0, suggestSelected ) + 1, num ) : "";
	const int counterChars = counter.IsEmpty() ? 0 : counter.Length() + 2;
	const int rowChars = ( num == 0 ) ? 0 : ( arguments ? nameChars : nameChars + 2 + CON_SUGGEST_VALUE_CHARS );
	const int innerChars = Min( maxChars, Max( rowChars, Min( info.Length(), CON_SUGGEST_INFO_CHARS ) + counterChars ) );

	idStrList infoLines;
	Con_WrapText( info, innerChars - counterChars, CON_SUGGEST_INFO_LINES, infoLines );
	const int footerLines = Max( infoLines.Num(), counter.IsEmpty() ? 0 : 1 );

	const int rowPad = Max( 1, m.ch / 8 );
	const int rowHeight = m.ch + rowPad * 2;
	const int footerHeight = ( footerLines > 0 ) ? footerLines * m.ch + rowPad * 4 : 0;
	const int boxWidth = ( innerChars + 2 ) * m.cw;
	const int boxHeight = rows * rowHeight + footerHeight + m.line * 2;

	// under the console, or over the input line when the console leaves no room there
	const int boxX = idMath::ClampInt( 0, Max( 0, m.screenW - boxWidth ), m.padX + m.cw * ( 1 + Con_Columns( suggestTyped.c_str(), suggestShowFrom ) - inputScroll ) );
	int boxY = panelBottom + m.line * 2;
	if ( boxY + boxHeight > m.screenH ) {
		boxY = Max( 0, inputTop - boxHeight - m.line * 2 );
	}

	p.Fill( boxX, boxY, boxWidth, boxHeight, conColorPopup );
	p.Frame( boxX, boxY, boxWidth, boxHeight, m.line, conColorPopupBorder );

	const int textX = boxX + m.cw;
	int y = boxY + m.line;
	for ( int row = 0; row < rows; row++, y += rowHeight ) {
		const int index = suggestTop + row;
		if ( index >= num ) {
			break;
		}
		const conSuggestion_t & suggestion = suggestions[index];
		if ( index == suggestSelected ) {
			p.Fill( boxX + m.line, y, boxWidth - m.line * 2, rowHeight, conColorSelected );
			p.Fill( boxX + m.line, y, m.accent, rowHeight, conColorAccent );
		}

		// the name, with the typed part in white
		const char * shown = suggestion.text.c_str() + Min( suggestShowFrom, suggestion.text.Length() );
		const int shownChars = Con_Columns( shown );
		const idVec4 & nameColor = ( suggestion.kind == CON_SUGGEST_COMMAND ) ? conColorCommand : conColorText;
		const int drawChars = Min( shownChars, Min( nameChars, innerChars ) );
		const char * s = shown;
		for ( int i = 0; i < drawChars; i++ ) {
			const int at = static_cast<int>( s - shown );
			const bool typed = at >= suggestion.matchStart && at < suggestion.matchStart + typedBytes;
			const bool cut = shownChars > drawChars && i >= drawChars - 2;
			const int c = Con_NextChar( s );
			renderSystem->SetColor( typed ? conColorBright : nameColor );
			p.Glyph( textX + i * m.cw, y + rowPad, cut ? '.' : c );
		}

		// a cvar's value, in green once it is not the default
		if ( suggestion.kind == CON_SUGGEST_CVAR && nameChars + 2 < innerChars ) {
			if ( const idCVar * cvar = cvarSystem->Find( suggestion.text.c_str() ) ) {
				idStr value = cvar->GetString();
				const int valueChars = Min( CON_SUGGEST_VALUE_CHARS, innerChars - nameChars - 2 );
				if ( value.Length() > valueChars ) {
					value = value.Left( Max( 0, valueChars - 2 ) ) + "..";
				}
				const bool changed = idStr::Icmp( cvar->GetString(), cvar->GetDefaultString() ) != 0;
				p.Text( textX + ( nameChars + 2 ) * m.cw, y + rowPad, changed ? conColorValue : conColorDim, value.c_str() );
			}
		}
	}

	if ( num > rows ) {
		const int track = rows * rowHeight;
		const int thumb = Max( m.ch / 2, track * rows / num );
		const int thumbWidth = Max( 2, m.cw / 4 );
		p.Fill( boxX + boxWidth - m.line - thumbWidth, boxY + m.line + ( track - thumb ) * suggestTop / ( num - rows ), thumbWidth, thumb, conColorScrollThumb );
	}

	if ( footerLines > 0 ) {
		if ( rows > 0 ) {
			p.Fill( boxX + m.line, y, boxWidth - m.line * 2, m.line, conColorHairline );
		}
		y += rowPad * 2;
		if ( !counter.IsEmpty() ) {
			p.Text( boxX + boxWidth - ( counter.Length() + 1 ) * m.cw, y, conColorGhost, counter.c_str() );
		}
		for ( int i = 0; i < infoLines.Num(); i++, y += m.ch ) {
			p.Text( textX, y, conColorDim, infoLines[i].c_str() );
		}
	}
}

/*
================
DrawNotify

Draws the last few lines of output transparently over the game top
================
*/
void idConsoleLocal::DrawNotify() {
	if ( con_noPrint.GetBool() || !monoFont.IsReady() ) {
		return;
	}
	const conMetrics_t m = Con_Metrics();
	const idConsolePainter p( m );

	int y = m.padY;
	for ( int i = current - NUM_CON_TIMES + 1; i <= current; i++ ) {
		if ( i < 0 ) {
			continue;
		}
		const int time = times[i % NUM_CON_TIMES];
		if ( time == 0 || Sys_Milliseconds() - time > con_notifyTime.GetFloat() * 1000 ) {
			continue;
		}
		const int * line = text + ( i % TOTAL_LINES ) * LINE_WIDTH;
		DrawLine( p, m.padX + m.line, y + m.line, line, &conColorShadow );
		DrawLine( p, m.padX, y, line, nullptr );
		y += m.ch;
	}

	renderSystem->SetColor( colorWhite );
}

/*
================
DrawSolidConsole

Draws the console with the solid background
================
*/
void idConsoleLocal::DrawSolidConsole( float frac ) {
	if ( !monoFont.IsReady() ) {
		return;
	}
	const conMetrics_t m = Con_Metrics();
	const idConsolePainter p( m );

	const int panelBottom = Min( m.screenH, idMath::Ftoi( m.screenH * frac ) );
	if ( panelBottom <= 0 ) {
		return;
	}
	const int inputHeight = m.ch + m.padY * 2;
	const int inputTop = panelBottom - m.accent - inputHeight;

	p.Fill( 0, 0, m.screenW, panelBottom - m.accent, conColorPanel );
	p.Fill( 0, panelBottom - m.accent, m.screenW, m.accent, conColorAccent );
	p.Fill( 0, inputTop, m.screenW, inputHeight, conColorInputBar );
	p.Fill( 0, inputTop, m.screenW, m.line, conColorHairline );

	// the scrollback, from the bottom up
	const int textBottom = inputTop - m.padY;
	int rows = Max( 0, textBottom / m.ch );
	visibleRows = rows;
	int y = textBottom - m.ch;

	if ( display != current && rows > 0 ) {
		// a strip instead of the last row says that newer lines are below
		const idStr below = va( "%d newer lines below  -  PgDn, Ctrl+End", current - display );
		p.Fill( 0, y, m.screenW, m.ch, conColorAccentDim );
		p.Text( m.padX, y, conColorAccent, below.c_str() );
		y -= m.ch;
		rows--;
	}

	int row = display;
	if ( x == 0 && row == current ) {
		// the line the next print starts is still empty
		row--;
	}
	for ( int i = 0; i < rows && row >= 0 && current - row < TOTAL_LINES; i++, y -= m.ch, row-- ) {
		DrawLine( p, m.padX, y, text + ( row % TOTAL_LINES ) * LINE_WIDTH, nullptr );
	}

	const int totalLines = Min( current + 1, TOTAL_LINES );
	if ( totalLines > visibleRows && visibleRows > 0 && inputTop > 0 ) {
		const int thumb = Max( m.ch, inputTop * visibleRows / totalLines );
		const float fromTop = 1.0f - idMath::ClampFloat( 0.0f, 1.0f, static_cast<float>( current - display ) / ( totalLines - visibleRows ) );
		p.Fill( m.screenW - m.scrollbar, idMath::Ftoi( ( inputTop - thumb ) * fromTop ), m.scrollbar, thumb, conColorScrollThumb );
	}

	// draw the input prompt, user text, and cursor if desired
	DrawInput( p, m, inputTop );
	DrawSuggestions( p, m, inputTop, panelBottom );

	renderSystem->SetColor( colorWhite );
}


/*
==============
Draw

ForceFullScreen is used by the editor
==============
*/
void idConsoleLocal::Draw( bool forceFullScreen ) {
	if ( forceFullScreen ) {
		// if we are forced full screen because of a disconnect,
		// we want the console closed when we go back to a session state
		Close();
		// we are however catching keyboard input
		keyCatching = true;
	}

	Scroll();

	UpdateDisplayFraction();

	if ( forceFullScreen ) {
		DrawSolidConsole( 1.0f );
	} else if ( displayFrac ) {
		DrawSolidConsole( displayFrac );
	} else {
		// only draw the notify lines if the developer cvar is set,
		// or we are a debug build
		if ( !con_noPrint.GetBool() ) {
			DrawNotify();
		}
	}

	float lefty = LOCALSAFE_TOP;
	float righty = LOCALSAFE_TOP;
	float centery = LOCALSAFE_TOP;
	if ( com_showFPS.GetBool() ) {
		righty = DrawFPS( righty );
	}
	if ( com_showMemoryUsage.GetBool() ) {
		righty = DrawMemoryUsage( righty );
	}
	DrawOverlayText( lefty, righty, centery );
	DrawDebugGraphs();
}


/*
========================
idConsoleLocal::PrintOverlay 
========================
*/
void idConsoleLocal::PrintOverlay( idOverlayHandle &handle, justify_t justify, const char *text, ... ) {
	if ( handle.index >= 0 && handle.index < overlayText.Num() ) {
		if ( overlayText[handle.index].time == handle.time ) {
			return;
		}
	}

	char string[MAX_PRINT_MSG];
	va_list argptr;
	va_start( argptr, text );
	idStr::vsnPrintf( string, sizeof( string ), text, argptr );
	va_end( argptr );

	overlayText_t &overlay = overlayText.Alloc();
	overlay.text = string;
	overlay.justify = justify;
	overlay.time = Sys_Milliseconds();

	handle.index = overlayText.Num() - 1;
	handle.time = overlay.time;
}

/*
========================
idConsoleLocal::DrawOverlayText
========================
*/
void idConsoleLocal::DrawOverlayText( float & leftY, float & rightY, float & centerY ) {
	for ( int i = 0; i < overlayText.Num(); i++ ) {
		const idStr & text = overlayText[i].text;

		int maxWidth = 0;
		int numLines = 0;
		for ( int j = 0; j < text.Length(); j++ ) {
			int width = 1;
			for (; j < text.Length() && text[j] != '\n'; j++ ) {
				width++;
			}
			numLines++;
			if ( width > maxWidth ) {
				maxWidth = width;
			}
		}

		idVec4 bgColor( 0.0f, 0.0f, 0.0f, 0.75f );

		const float width = maxWidth * SMALLCHAR_WIDTH;
		const float height = numLines * ( SMALLCHAR_HEIGHT + 4 );
		const float bgAdjust = - 0.5f * SMALLCHAR_WIDTH;
		if ( overlayText[i].justify == JUSTIFY_LEFT ) {
			renderSystem->DrawFilled( bgColor, LOCALSAFE_LEFT + bgAdjust, leftY, width, height );
		} else if ( overlayText[i].justify == JUSTIFY_RIGHT ) {
			renderSystem->DrawFilled( bgColor, LOCALSAFE_RIGHT - width + bgAdjust, rightY, width, height );
		} else if ( overlayText[i].justify == JUSTIFY_CENTER_LEFT || overlayText[i].justify == JUSTIFY_CENTER_RIGHT ) {
			renderSystem->DrawFilled( bgColor, LOCALSAFE_LEFT + ( LOCALSAFE_WIDTH - width + bgAdjust ) * 0.5f, centerY, width, height );
		} else {
			assert( false );
		}

		idStr singleLine;
		for ( int j = 0; j < text.Length(); j += singleLine.Length() + 1 ) {
			singleLine = "";
			for ( int k = j; k < text.Length() && text[k] != '\n'; k++ ) {
				singleLine.Append( text[k] );
			}
			if ( overlayText[i].justify == JUSTIFY_LEFT ) {
				DrawTextLeftAlign( LOCALSAFE_LEFT, leftY, "%s", singleLine.c_str() );
			} else if ( overlayText[i].justify == JUSTIFY_RIGHT ) {
				DrawTextRightAlign( LOCALSAFE_RIGHT, rightY, "%s", singleLine.c_str() );
			} else if ( overlayText[i].justify == JUSTIFY_CENTER_LEFT ) {
				DrawTextLeftAlign( LOCALSAFE_LEFT + ( LOCALSAFE_WIDTH - width ) * 0.5f, centerY, "%s", singleLine.c_str() );
			} else if ( overlayText[i].justify == JUSTIFY_CENTER_RIGHT ) {
				DrawTextRightAlign( LOCALSAFE_LEFT + ( LOCALSAFE_WIDTH + width ) * 0.5f, centerY, "%s", singleLine.c_str() );
			} else {
				assert( false );
			}
		}
	}
	overlayText.SetNum( 0 );
}

/*
========================
idConsoleLocal::CreateGraph
========================
*/
idDebugGraph * idConsoleLocal::CreateGraph( int numItems ) {
	idDebugGraph * graph = new (TAG_SYSTEM) idDebugGraph( numItems );
	debugGraphs.Append( graph );
	return graph;
}

/*
========================
idConsoleLocal::DestroyGraph
========================
*/
void idConsoleLocal::DestroyGraph( idDebugGraph * graph ) {
	debugGraphs.Remove( graph );
	delete graph;
}

/*
========================
idConsoleLocal::DrawDebugGraphs 
========================
*/
void idConsoleLocal::DrawDebugGraphs() {
	for ( int i = 0; i < debugGraphs.Num(); i++ ) {
		debugGraphs[i]->Render( renderSystem );
	}
}