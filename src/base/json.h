// json.h - reading JSON in place (the CMake file API's replies, MSBuild's
// -getProperty output).
//
// A value is a slice of the text it was read from plus its kind; members and
// elements are found by walking that slice, so reading never allocates
// (except to decode a string). Nesting is skipped by counting brackets, not
// by recursion, so hostile text can neither overflow the stack nor make a
// read go past its end: a value that is cut off or malformed is JSON_NONE.
#pragma once

#include "base/arena.h"

enum JsonKind {
    JSON_NONE = 0,    // not a value (malformed or missing)
    JSON_OBJECT,
    JSON_ARRAY,
    JSON_STRING,
    JSON_NUMBER,
    JSON_TRUE,
    JSON_FALSE,
    JSON_NULL,
};

struct JsonValue {
    String text;      // the value's text, from its first byte to its last
    u32    kind;      // JsonKind
};

// The value at the start of `text` (after white space). Returns 0 (kind
// JSON_NONE) when there is none.
b32 json_parse(String text, JsonValue* out);
// The value of the first member of `object` named `name` (an exact match of
// the name as written). Returns 0 when there is none.
b32 json_member(JsonValue object, String name, JsonValue* out);
// The elements of an array one after another: *cursor starts at 0. Returns
// 0 after the last one.
b32 json_next(JsonValue array, u32* cursor, JsonValue* out);
// A string value decoded into `arena` (null terminated). Returns 0 for a
// value that is not a string.
b32 json_string(Arena* arena, JsonValue value, String* out);
// Moves *at past white space.
void json_skip_space(String text, u32* at);
// The string starting at text[*at] == '"', decoded into `arena` (null
// terminated). Leaves *at after the closing quote.
b32 json_decode_string(Arena* arena, String text, u32* at, String* out);
