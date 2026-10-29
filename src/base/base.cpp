// base.cpp - String and path slice helpers.
#include "base/base.h"

b32 str_eq_nocase(String a, String b) {
    if (a.len != b.len) return 0;
    for (u32 i = 0; i < a.len; ++i) {
        if (char_lower(a.data[i]) != char_lower(b.data[i])) return 0;
    }
    return 1;
}

s32 str_cmp_nocase(String a, String b) {
    u32 n = MIN(a.len, b.len);
    for (u32 i = 0; i < n; ++i) {
        u8 ca = (u8)char_lower(a.data[i]);
        u8 cb = (u8)char_lower(b.data[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.len == b.len) return 0;
    return a.len < b.len ? -1 : 1;
}

b32 str_starts_with(String s, String prefix) {
    return s.len >= prefix.len && (prefix.len == 0 || memcmp(s.data, prefix.data, prefix.len) == 0);
}

b32 str_starts_with_nocase(String s, String prefix) {
    return s.len >= prefix.len && str_eq_nocase(str_make(s.data, prefix.len), prefix);
}

b32 str_ends_with_nocase(String s, String suffix) {
    return s.len >= suffix.len && str_eq_nocase(str_make(s.data + s.len - suffix.len, suffix.len), suffix);
}

String str_trim(String s) {
    while (s.len && char_is_space(s.data[0])) { ++s.data; --s.len; }
    while (s.len && char_is_space(s.data[s.len - 1])) { --s.len; }
    return s;
}

String str_skip(String s, u32 count) {
    if (count > s.len) count = s.len;
    return str_make(s.data + count, s.len - count);
}

String str_prefix(String s, u32 count) {
    if (count > s.len) count = s.len;
    return str_make(s.data, count);
}

u32 str_find_char(String s, char c, u32 start) {
    if (start >= s.len) return INVALID_INDEX;
    const char* found = (const char*)memchr(s.data + start, (u8)c, s.len - start);
    return found ? (u32)(found - s.data) : INVALID_INDEX;
}

u32 str_find_last_char(String s, char c) {
    for (u32 i = s.len; i > 0; --i) {
        if (s.data[i - 1] == c) return i - 1;
    }
    return INVALID_INDEX;
}

u32 str_find(String s, String needle, u32 start) {
    if (needle.len == 0) return start <= s.len ? start : INVALID_INDEX;
    if (needle.len > s.len) return INVALID_INDEX;
    for (u32 i = start; i + needle.len <= s.len; ++i) {
        if (s.data[i] == needle.data[0] && memcmp(s.data + i, needle.data, needle.len) == 0) return i;
    }
    return INVALID_INDEX;
}

b32 str_contains_char(String s, char c) {
    return str_find_char(s, c, 0) != INVALID_INDEX;
}

b32 str_next_token(String* s, char sep, String* out_token) {
    if (s->data == 0) return 0;
    u32 idx = str_find_char(*s, sep, 0);
    if (idx == INVALID_INDEX) {
        *out_token = *s;
        s->data = 0;
        s->len = 0;
        return 1;
    }
    *out_token = str_make(s->data, idx);
    *s = str_skip(*s, idx + 1);
    return 1;
}

u64 str_hash_nocase(String s) {
    u64 h = 1469598103934665603ull; // FNV-1a
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        if (c == '\\') c = '/';
        h ^= (u8)char_lower(c);
        h *= 1099511628211ull;
    }
    return h;
}

static u32 path_last_sep(String path) {
    for (u32 i = path.len; i > 0; --i) {
        if (char_is_sep(path.data[i - 1])) return i - 1;
    }
    return INVALID_INDEX;
}

String path_file_name(String path) {
    while (path.len && char_is_sep(path.data[path.len - 1])) --path.len;
    u32 idx = path_last_sep(path);
    return idx == INVALID_INDEX ? path : str_skip(path, idx + 1);
}

String path_directory(String path) {
    u32 idx = path_last_sep(path);
    if (idx == INVALID_INDEX) return str_make(path.data, 0);
    if (idx == 0) return str_prefix(path, 1); // root "/"
    if (idx == 2 && path.data[1] == ':') return str_prefix(path, 3); // "C:\"
    return str_prefix(path, idx);
}

String path_extension(String path) {
    String name = path_file_name(path);
    u32 idx = str_find_last_char(name, '.');
    if (idx == INVALID_INDEX || idx == 0) return str_make(name.data + name.len, 0);
    return str_skip(name, idx);
}

String path_stem(String path) {
    String name = path_file_name(path);
    u32 idx = str_find_last_char(name, '.');
    if (idx == INVALID_INDEX || idx == 0) return name;
    return str_prefix(name, idx);
}

b32 path_is_absolute(String path) {
    if (path.len >= 1 && char_is_sep(path.data[0])) return 1;
    if (path.len >= 2 && path.data[1] == ':') return 1;
    return 0;
}
