// json.cpp - reading JSON in place (see json.h).
#include "base/json.h"

static void json_skip_space(String text, u32* at) {
    while (*at < text.len && char_is_space(text.data[*at])) ++*at;
}

static u32 json_hex4(String text, u32 at, b32* ok) {
    u32 value = 0;
    for (u32 i = 0; i < 4; ++i) {
        char c = at + i < text.len ? text.data[at + i] : 0;
        u32 digit = c >= '0' && c <= '9' ? (u32)(c - '0')
                  : c >= 'a' && c <= 'f' ? (u32)(c - 'a' + 10)
                  : c >= 'A' && c <= 'F' ? (u32)(c - 'A' + 10) : 16u;
        if (digit == 16) *ok = 0;
        value = value * 16 + (digit & 15);
    }
    return value;
}

static u32 json_utf8(u32 cp, char* out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

b32 json_decode_string(Arena* arena, String text, u32* at, String* out) {
    if (*at >= text.len || text.data[*at] != '"') return 0;
    u32 start = *at + 1;
    u32 end = start;
    while (end < text.len && text.data[end] != '"') end += text.data[end] == '\\' ? 2 : 1;
    if (end >= text.len) return 0;
    char* buffer = (char*)arena_push(arena, (u64)(end - start) + 1, 1);
    if (!buffer) return 0;
    u32 len = 0;
    b32 ok = 1;
    for (u32 i = start; i < end; ++i) {
        char c = text.data[i];
        if (c != '\\') {
            buffer[len++] = c;
            continue;
        }
        char e = text.data[++i];
        switch (e) {
        case 'n': buffer[len++] = '\n'; break;
        case 't': buffer[len++] = '\t'; break;
        case 'r': buffer[len++] = '\r'; break;
        case 'b': buffer[len++] = '\b'; break;
        case 'f': buffer[len++] = '\f'; break;
        case 'u': {
            u32 cp = json_hex4(text, i + 1, &ok);
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < end && text.data[i + 1] == '\\' && text.data[i + 2] == 'u') {
                u32 low = json_hex4(text, i + 3, &ok);
                if (low >= 0xDC00 && low < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    i += 6;
                }
            }
            // Escapes never grow the text: \uXXXX is six bytes, UTF-8 at most four.
            len += json_utf8(cp, buffer + len);
            break;
        }
        default: buffer[len++] = e; break;   // \" \\ \/
        }
    }
    buffer[len] = 0;
    *out = str_make(buffer, len);
    *at = end + 1;
    return ok;
}

// Skips the value at text[*at] (after white space): its kind, or JSON_NONE
// when it is malformed or cut off. Leaves *at after it.
static u32 json_skip(String text, u32* at) {
    json_skip_space(text, at);
    if (*at >= text.len) return JSON_NONE;
    char c = text.data[*at];
    if (c == '"') {
        u32 i = *at + 1;
        while (i < text.len && text.data[i] != '"') i += text.data[i] == '\\' ? 2 : 1;
        if (i >= text.len) return JSON_NONE;
        *at = i + 1;
        return JSON_STRING;
    }
    if (c == '{' || c == '[') {
        // Brackets are counted, strings skipped: no recursion.
        u32 depth = 0;
        u32 i = *at;
        while (i < text.len) {
            char d = text.data[i];
            if (d == '"') {
                ++i;
                while (i < text.len && text.data[i] != '"') i += text.data[i] == '\\' ? 2 : 1;
                if (i >= text.len) return JSON_NONE;
            } else if (d == '{' || d == '[') {
                ++depth;
            } else if (d == '}' || d == ']') {
                if (depth == 0) return JSON_NONE;
                if (--depth == 0) {
                    *at = i + 1;
                    return c == '{' ? JSON_OBJECT : JSON_ARRAY;
                }
            }
            ++i;
        }
        return JSON_NONE;
    }
    u32 i = *at;
    while (i < text.len && !char_is_space(text.data[i]) && text.data[i] != ',' && text.data[i] != '}' &&
           text.data[i] != ']' && text.data[i] != ':') {
        ++i;
    }
    String word = str_make(text.data + *at, i - *at);
    u32 kind = JSON_NONE;
    if (word == STR("true")) kind = JSON_TRUE;
    else if (word == STR("false")) kind = JSON_FALSE;
    else if (word == STR("null")) kind = JSON_NULL;
    else if (word.len && (word.data[0] == '-' || (word.data[0] >= '0' && word.data[0] <= '9'))) kind = JSON_NUMBER;
    if (kind != JSON_NONE) *at = i;
    return kind;
}

static b32 json_value_at(String text, u32* at, JsonValue* out) {
    json_skip_space(text, at);
    u32 start = *at;
    u32 kind = json_skip(text, at);
    out->kind = kind;
    out->text = kind != JSON_NONE ? str_make(text.data + start, *at - start) : str_make("", 0);
    return kind != JSON_NONE;
}

b32 json_parse(String text, JsonValue* out) {
    u32 at = 0;
    return json_value_at(text, &at, out);
}

b32 json_member(JsonValue object, String name, JsonValue* out) {
    out->kind = JSON_NONE;
    out->text = str_make("", 0);
    String text = object.text;
    if (object.kind != JSON_OBJECT || text.len < 2) return 0;
    text.len -= 1;   // without the closing brace
    u32 at = 1;
    for (;;) {
        json_skip_space(text, &at);
        if (at >= text.len || text.data[at] != '"') return 0;
        u32 key_start = at + 1;
        if (json_skip(text, &at) != JSON_STRING) return 0;
        String key = str_make(text.data + key_start, at - 1 - key_start);
        json_skip_space(text, &at);
        if (at >= text.len || text.data[at] != ':') return 0;
        ++at;
        JsonValue value = {};
        if (!json_value_at(text, &at, &value)) return 0;
        if (key == name) {
            *out = value;
            return 1;
        }
        json_skip_space(text, &at);
        if (at >= text.len || text.data[at] != ',') return 0;
        ++at;
    }
}

b32 json_next(JsonValue array, u32* cursor, JsonValue* out) {
    out->kind = JSON_NONE;
    out->text = str_make("", 0);
    String text = array.text;
    if (array.kind != JSON_ARRAY || text.len < 2) return 0;
    text.len -= 1;   // without the closing bracket
    u32 at = *cursor ? *cursor : 1;
    if (at >= text.len) return 0;
    json_skip_space(text, &at);
    if (at < text.len && text.data[at] == ',') {
        if (*cursor == 0) return 0;
        ++at;
    }
    if (!json_value_at(text, &at, out)) {
        *cursor = text.len;
        return 0;
    }
    *cursor = at;
    return 1;
}

b32 json_string(Arena* arena, JsonValue value, String* out) {
    *out = str_make("", 0);
    if (value.kind != JSON_STRING) return 0;
    u32 at = 0;
    return json_decode_string(arena, value.text, &at, out);
}
