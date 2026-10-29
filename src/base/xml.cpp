// xml.cpp - XML pull parser implementation.
#include "base/xml.h"

void xml_init(XmlParser* parser, String text) {
    memset(parser, 0, sizeof(*parser));
    parser->at = text.data;
    parser->end = text.data + text.len;
}

static b32 xml_starts(XmlParser* p, const char* lit, u32 len) {
    return (u64)(p->end - p->at) >= len && memcmp(p->at, lit, len) == 0;
}

// Moves past the first occurrence of `lit`; returns the position of the match
// or null when not found (and moves to the end).
static const char* xml_skip_past(XmlParser* p, const char* lit, u32 len) {
    const char* at = p->at;
    while ((u64)(p->end - at) >= len) {
        if (at[0] == lit[0] && memcmp(at, lit, len) == 0) {
            p->at = at + len;
            return at;
        }
        ++at;
    }
    p->at = p->end;
    return 0;
}

static b32 xml_is_name_char(char c) {
    return !(char_is_space(c) || c == '>' || c == '/' || c == '=' || c == '<' || c == '"' || c == '\'');
}

static b32 xml_fail(XmlParser* p, XmlToken* token) {
    p->error = 1;
    p->at = p->end;
    token->kind = XML_TOKEN_ERROR;
    return 0;
}

b32 xml_next(XmlParser* p, XmlToken* token) {
    memset(token, 0, sizeof(*token));
    if (p->error) {
        token->kind = XML_TOKEN_ERROR;
        return 0;
    }
    if (p->pending_close) {
        p->pending_close = 0;
        token->kind = XML_TOKEN_CLOSE;
        token->name = p->pending_name;
        token->depth = p->depth;
        --p->depth;
        return 1;
    }
    for (;;) {
        if (p->at >= p->end) {
            if (p->depth != 0) return xml_fail(p, token); // truncated document
            token->kind = XML_TOKEN_EOF;
            return 0;
        }
        if (*p->at != '<') {
            const char* start = p->at;
            const char* next = (const char*)memchr(p->at, '<', (size_t)(p->end - p->at));
            p->at = next ? next : p->end;
            String text = str_make(start, (u32)(p->at - start));
            if (str_trim(text).len == 0 || p->depth == 0) continue; // ignorable whitespace
            token->kind = XML_TOKEN_TEXT;
            token->text = text;
            token->depth = p->depth;
            return 1;
        }
        if (xml_starts(p, "<!--", 4)) {
            p->at += 4;
            if (!xml_skip_past(p, "-->", 3)) return xml_fail(p, token);
            continue;
        }
        if (xml_starts(p, "<![CDATA[", 9)) {
            p->at += 9;
            const char* start = p->at;
            const char* stop = xml_skip_past(p, "]]>", 3);
            if (!stop) return xml_fail(p, token);
            token->kind = XML_TOKEN_TEXT;
            token->text = str_make(start, (u32)(stop - start));
            token->is_cdata = 1;
            token->depth = p->depth;
            return 1;
        }
        if (xml_starts(p, "<?", 2)) {
            p->at += 2;
            if (!xml_skip_past(p, "?>", 2)) return xml_fail(p, token);
            continue;
        }
        if (xml_starts(p, "<!", 2)) {
            // DOCTYPE and friends; may contain a bracketed internal subset.
            p->at += 2;
            s32 brackets = 0;
            char quote = 0;
            while (p->at < p->end) {
                char c = *p->at++;
                if (quote) { if (c == quote) quote = 0; continue; }
                if (c == '"' || c == '\'') quote = c;
                else if (c == '[') ++brackets;
                else if (c == ']') --brackets;
                else if (c == '>' && brackets <= 0) break;
            }
            continue;
        }
        if (xml_starts(p, "</", 2)) {
            p->at += 2;
            const char* start = p->at;
            while (p->at < p->end && xml_is_name_char(*p->at)) ++p->at;
            String name = str_make(start, (u32)(p->at - start));
            while (p->at < p->end && char_is_space(*p->at)) ++p->at;
            if (p->at >= p->end || *p->at != '>' || name.len == 0 || p->depth == 0) return xml_fail(p, token);
            ++p->at;
            token->kind = XML_TOKEN_CLOSE;
            token->name = name;
            token->depth = p->depth;
            --p->depth;
            return 1;
        }

        // Start tag.
        ++p->at;
        const char* name_start = p->at;
        while (p->at < p->end && xml_is_name_char(*p->at)) ++p->at;
        String name = str_make(name_start, (u32)(p->at - name_start));
        if (name.len == 0) return xml_fail(p, token);
        const char* attrs_start = p->at;
        while (p->at < p->end) {
            char c = *p->at;
            if (c == '"' || c == '\'') {
                ++p->at;
                const char* close = (const char*)memchr(p->at, c, (size_t)(p->end - p->at));
                if (!close) return xml_fail(p, token);
                p->at = close;
            } else if (c == '>' || c == '<') {
                break;
            }
            ++p->at;
        }
        if (p->at >= p->end || *p->at != '>') return xml_fail(p, token);
        const char* attrs_end = p->at;
        ++p->at;
        b32 self_closing = attrs_end > attrs_start && attrs_end[-1] == '/';
        if (self_closing) --attrs_end;
        if (p->depth >= 0xFFFFFF) return xml_fail(p, token);
        ++p->depth;
        token->kind = XML_TOKEN_OPEN;
        token->name = name;
        token->attrs = str_make(attrs_start, (u32)(attrs_end - attrs_start));
        token->depth = p->depth;
        token->self_closing = self_closing;
        if (self_closing) {
            p->pending_close = 1;
            p->pending_name = name;
        }
        return 1;
    }
}

