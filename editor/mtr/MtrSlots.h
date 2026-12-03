// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include "MtrText.h"

#include <algorithm>
#include <array>

/*
	The maps of a material as slots, found in its text: where each is named and how to name another.

	  textures/base_wall/lfwall13f3
	  {
	      diffusemap    textures/base_wall/lfwall13f3_d      <- DIFFUSE, a line of the body
	      {
	          blend     bumpmap                              <- NORMAL, the map line of a stage
	          map       addnormals( a_local, heightmap( a_h, 4 ) )
	      }
	      roughnessmap  textures/base_wall/lfwall13f3_gen_r  <- ROUGHNESS
	      parallaxmap   textures/base_wall/lfwall13f3_gen_h 0.03
	  }

	A slot's image is an image program: one name or a call with brackets. What follows it on the
	line (the scale of a parallaxmap) stays where it is when the image is replaced.
	Like MtrText.h the header includes neither the engine's headers nor Qt's.
*/
namespace mtr {

enum slotId_t : int {
	SLOT_DIFFUSE,
	SLOT_NORMAL,
	SLOT_SPECULAR,
	SLOT_ROUGHNESS,
	SLOT_METALNESS,
	SLOT_OCCLUSION,
	SLOT_HEIGHT,
	SLOT_COUNT
};

struct slotName_t {
	const char * id;	 // "diffuse": the console's and the files' name of the slot
	const char * key;	 // the body line that names the map
	const char * blend;	 // the blend of a stage that names it; nullptr: it has no stage
	const char * suffix; // of a generated file: "_gen_r"
};

inline constexpr std::array<slotName_t, SLOT_COUNT> SLOT_NAMES = { { { "diffuse", "diffusemap", "diffusemap", "_gen_d" },
	{ "normal", "bumpmap", "bumpmap", "_gen_local" },
	{ "specular", "specularmap", "specularmap", "_gen_s" },
	{ "roughness", "roughnessmap", nullptr, "_gen_r" },
	{ "metalness", "metalnessmap", nullptr, "_gen_m" },
	{ "ao", "aomap", nullptr, "_gen_ao" },
	{ "height", "parallaxmap", nullptr, "_gen_h" } } };

// -1 when no slot has the id
[[nodiscard]] inline int SlotFromId( std::string_view id ) {
	for ( int i = 0; i < SLOT_COUNT; i++ ) {
		if ( id == SLOT_NAMES[i].id ) {
			return i;
		}
	}
	return -1;
}

struct slot_t {
	bool found = false;
	line_t line;		 // the line whose value names the image
	std::string image;	 // the image program, as written
	size_t imageEnd = 0; // the offset after the image in the text
};

namespace detail {

[[nodiscard]] inline bool SameNoCase( std::string_view a, std::string_view b ) {
	if ( a.size() != b.size() ) {
		return false;
	}
	for ( size_t i = 0; i < a.size(); i++ ) {
		const char x = a[i], y = b[i];
		if ( ( ( x >= 'A' && x <= 'Z' ) ? x + 32 : x ) != ( ( y >= 'A' && y <= 'Z' ) ? y + 32 : y ) ) {
			return false;
		}
	}
	return true;
}

// the length of the image program a value starts with: a name, or a call to its closing bracket
[[nodiscard]] inline size_t ImageLength( std::string_view value ) {
	size_t pos = 0;
	int depth = 0;
	bool called = false;
	while ( pos < value.size() ) {
		const char c = value[pos];
		if ( c == '(' ) {
			depth++;
			called = true;
		} else if ( c == ')' ) {
			depth--;
			if ( depth <= 0 ) {
				return pos + 1;
			}
		} else if ( IsSpace( c ) && depth == 0 ) {
			// "heightmap ( a, 4 )": the bracket may stand apart from the name
			size_t next = pos;
			while ( next < value.size() && IsSpace( value[next] ) ) {
				next++;
			}
			if ( called || next >= value.size() || value[next] != '(' ) {
				return pos;
			}
			pos = next;
			continue;
		}
		pos++;
	}
	return value.size();
}

inline void FillSlot( std::string_view text, const line_t & line, slot_t & slot ) {
	const std::string_view value = Value( text, line );
	const size_t length = ImageLength( value );
	slot.found = true;
	slot.line = line;
	slot.image.assign( value.substr( 0, length ) );
	slot.imageEnd = line.valueBegin + length;
}

} // namespace detail

// The first place of the body that names the slot's map: a line of its key, or a stage of its blend.
[[nodiscard]] inline slot_t FindSlot( std::string_view text, const decl_t & decl, int slotId ) {
	slot_t slot;
	const slotName_t & name = SLOT_NAMES[slotId];
	size_t best = std::string_view::npos;
	if ( const line_t * const line = FindLine( decl.body, name.key ) ) {
		if ( line->valueBegin < line->end ) {
			detail::FillSlot( text, *line, slot );
			best = line->begin;
		}
	}
	if ( name.blend != nullptr ) {
		for ( const block_t & stage : decl.body.blocks ) {
			const line_t * const blend = FindLine( stage, "blend" );
			const line_t * const map = FindLine( stage, "map" );
			if ( blend == nullptr || map == nullptr || map->valueBegin >= map->end || map->begin >= best ) {
				continue;
			}
			if ( detail::SameNoCase( Value( text, *blend ), name.blend ) ) {
				detail::FillSlot( text, *map, slot );
				best = map->begin;
			}
		}
	}
	return slot;
}

// The text with the slot's image replaced, or with a new line of the slot's key first in the body.
[[nodiscard]] inline std::string WithSlotImage( std::string_view text, const decl_t & decl, int slotId, std::string_view image ) {
	const slot_t slot = FindSlot( text, decl, slotId );
	std::string result;
	if ( slot.found ) {
		result.append( text.substr( 0, slot.line.valueBegin ) );
		result.append( image );
		result.append( text.substr( slot.imageEnd ) );
		return result;
	}
	// the line end of the text, so that a file keeps one kind
	const bool crlf = text.find( "\r\n" ) != std::string_view::npos;
	// after what stands on the brace's row: blanks or a comment; before it when the body starts there
	size_t at = decl.body.open + 1;
	size_t rowEnd = at;
	while ( rowEnd < text.size() && ( text[rowEnd] == ' ' || text[rowEnd] == '\t' ) ) {
		rowEnd++;
	}
	if ( text.substr( rowEnd, 2 ) == "//" ) {
		rowEnd = std::min( text.find_first_of( "\r\n", rowEnd ), text.size() );
	}
	const bool rowIsFree = rowEnd >= text.size() || text[rowEnd] == '\n' || text[rowEnd] == '\r';
	if ( rowIsFree ) {
		at = rowEnd;
	}
	const char * const lineEnd = crlf ? "\r\n" : "\n";
	result.append( text.substr( 0, at ) );
	result.append( lineEnd );
	result.push_back( '\t' );
	result.append( SLOT_NAMES[slotId].key );
	result.push_back( '\t' );
	result.append( image );
	if ( !rowIsFree ) {
		result.append( lineEnd );
	}
	result.append( text.substr( at ) );
	return result;
}

// The text without the body line that names the slot; a slot named by a stage stays as it is.
[[nodiscard]] inline std::string WithoutSlotLine( std::string_view text, const decl_t & decl, int slotId ) {
	const line_t * const line = FindLine( decl.body, SLOT_NAMES[slotId].key );
	if ( line == nullptr ) {
		return std::string( text );
	}
	// the whole row when the line is alone on it, with the line end before it
	size_t begin = line->begin;
	while ( begin > 0 && ( text[begin - 1] == ' ' || text[begin - 1] == '\t' ) ) {
		begin--;
	}
	size_t end = line->end;
	while ( end < text.size() && ( text[end] == ' ' || text[end] == '\t' ) ) {
		end++;
	}
	const bool alone = begin > 0 && text[begin - 1] == '\n' && ( end >= text.size() || text[end] == '\n' || text[end] == '\r' );
	if ( alone ) {
		begin--;
		if ( begin > 0 && text[begin - 1] == '\r' ) {
			begin--;
		}
	} else {
		begin = line->begin;
		end = line->end;
	}
	std::string result( text.substr( 0, begin ) );
	result.append( text.substr( end ) );
	return result;
}

} // namespace mtr
