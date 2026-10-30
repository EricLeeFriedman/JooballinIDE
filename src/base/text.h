// text.h - text decoding helpers.
#pragma once

#include "base/arena.h"

// Interprets raw file bytes and returns UTF-8 text without a BOM.
// UTF-8 (with or without BOM) is returned zero-copy as a slice of `raw`.
// UTF-16 LE/BE (detected by BOM) is converted into `arena`.
String text_decode_to_utf8(Arena* arena, String raw);

// Whether `s` is well-formed UTF-8 (no overlong forms or surrogates).
b32 text_valid_utf8(const u8* s, u32 length);
