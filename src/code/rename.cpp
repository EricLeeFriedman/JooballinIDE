// rename.cpp - new-name rules and whole-text renaming.
#include "code/rename.h"
#include "base/text.h"

b32 rename_name_valid(String name, SourceLanguage language) {
    if (!name.data || name.len == 0 || name.len > RENAME_MAX_NAME) return 0;
    if ((u8)(name.data[0] - '0') < 10) return 0;
    b32 ascii = 1;
    for (u32 i = 0; i < name.len; ++i) {
        u8 c = (u8)name.data[i];
        if (c >= 0x80) {
            ascii = 0;
            continue;
        }
        if (!((u8)((c | 32) - 'a') < 26 || c == '_' || (u8)(c - '0') < 10)) return 0;
    }
    if (!ascii && !text_valid_utf8((const u8*)name.data, name.len)) return 0;
    return !symbols_is_keyword(name, language);
}

u32 rename_text(String text, SourceLanguage language, String from, String to, u32* offsets, u32 offset_capacity,
                char* out, u32 out_capacity, u32* out_length, u32* out_count) {
    *out_length = 0;
    *out_count = 0;
    if (from.len > 1 && from.data[0] == '@') {
        ++from.data;
        --from.len;
    }
    b32 truncated = 0;
    u32 count = symbols_find_identifier(text, language, from, offsets, offset_capacity, &truncated);
    if (truncated) return RENAME_TOO_MANY;
    if (count == 0) return RENAME_NONE;
    s64 size = (s64)text.len + ((s64)to.len - (s64)from.len) * (s64)count;
    if (size < 0 || size > (s64)out_capacity) return RENAME_TOO_LARGE;
    u32 at = 0;
    u32 written = 0;
    for (u32 i = 0; i < count; ++i) {
        u32 keep = offsets[i] - at;
        memcpy(out + written, text.data + at, keep);
        written += keep;
        if (to.len) memcpy(out + written, to.data, to.len);
        written += to.len;
        at = offsets[i] + from.len;
    }
    memcpy(out + written, text.data + at, text.len - at);
    written += text.len - at;
    *out_length = written;
    *out_count = count;
    return RENAME_OK;
}
