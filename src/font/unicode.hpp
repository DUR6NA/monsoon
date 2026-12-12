// Compact Unicode property approximations used by text layout: combining
// marks, default-ignorable code points, bidi classes, mirroring, line-break
// classes and a coarse script classification. Tables cover the scripts
// Monsoon renders (Latin, Greek, Cyrillic, CJK, Hebrew, Arabic, Indic, Thai...)
// rather than the whole UCD.
#pragma once

#include "base/types.hpp"

namespace mn::font::uni {

// Combining marks (Mn, Me and Mc) that belong to the preceding base character.
bool is_mark(char32_t cp);
// Generic diacritics (U+0300 block and friends) that should never advance.
bool is_generic_combining(char32_t cp);
// Invisible format/control characters that render as nothing.
bool is_default_ignorable(char32_t cp);
// Emoji skin-tone modifiers, ZWJ, variation selectors and tags: extend a cluster, never rendered.
bool is_cluster_extender(char32_t cp);
bool is_hard_break(char32_t cp);  // LF, CR, VT, FF, NEL, LS, PS

enum class Bidi : u8 { L, R, AL, EN, ES, ET, AN, CS, NSM, BN, B, S, WS, ON };
Bidi bidi_class(char32_t cp);
// Mirrored glyph for RTL runs ("(" <-> ")"), or cp itself.
char32_t bidi_mirror(char32_t cp);

// Line breaking.
bool is_break_space(char32_t cp);       // spaces after which a line may break
bool is_ideographic(char32_t cp);       // breaks allowed on either side
bool no_break_before(char32_t cp);      // closing punctuation, small kana, ...
bool no_break_after(char32_t cp);       // opening punctuation
bool is_hyphen(char32_t cp);            // break after when followed by a letter
bool is_soft_break_after(char32_t cp);  // fallback points inside long tokens (. _ / \ etc.)
bool is_letter_like(char32_t cp);       // letters (not digits/punct/space)
bool is_digit(char32_t cp);

enum class Script : u8 { common, latin, greek, cyrillic, cjk, other };
Script script_of(char32_t cp);

// Self-test: every internal range table is sorted and non-overlapping.
bool tables_valid();

}  // namespace mn::font::uni