void xml_skip_element(XmlParser* parser, const XmlToken* open) {
    XmlToken token;
    for (;;) {
        if (!parser->pending_close && parser->at < parser->end && *parser->at != '<') {
            const char* next = (const char*)memchr(parser->at, '<', (size_t)(parser->end - parser->at));
            parser->at = next ? next : parser->end;
        }
        if (!xml_next(parser, &token)) return;
        if (token.kind == XML_TOKEN_CLOSE && token.depth == open->depth) return;
    }
}

b32 xml_next_attr(String* remaining, String* out_name, String* out_raw_value) {
    String attrs = *remaining;
    *remaining = str_make(0, 0);
    u32 i = 0;
    while (i < attrs.len) {
        while (i < attrs.len && char_is_space(attrs.data[i])) ++i;
        u32 name_start = i;
        while (i < attrs.len && attrs.data[i] != '=' && !char_is_space(attrs.data[i])) ++i;
        String attr_name = str_make(attrs.data + name_start, i - name_start);
        while (i < attrs.len && char_is_space(attrs.data[i])) ++i;
        if (i >= attrs.len || attrs.data[i] != '=') {
            if (attr_name.len == 0) ++i; // stray character, keep moving
            continue;
        }
        ++i;
        while (i < attrs.len && char_is_space(attrs.data[i])) ++i;
        if (i >= attrs.len) return 0;
        char quote = attrs.data[i];
        if (quote != '"' && quote != '\'') return 0;
        ++i;
        u32 value_start = i;
        while (i < attrs.len && attrs.data[i] != quote) ++i;
        String value = str_make(attrs.data + value_start, i - value_start);
        ++i;
        *out_name = attr_name;
        *out_raw_value = value;
        if (i < attrs.len) *remaining = str_skip(attrs, i);
        return 1;
    }
    return 0;
}

b32 xml_attr(String attrs, String name, String* out_raw_value) {
    String attr_name, value;
    while (xml_next_attr(&attrs, &attr_name, &value)) {
        if (attr_name != name) continue;
        *out_raw_value = value;
        return 1;
    }
    return 0;
}

String xml_local_name(String name) {
    u32 colon = str_find_char(name, ':', 0);
    return colon == INVALID_INDEX ? name : str_skip(name, colon + 1);
}

static u32 xml_parse_number(String s, u32 base, b32* ok) {
    u32 value = 0;
    *ok = s.len > 0 && s.len <= 8;
    for (u32 i = 0; i < s.len && *ok; ++i) {
        char c = s.data[i];
        u32 digit;
        if (c >= '0' && c <= '9') digit = (u32)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') digit = (u32)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') digit = (u32)(c - 'A' + 10);
        else { *ok = 0; break; }
        value = value * base + digit;
    }
    return value;
}

String xml_decode(Arena* arena, String raw) {
    if (!str_contains_char(raw, '&')) return raw;
    char* out = (char*)arena_push(arena, (u64)raw.len + 1, 1);
    if (!out) return raw;
    u32 len = 0;
    for (u32 i = 0; i < raw.len;) {
        char c = raw.data[i];
        if (c == '&') {
            u32 semi = str_find_char(raw, ';', i + 1);
            if (semi != INVALID_INDEX && semi - i <= 12) {
                String entity = str_make(raw.data + i + 1, semi - i - 1);
                u32 cp = INVALID_INDEX;
                if (entity == STR("lt")) cp = '<';
                else if (entity == STR("gt")) cp = '>';
                else if (entity == STR("amp")) cp = '&';
                else if (entity == STR("quot")) cp = '"';
                else if (entity == STR("apos")) cp = '\'';
                else if (entity.len >= 2 && entity.data[0] == '#') {
                    b32 ok = 0;
                    if (entity.data[1] == 'x' || entity.data[1] == 'X') cp = xml_parse_number(str_skip(entity, 2), 16, &ok);
                    else cp = xml_parse_number(str_skip(entity, 1), 10, &ok);
                    if (!ok || cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = INVALID_INDEX;
                }
                if (cp != INVALID_INDEX) {
                    // A UTF-8 encoding is never longer than the entity text it replaces.
                    if (cp < 0x80) out[len++] = (char)cp;
                    else if (cp < 0x800) {
                        out[len++] = (char)(0xC0 | (cp >> 6));
                        out[len++] = (char)(0x80 | (cp & 0x3F));
                    } else if (cp < 0x10000) {
                        out[len++] = (char)(0xE0 | (cp >> 12));
                        out[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[len++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        out[len++] = (char)(0xF0 | (cp >> 18));
                        out[len++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                        out[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[len++] = (char)(0x80 | (cp & 0x3F));
                    }
                    i = semi + 1;
                    continue;
                }
            }
        }
        out[len++] = c;
        ++i;
    }
    out[len] = 0;
    return str_make(out, len);
}
