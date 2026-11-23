// rename.h - Rename: the text rules for renaming an identifier.
//
// Renaming is lexical, like Find All References (symbols.h): every
// reference to the old name outside comments, literals and text directives
// becomes the new name, in every file the reference index lists. A new name
// must be an identifier of the file's language that is not a keyword.
//
// rename_text rewrites a whole file's text into a caller's buffer (files that
// are not open, on a background thread); open documents are edited in place
// with symbols_find_identifier and editor_replace_ranges so the change can be
// undone. Neither allocates.
#pragma once

#include "code/symbols.h"

#define RENAME_MAX_NAME 255

// Whether `name` can be the new name: 1 to RENAME_MAX_NAME bytes of letters,
// digits, '_' and well-formed non-ASCII UTF-8, not starting with a digit,
// and not a keyword of `language`.
b32 rename_name_valid(String name, SourceLanguage language);

enum RenameStatus {
    RENAME_OK = 0,      // *out_length bytes written, *out_count references renamed
    RENAME_NONE,        // the text has no reference to `from` (nothing written)
    RENAME_TOO_MANY,    // more references than `offset_capacity`
    RENAME_TOO_LARGE,   // the renamed text does not fit `out_capacity`
};

// Writes `text` to `out` with every reference to `from` replaced by `to`.
// `offsets` is scratch for up to `offset_capacity` references. `out` must not
// overlap `text`. Returns a RenameStatus; nothing is renamed unless RENAME_OK.
u32 rename_text(String text, SourceLanguage language, String from, String to, u32* offsets, u32 offset_capacity,
                char* out, u32 out_capacity, u32* out_length, u32* out_count);
