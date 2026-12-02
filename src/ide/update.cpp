// update.cpp - updates from GitHub releases, GitHub sign-in, installing.
#include "ide/update.h"

#include <stdio.h>

// ---------------------------------------------------------------------------
// Small helpers.

static void update_set(char* dest, u32* dest_len, u32 capacity, String text) {
    u32 n = MIN(text.len, capacity - 1);
    if (n) memcpy(dest, text.data, n);
    dest[n] = 0;
    if (dest_len) *dest_len = n;
}

// A decimal number without sign, at most 19 digits.
static b32 update_parse_u64(String s, u64* out) {
    if (s.len == 0 || s.len > 19) return 0;
    u64 v = 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        if (c < '0' || c > '9') return 0;
        v = v * 10 + (u64)(c - '0');
    }
    *out = v;
    return 1;
}

static b32 update_parse_u32(String s, u32* out) {
    u64 v = 0;
    if (!update_parse_u64(s, &v) || v > 0xFFFFFFFFull) return 0;
    *out = (u32)v;
    return 1;
}

static s32 update_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Splits "key value" (any run of spaces or tabs between them).
static b32 update_key_value(String line, String* key, String* value) {
    line = str_trim(line);
    if (!line.len || line.data[0] == '#') return 0;
    u32 i = 0;
    while (i < line.len && line.data[i] != ' ' && line.data[i] != '\t') ++i;
    *key = str_prefix(line, i);
    *value = str_trim(str_skip(line, i));
    return key->len != 0;
}

static b32 update_chars_in(String s, const char* allowed_extra, u32 min_len, u32 max_len) {
    if (s.len < min_len || s.len > max_len) return 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        b32 ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 (c && strchr(allowed_extra, c) != 0);
        if (!ok) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// latest.txt.

b32 update_parse_manifest(String text, UpdateManifest* out) {
    memset(out, 0, sizeof(*out));
    b32 hashed = 0;
    String rest = text, line;
    while (str_next_token(&rest, '\n', &line)) {
        String key, value;
        if (!update_key_value(line, &key, &value)) continue;
        if (key == STR("version")) {
            u32 v = 0;
            out->version = update_parse_u32(value, &v) ? v : 0;
        } else if (key == STR("size")) {
            u64 v = 0;
            out->size = update_parse_u64(value, &v) && v <= UPDATE_MAX_EXE_SIZE ? v : 0;
        } else if (key == STR("sha256")) {
            hashed = value.len == SHA256_HEX_SIZE;
            for (u32 i = 0; hashed && i < SHA256_DIGEST_SIZE; ++i) {
                s32 hi = update_hex_digit(value.data[2 * i]);
                s32 lo = update_hex_digit(value.data[2 * i + 1]);
                if (hi < 0 || lo < 0) hashed = 0;
                else out->sha256[i] = (u8)(hi * 16 + lo);
            }
        } else if (key == STR("commit")) {
            if (update_chars_in(value, "", 1, UPDATE_COMMIT_CAPACITY - 1)) {
                update_set(out->commit, &out->commit_len, sizeof(out->commit), value);
            }
        }
    }
    if (!out->version || !out->size || !hashed) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// JSON.

struct UpdateJson {
    const char*  p;
    u32          len;
    u32          at;
    UpdateJsonFn fn;
    void*        user;
};

static void update_json_space(UpdateJson* j) {
    while (j->at < j->len) {
        char c = j->p[j->at];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        ++j->at;
    }
}

// At a '"': the raw text up to the closing quote.
static b32 update_json_text(UpdateJson* j, String* out) {
    u32 start = ++j->at;
    while (j->at < j->len) {
        char c = j->p[j->at];
        if (c == '"') {
            *out = str_make(j->p + start, j->at - start);
            ++j->at;
            return 1;
        }
        if ((u8)c < 0x20) return 0;
        j->at += c == '\\' ? 2 : 1;
    }
    return 0;
}

static b32 update_json_value(UpdateJson* j, u32 depth, String parent, String key) {
    if (depth > UPDATE_JSON_MAX_DEPTH) return 0;
    update_json_space(j);
    if (j->at >= j->len) return 0;
    char c = j->p[j->at];
    if (c == '{') {
        ++j->at;
        j->fn(j->user, depth, parent, key, UPDATE_JSON_OBJECT_BEGIN, str_make("", 0));
        update_json_space(j);
        if (j->at < j->len && j->p[j->at] == '}') {
            ++j->at;
            j->fn(j->user, depth, parent, key, UPDATE_JSON_OBJECT_END, str_make("", 0));
            return 1;
        }
        for (;;) {
            update_json_space(j);
            if (j->at >= j->len || j->p[j->at] != '"') return 0;
            String member;
            if (!update_json_text(j, &member)) return 0;
            update_json_space(j);
            if (j->at >= j->len || j->p[j->at] != ':') return 0;
            ++j->at;
            if (!update_json_value(j, depth + 1, key, member)) return 0;
            update_json_space(j);
            if (j->at >= j->len) return 0;
            if (j->p[j->at] == ',') {
                ++j->at;
                continue;
            }
            if (j->p[j->at] != '}') return 0;
            ++j->at;
            j->fn(j->user, depth, parent, key, UPDATE_JSON_OBJECT_END, str_make("", 0));
            return 1;
        }
    }
    if (c == '[') {
        ++j->at;
        update_json_space(j);
        if (j->at < j->len && j->p[j->at] == ']') {
            ++j->at;
            return 1;
        }
        for (;;) {
            // Elements take the array's key.
            if (!update_json_value(j, depth + 1, parent, key)) return 0;
            update_json_space(j);
            if (j->at >= j->len) return 0;
            if (j->p[j->at] == ',') {
                ++j->at;
                continue;
            }
            if (j->p[j->at] != ']') return 0;
            ++j->at;
            return 1;
        }
    }
    if (c == '"') {
        String text;
        if (!update_json_text(j, &text)) return 0;
        j->fn(j->user, depth, parent, key, UPDATE_JSON_STRING, text);
        return 1;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        u32 start = j->at;
        while (j->at < j->len) {
            char d = j->p[j->at];
            if (!((d >= '0' && d <= '9') || d == '-' || d == '+' || d == '.' || d == 'e' || d == 'E')) break;
            ++j->at;
        }
        j->fn(j->user, depth, parent, key, UPDATE_JSON_NUMBER, str_make(j->p + start, j->at - start));
        return 1;
    }
    static const String literals[] = { STR("true"), STR("false"), STR("null") };
    String rest = str_make(j->p + j->at, j->len - j->at);
    for (u32 i = 0; i < ARRAY_COUNT(literals); ++i) {
        if (str_starts_with(rest, literals[i])) {
            j->at += literals[i].len;
            j->fn(j->user, depth, parent, key, UPDATE_JSON_LITERAL, literals[i]);
            return 1;
        }
    }
    return 0;
}

b32 update_json_walk(String json, UpdateJsonFn fn, void* user) {
    UpdateJson j;
    j.p = json.data;
    j.len = json.data ? json.len : 0;
    j.at = 0;
    j.fn = fn;
    j.user = user;
    if (!update_json_value(&j, 0, str_make("", 0), str_make("", 0))) return 0;
    update_json_space(&j);
    return j.at == j.len;
}

struct UpdateJsonFind {
    String key;
    u32    kind;
    String value;
    b32    found;
};

static void update_json_find_visit(void* user, u32 depth, String parent, String key, u32 kind, String value) {
    (void)parent;
    UpdateJsonFind* f = (UpdateJsonFind*)user;
    if (depth == 1 && kind == f->kind && key == f->key && !f->found) {
        f->value = value;
        f->found = 1;
    }
}

static b32 update_json_find(String json, String key, u32 kind, String* out) {
    UpdateJsonFind f;
    memset(&f, 0, sizeof(f));
    f.key = key;
    f.kind = kind;
    // A member found before the text went bad still counts only when the
    // whole text is well formed.
    if (!update_json_walk(json, update_json_find_visit, &f) || !f.found) return 0;
    *out = f.value;
    return 1;
}

b32 update_json_string(String json, String key, char* out, u32 capacity, u32* length) {
    String value = str_make("", 0);
    if (capacity == 0 || !update_json_find(json, key, UPDATE_JSON_STRING, &value)) return 0;
    if (value.len >= capacity || str_contains_char(value, '\\')) return 0;
    update_set(out, length, capacity, value);
    return 1;
}

b32 update_json_number(String json, String key, u64* out) {
    String value = str_make("", 0);
    return update_json_find(json, key, UPDATE_JSON_NUMBER, &value) && update_parse_u64(value, out);
}

struct UpdateReleaseVisit {
    UpdateRelease* out;
    String exe_name;
    b32    in_asset;
    u64    id;
    u64    size;
    String name;
};

static void update_release_visit(void* user, u32 depth, String parent, String key, u32 kind, String value) {
    UpdateReleaseVisit* v = (UpdateReleaseVisit*)user;
    if (depth == 1 && kind == UPDATE_JSON_STRING && key == STR("tag_name")) {
        u32 version = 0;
        if (value.len > 1 && value.data[0] == 'v' && update_parse_u32(str_skip(value, 1), &version)) {
            v->out->version = version;
        }
    } else if (depth == 2 && key == STR("assets") && kind == UPDATE_JSON_OBJECT_BEGIN) {
        v->in_asset = 1;
        v->id = 0;
        v->size = 0;
        v->name = str_make("", 0);
    } else if (depth == 2 && key == STR("assets") && kind == UPDATE_JSON_OBJECT_END && v->in_asset) {
        v->in_asset = 0;
        if (v->id && v->name == v->exe_name) {
            v->out->exe_asset = v->id;
            v->out->exe_size = v->size;
        } else if (v->id && v->name == STR("latest.txt")) {
            v->out->manifest_asset = v->id;
        }
    } else if (depth == 3 && parent == STR("assets") && v->in_asset) {
        u64 n = 0;
        if (kind == UPDATE_JSON_NUMBER && key == STR("id") && update_parse_u64(value, &n)) v->id = n;
        else if (kind == UPDATE_JSON_NUMBER && key == STR("size") && update_parse_u64(value, &n)) v->size = n;
        else if (kind == UPDATE_JSON_STRING && key == STR("name")) v->name = value;
    }
}

b32 update_parse_release(String json, String exe_name, UpdateRelease* out) {
    memset(out, 0, sizeof(*out));
    UpdateReleaseVisit v;
    memset(&v, 0, sizeof(v));
    v.out = out;
    v.exe_name = exe_name;
    if (!update_json_walk(json, update_release_visit, &v) || !out->version) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// HTTP.

b32 update_parse_http(String text, UpdateHttp* out) {
    memset(out, 0, sizeof(*out));
    out->etag = str_make("", 0);
    out->body = str_make("", 0);
    String rest = text.data ? text : str_make("", 0);
    for (u32 block = 0; block < 16; ++block) {
        if (!str_starts_with(rest, STR("HTTP/"))) return 0;
        u32 eol = str_find_char(rest, '\n', 0);
        if (eol == INVALID_INDEX) return 0;
        String status_line = str_trim(str_prefix(rest, eol));
        rest = str_skip(rest, eol + 1);
        u32 space = str_find_char(status_line, ' ', 0);
        if (space == INVALID_INDEX) return 0;
        String code = str_prefix(str_trim(str_skip(status_line, space + 1)), 3);
        u32 status = 0;
        if (code.len != 3 || !update_parse_u32(code, &status) || status < 100) return 0;
        String etag = str_make("", 0);
        for (;;) {
            eol = str_find_char(rest, '\n', 0);
            if (eol == INVALID_INDEX) return 0;   // the headers never ended
            String header = str_trim(str_prefix(rest, eol));
            rest = str_skip(rest, eol + 1);
            if (!header.len) break;
            if (str_starts_with_nocase(header, STR("etag:"))) etag = str_trim(str_skip(header, 5));
        }
        out->status = status;
        out->etag = etag;
        // Another block follows (a redirect, or a proxy's CONNECT answer).
        if (!str_starts_with(rest, STR("HTTP/"))) {
            out->body = rest;
            return 1;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// curl's configuration.

static b32 update_put(char* out, u32 capacity, u32* length, String text) {
    if ((u64)*length + text.len + 1 > capacity) return 0;
    if (text.len) memcpy(out + *length, text.data, text.len);
    *length += text.len;
    out[*length] = 0;
    return 1;
}

// key = "value" with \ and " escaped; refuses control characters.
static b32 update_put_value(char* out, u32 capacity, u32* length, String key, String value) {
    for (u32 i = 0; i < value.len; ++i) {
        u8 c = (u8)value.data[i];
        if (c < 0x20 || c == 0x7F) return 0;
    }
    if (!update_put(out, capacity, length, key) || !update_put(out, capacity, length, STR(" = \""))) return 0;
    for (u32 i = 0; i < value.len; ++i) {
        char c = value.data[i];
        if ((c == '\\' || c == '"') && !update_put(out, capacity, length, STR("\\"))) return 0;
        if (!update_put(out, capacity, length, str_make(&c, 1))) return 0;
    }
    return update_put(out, capacity, length, STR("\"\n"));
}

static b32 update_put_header(char* out, u32 capacity, u32* length, String name, String value) {
    char header[UPDATE_PATH_CAPACITY];
    if ((u64)name.len + 2 + value.len >= sizeof(header)) return 0;
    memcpy(header, name.data, name.len);
    memcpy(header + name.len, ": ", 2);
    if (value.len) memcpy(header + name.len + 2, value.data, value.len);
    return update_put_value(out, capacity, length, STR("header"), str_make(header, name.len + 2 + value.len));
}

static b32 update_put_number(char* out, u32 capacity, u32* length, String key, u64 value) {
    char digits[24];
    int n = snprintf(digits, sizeof(digits), "%llu", (unsigned long long)value);
    return n > 0 && update_put_value(out, capacity, length, key, str_make(digits, (u32)n));
}

b32 update_curl_config(const UpdateRequest* r, char* out, u32 capacity, u32* length) {
    *length = 0;
    if (capacity) out[0] = 0;
    if (!str_starts_with(r->url, STR("https://")) || str_contains_char(r->url, ' ')) return 0;
    if (r->token.len && !update_token_usable(r->token)) return 0;
    char bearer[UPDATE_TOKEN_CAPACITY + 16];
    int bearer_len = r->token.len ? snprintf(bearer, sizeof(bearer), "Bearer %.*s", (int)r->token.len, r->token.data) : 0;
    b32 ok = update_put(out, capacity, length, STR("silent\n")) &&
             update_put_value(out, capacity, length, STR("proto"), STR("=https")) &&
             update_put_value(out, capacity, length, STR("connect-timeout"), STR("30")) &&
             update_put_number(out, capacity, length, STR("max-time"), r->max_seconds ? r->max_seconds : 120) &&
             update_put_header(out, capacity, length, STR("User-Agent"), STR("JooballinIDE"));
    if (ok && r->follow) {
        // Redirects stay on https and drop the Authorization header (curl
        // sends credentials to the first host only; location-trusted is
        // never set).
        ok = update_put(out, capacity, length, STR("location\n")) &&
             update_put_value(out, capacity, length, STR("proto-redir"), STR("=https")) &&
             update_put_value(out, capacity, length, STR("max-redirs"), STR("5"));
    }
    if (ok && r->max_size) ok = update_put_number(out, capacity, length, STR("max-filesize"), r->max_size);
    if (ok && r->output.len) {
        // A stalled download ends instead of waiting for max-time.
        ok = update_put_value(out, capacity, length, STR("speed-limit"), STR("1024")) &&
             update_put_value(out, capacity, length, STR("speed-time"), STR("60"));
    }
    if (ok) ok = update_put_value(out, capacity, length, STR("url"), r->url);
    if (ok && bearer_len > 0) {
        ok = update_put_header(out, capacity, length, STR("Authorization"), str_make(bearer, (u32)bearer_len));
    }
    if (ok && r->accept.len) ok = update_put_header(out, capacity, length, STR("Accept"), r->accept);
    else if (ok && r->github_api) {
        ok = update_put_header(out, capacity, length, STR("Accept"), STR("application/vnd.github+json"));
    }
    if (ok && r->github_api) ok = update_put_header(out, capacity, length, STR("X-GitHub-Api-Version"), STR("2022-11-28"));
    if (ok && r->etag.len) ok = update_put_header(out, capacity, length, STR("If-None-Match"), r->etag);
    if (ok && r->form.len) ok = update_put_value(out, capacity, length, STR("data"), r->form);
    if (ok && r->json.len) {
        // data-raw: a body starting with '@' is never taken for a file name.
        ok = !r->form.len && update_put_header(out, capacity, length, STR("Content-Type"), STR("application/json")) &&
             update_put_value(out, capacity, length, STR("data-raw"), r->json);
    }
    if (ok && r->output.len) {
        ok = update_put_value(out, capacity, length, STR("output"), r->output) &&
             update_put_value(out, capacity, length, STR("write-out"), STR("%{http_code}"));
    } else if (ok) {
        ok = update_put(out, capacity, length, STR("include\n"));
    }
    memset(bearer, 0, sizeof(bearer));
    if (!ok) {
        // Nothing half written (a token included) is left behind.
        memset(out, 0, capacity);
        *length = 0;
    }
    return ok;
}

b32 update_token_usable(String token) {
    return update_chars_in(token, "_", 1, UPDATE_TOKEN_CAPACITY - 1);
}

b32 update_repository_usable(String repository) {
    u32 slash = str_find_char(repository, '/', 0);
    if (slash == INVALID_INDEX || slash == 0 || slash + 1 >= repository.len) return 0;
    String owner = str_prefix(repository, slash), name = str_skip(repository, slash + 1);
    return update_chars_in(owner, "-", 1, 39) && update_chars_in(name, "-._", 1, 100) && name != STR(".") &&
           name != STR("..");
}

b32 update_client_id_usable(String id) {
    return update_chars_in(id, "._-", 1, 64);
}

b32 update_login_usable(String login) {
    return update_chars_in(login, "-", 1, 39);
}

// ---------------------------------------------------------------------------
// The token file.

b32 update_token_parse(String text, UpdateToken* out) {
    memset(out, 0, sizeof(*out));
    String rest = text, line;
    while (str_next_token(&rest, '\n', &line)) {
        String key, value;
        if (!update_key_value(line, &key, &value)) continue;
        if (key == STR("token") && update_token_usable(value)) {
            update_set(out->token, &out->token_len, sizeof(out->token), value);
        } else if (key == STR("refresh") && update_token_usable(value)) {
            update_set(out->refresh, &out->refresh_len, sizeof(out->refresh), value);
        } else if (key == STR("login") && update_login_usable(value)) {
            update_set(out->login, &out->login_len, sizeof(out->login), value);
        }
    }
    if (!out->token_len) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    return 1;
}

u32 update_token_format(const UpdateToken* t, char* out, u32 capacity) {
    int n = snprintf(out, capacity, "token %.*s\n", (int)t->token_len, t->token);
    if (n > 0 && t->refresh_len && (u32)n < capacity) {
        n += snprintf(out + n, capacity - (u32)n, "refresh %.*s\n", (int)t->refresh_len, t->refresh);
    }
    if (n > 0 && t->login_len && (u32)n < capacity) {
        n += snprintf(out + n, capacity - (u32)n, "login %.*s\n", (int)t->login_len, t->login);
    }
    if (n <= 0 || (u32)n >= capacity) {
        if (capacity) memset(out, 0, capacity);
        return 0;
    }
    return (u32)n;
}

// ---------------------------------------------------------------------------
// Settings.

static const String g_update_frequency_names[UPDATE_FREQUENCY_COUNT] = {
    STR("manual"), STR("launch"), STR("hourly"), STR("minute"),
};

void update_settings_default(UpdateSettings* out) {
    memset(out, 0, sizeof(*out));
    out->frequency = UPDATE_FREQUENCY_HOURLY;
}

void update_settings_parse(String text, UpdateSettings* out) {
    update_settings_default(out);
    String rest = text, line;
    while (str_next_token(&rest, '\n', &line)) {
        String key, value;
        if (!update_key_value(line, &key, &value)) continue;
        u32 n = 0;
        if (key == STR("frequency")) {
            for (u32 i = 0; i < UPDATE_FREQUENCY_COUNT; ++i) {
                if (value == g_update_frequency_names[i]) out->frequency = i;
            }
        } else if (key == STR("trial") && update_parse_u32(value, &n)) {
            out->trial = n;
        } else if (key == STR("bad") && update_parse_u32(value, &n)) {
            out->bad = n;
        } else if (key == STR("install-declined") && update_parse_u32(value, &n)) {
            out->install_declined = n != 0;
        }
    }
}

u32 update_settings_format(const UpdateSettings* s, char* out, u32 capacity) {
    String frequency = g_update_frequency_names[s->frequency < UPDATE_FREQUENCY_COUNT ? s->frequency
                                                                                      : (u32)UPDATE_FREQUENCY_HOURLY];
    int n = snprintf(out, capacity, "frequency %.*s\ntrial %u\nbad %u\ninstall-declined %u\n", (int)frequency.len,
                     frequency.data, s->trial, s->bad, s->install_declined ? 1u : 0u);
    return n > 0 && (u32)n < capacity ? (u32)n : 0;
}

u32 update_frequency_interval_ms(u32 frequency) {
    if (frequency == UPDATE_FREQUENCY_HOURLY) return 60u * 60u * 1000u;
    if (frequency == UPDATE_FREQUENCY_MINUTE) return 60u * 1000u;
    return 0;
}

b32 update_frequency_on_launch(u32 frequency) {
    return frequency == UPDATE_FREQUENCY_LAUNCH || frequency == UPDATE_FREQUENCY_HOURLY ||
           frequency == UPDATE_FREQUENCY_MINUTE;
}

u32 update_launch_action(u32 version, const UpdateSettings* s, b32 old_exists) {
    if (version == 0 || !old_exists) return UPDATE_LAUNCH_NONE;
    return s->trial == version ? (u32)UPDATE_LAUNCH_ROLL_BACK : (u32)UPDATE_LAUNCH_TRIAL;
}

static String update_join(Arena* arena, String dir, const char* name) {
    return str_concat3(arena, dir, STR(PATH_SEP_STR), str_cstr(name));
}

String update_settings_path(Arena* arena, String data_dir) {
    return update_join(arena, data_dir, "update.txt");
}

String update_token_path(Arena* arena, String data_dir) {
    return update_join(arena, data_dir, "github-token.bin");
}

String update_sibling_path(Arena* arena, String exe, const char* suffix) {
    return str_concat(arena, exe, str_cstr(suffix));
}

b32 update_settings_load(Arena* scratch, String data_dir, UpdateSettings* out) {
    update_settings_default(out);
    ArenaMark mark = arena_mark(scratch);
    String path = update_settings_path(scratch, data_dir);
    PlatformFileInfo info;
    String text = str_make("", 0);
    // A file that is not small is not ours: the defaults stay.
    b32 ok = path.len && platform_file_info(scratch, path, &info) && info.size <= KB(4) &&
             platform_read_file(scratch, scratch, path, &text);
    if (ok) update_settings_parse(text, out);
    arena_restore(mark);
    return ok;
}

// Writes `text` to `path` whole: a temporary file, then a rename.
static b32 update_write_file(Arena* scratch, String path, String text) {
    ArenaMark mark = arena_mark(scratch);
    String temp = str_concat(scratch, path, STR(".tmp"));
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    b32 ok = temp.len && platform_file_create(scratch, temp, &file);
    if (ok) {
        ok = platform_file_write(&file, text.data, text.len);
        platform_file_close(&file);
        ok = ok && platform_replace_file(scratch, temp, path);
        if (!ok) platform_delete_file(scratch, temp);
    }
    arena_restore(mark);
    return ok;
}

b32 update_settings_save(Arena* scratch, String data_dir, const UpdateSettings* s) {
    char text[256];
    u32 n = update_settings_format(s, text, sizeof(text));
    ArenaMark mark = arena_mark(scratch);
    String path = update_settings_path(scratch, data_dir);
    b32 ok = n && path.len && update_write_file(scratch, path, str_make(text, n));
    arena_restore(mark);
    return ok;
}

u32 update_launch(Arena* scratch, String exe, String data_dir, u32 version) {
    if (version == 0 || !exe.len || !data_dir.len) return UPDATE_LAUNCH_NONE;
    UpdateSettings s;
    update_settings_load(scratch, data_dir, &s);
    ArenaMark mark = arena_mark(scratch);
    String old = update_sibling_path(scratch, exe, ".old");
    String bad = update_sibling_path(scratch, exe, ".bad");
    u32 action = old.len && bad.len ? update_launch_action(version, &s, platform_file_exists(scratch, old))
                                    : (u32)UPDATE_LAUNCH_NONE;
    if (action == UPDATE_LAUNCH_TRIAL) {
        s.trial = version;
        if (!update_settings_save(scratch, data_dir, &s)) action = UPDATE_LAUNCH_NONE;
    } else if (action == UPDATE_LAUNCH_ROLL_BACK) {
        // This build is set aside (it may be the running exe: renaming is
        // allowed) and the previous one takes its name again.
        platform_delete_file(scratch, bad);
        b32 ok = platform_replace_file(scratch, exe, bad);
        if (ok && !platform_replace_file(scratch, old, exe)) {
            platform_replace_file(scratch, bad, exe);
            ok = 0;
        }
        s.trial = 0;
        if (ok) s.bad = version;
        update_settings_save(scratch, data_dir, &s);
        if (!ok) action = UPDATE_LAUNCH_NONE;
    }
    arena_restore(mark);
    return action;
}

b32 update_hash_file(Arena* scratch, String path, u8* buffer, u32 buffer_size, u8 digest[SHA256_DIGEST_SIZE],
                     u64* size) {
    *size = 0;
    PlatformFile file;
    PlatformFileInfo info;
    memset(&file, 0, sizeof(file));
    memset(&info, 0, sizeof(info));
    ArenaMark mark = arena_mark(scratch);
    b32 ok = platform_file_open_read(scratch, path, &file, &info);
    arena_restore(mark);
    if (!ok) return 0;
    if (info.size > UPDATE_MAX_EXE_SIZE) {
        platform_file_close(&file);
        return 0;
    }
    Sha256 sha;
    sha256_begin(&sha);
    u64 left = info.size;
    while (ok && left) {
        u32 n = (u32)MIN(left, (u64)buffer_size);
        ok = platform_file_read(&file, buffer, n);
        if (ok) sha256_feed(&sha, buffer, n);
        left -= n;
    }
    platform_file_close(&file);
    if (!ok) return 0;
    sha256_end(&sha, digest);
    *size = info.size;
    return 1;
}

// ---------------------------------------------------------------------------
// The worker.

static void update_lock(UpdateWorker* w) {
    while (atomic_cas_u32(&w->lock, 0, 1) != 0) cpu_relax();
}

static void update_unlock(UpdateWorker* w) {
    atomic_store_u32(&w->lock, 0);
}

static u64 update_now_ms(void) {
    return (u64)platform_ticks_to_ms(platform_ticks());
}

static void update_publish(UpdateWorker* w) {
    UpdateReport* r = &w->report;
    r->signed_in = w->token.token_len != 0;
    update_set(r->login, 0, sizeof(r->login), str_make(w->token.login, w->token.login_len));
    r->frequency = w->settings.frequency;
    r->device_flow = w->client_id[0] != 0;
    r->offer_install = w->build && w->install_dir[0] && !r->installed && !r->install_done &&
                       !w->settings.install_declined;
    update_lock(w);
    memcpy(&w->shared, r, sizeof(*r));
    ++w->version;
    update_unlock(w);
    if (w->notify) w->notify(w->user);
}

static void update_say(UpdateWorker* w, u32 status, const char* message) {
    w->report.status = status;
    snprintf(w->report.message, sizeof(w->report.message), "%s", message);
}

// Runs `prefix` followed by `args`, writing `input` to its standard input,
// and keeps what it prints in w->response. Returns 0 when it cannot start;
// otherwise *exit_code is its exit code.
static b32 update_run(UpdateWorker* w, String prefix, const String* args, u32 count, String input, s32* exit_code) {
    *exit_code = 1;
    w->response_len = 0;
    w->response_cut = 0;
    if (!prefix.len || prefix.len >= sizeof(w->line)) return 0;
    memcpy(w->line, prefix.data, prefix.len);
    u32 length = prefix.len;
    w->line[length] = 0;
    for (u32 i = 0; i < count; ++i) {
        if (!platform_append_argument(w->line, &length, sizeof(w->line), args[i])) return 0;
    }
    if (atomic_load_u32(&w->quit)) return 0;
    ArenaMark mark = arena_mark(&w->scratch);
    u32 flags = PLATFORM_PROCESS_CAPTURE | PLATFORM_PROCESS_INPUT;
    b32 started = platform_process_start(&w->process, &w->scratch, str_make(w->line, length), str_make("", 0), flags);
    arena_restore(mark);
    if (!started) return 0;
    atomic_store_u32(&w->process_live, 1);
    if (input.len) platform_process_write(&w->process, input.data, input.len);
    platform_process_close_input(&w->process);
    char buffer[4096];
    for (;;) {
        b32 finished = 0;
        u32 got = platform_process_read(&w->process, buffer, sizeof(buffer), 100, &finished);
        if (got) {
            u32 room = UPDATE_RESPONSE_CAPACITY - w->response_len;
            u32 n = MIN(got, room);
            memcpy(w->response + w->response_len, buffer, n);
            w->response_len += n;
            if (n < got) w->response_cut = 1;
        }
        if (finished) break;
        if (atomic_load_u32(&w->quit)) platform_process_kill(&w->process);
    }
    memset(buffer, 0, sizeof(buffer));
    s32 code = 1;
    platform_process_wait(&w->process, 0xFFFFFFFFu, &code);
    platform_process_close(&w->process);
    atomic_store_u32(&w->process_live, 0);
    *exit_code = code;
    return 1;
}

static void update_forget_response(UpdateWorker* w) {
    memset(w->response, 0, w->response_len);
    w->response_len = 0;
}

// Runs curl with `r`. Returns the HTTP status (0 when curl did not answer);
// *http points into w->response (for requests without an output file).
static u32 update_curl(UpdateWorker* w, const UpdateRequest* r, UpdateHttp* http) {
    memset(http, 0, sizeof(*http));
    u32 length = 0;
    if (!update_curl_config(r, w->config, sizeof(w->config), &length)) return 0;
    // -q first: the user's .curlrc is not read.
    static const String args[] = { STR("-q"), STR("-K"), STR("-") };
    s32 code = 1;
    b32 ran = update_run(w, str_cstr(w->curl), args, ARRAY_COUNT(args), str_make(w->config, length), &code);
    memset(w->config, 0, length);
    if (!ran || code != 0 || w->response_cut) return 0;
    String text = str_make(w->response, w->response_len);
    if (r->output.len) {
        u32 status = 0;
        return update_parse_u32(str_trim(text), &status) ? status : 0;
    }
    return update_parse_http(text, http) ? http->status : 0;
}

static String update_url(Arena* arena, String base, String path) {
    return str_concat(arena, base, path);
}

// The signed in user's login, with `token`.
static u32 update_fetch_login(UpdateWorker* w, String token, char* login, u32 capacity, u32* login_len) {
    ArenaMark mark = arena_mark(&w->scratch);
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = update_url(&w->scratch, str_cstr(w->api), STR("/user"));
    r.token = token;
    r.github_api = 1;
    r.max_size = KB(64);
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    u32 status = update_curl(w, &r, &http);
    String value = str_make("", 0);
    char found[UPDATE_LOGIN_CAPACITY] = {};
    u32 found_len = 0;
    if (status == 200 && update_json_string(http.body, STR("login"), found, sizeof(found), &found_len) &&
        update_login_usable(str_make(found, found_len))) {
        value = str_make(found, found_len);
    }
    update_set(login, login_len, capacity, value);
    update_forget_response(w);
    arena_restore(mark);
    return status;
}

// Keeps the token for the Windows user (the helper encrypts it).
static b32 update_store_token(UpdateWorker* w) {
    char text[3 * UPDATE_TOKEN_CAPACITY + 64];
    u32 n = update_token_format(&w->token, text, sizeof(text));
    ArenaMark mark = arena_mark(&w->scratch);
    String path = update_token_path(&w->scratch, str_cstr(w->data_dir));
    String args[] = { STR("--token-write"), path };
    s32 code = 1;
    b32 ok = n && path.len && w->data_dir[0] && platform_create_directory(&w->scratch, str_cstr(w->data_dir), 0) &&
             update_run(w, str_cstr(w->helper), args, ARRAY_COUNT(args), str_make(text, n), &code) && code == 0;
    arena_restore(mark);
    memset(text, 0, sizeof(text));
    update_forget_response(w);
    return ok;
}

static void update_load_token(UpdateWorker* w) {
    memset(&w->token, 0, sizeof(w->token));
    ArenaMark mark = arena_mark(&w->scratch);
    String path = update_token_path(&w->scratch, str_cstr(w->data_dir));
    // No file, no process.
    if (w->data_dir[0] && path.len && platform_file_exists(&w->scratch, path)) {
        String args[] = { STR("--token-read"), path };
        s32 code = 1;
        if (update_run(w, str_cstr(w->helper), args, ARRAY_COUNT(args), str_make("", 0), &code) && code == 0 &&
            !w->response_cut) {
            update_token_parse(str_make(w->response, w->response_len), &w->token);
        }
        update_forget_response(w);
    }
    arena_restore(mark);
}

static void update_schedule(UpdateWorker* w) {
    u32 interval = w->build ? update_frequency_interval_ms(w->settings.frequency) : 0;
    w->next_check = interval ? update_now_ms() + interval : 0;
}

// A GitHub App's tokens expire: a 401 tries the refresh token once.
static b32 update_refresh(UpdateWorker* w) {
    if (!w->token.refresh_len || !w->client_id[0]) return 0;
    ArenaMark mark = arena_mark(&w->scratch);
    char form[UPDATE_TOKEN_CAPACITY + UPDATE_NAME_CAPACITY + 64];
    int n = snprintf(form, sizeof(form), "client_id=%s&grant_type=refresh_token&refresh_token=%.*s", w->client_id,
                     (int)w->token.refresh_len, w->token.refresh);
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = update_url(&w->scratch, str_cstr(w->web), STR("/login/oauth/access_token"));
    r.accept = STR("application/json");
    r.form = str_make(form, n > 0 && (u32)n < sizeof(form) ? (u32)n : 0);
    r.max_size = KB(64);
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    u32 status = r.form.len ? update_curl(w, &r, &http) : 0;
    memset(form, 0, sizeof(form));
    UpdateToken fresh;
    memset(&fresh, 0, sizeof(fresh));
    b32 ok = status == 200 &&
             update_json_string(http.body, STR("access_token"), fresh.token, sizeof(fresh.token), &fresh.token_len) &&
             update_token_usable(str_make(fresh.token, fresh.token_len));
    if (ok) {
        if (!update_json_string(http.body, STR("refresh_token"), fresh.refresh, sizeof(fresh.refresh),
                                &fresh.refresh_len) ||
            !update_token_usable(str_make(fresh.refresh, fresh.refresh_len))) {
            fresh.refresh_len = 0;
            fresh.refresh[0] = 0;
        }
        memcpy(fresh.login, w->token.login, sizeof(fresh.login));
        fresh.login_len = w->token.login_len;
        memcpy(&w->token, &fresh, sizeof(fresh));
        update_store_token(w);
    }
    memset(&fresh, 0, sizeof(fresh));
    update_forget_response(w);
    arena_restore(mark);
    return ok;
}

// A request to the GitHub API with the token. A 401 refreshes the token
// once and asks again; when that is not possible the user is signed out.
static u32 update_api(UpdateWorker* w, UpdateRequest* r, UpdateHttp* http) {
    r->token = str_make(w->token.token, w->token.token_len);
    u32 status = update_curl(w, r, http);
    if (status == 401 && update_refresh(w)) {
        r->token = str_make(w->token.token, w->token.token_len);
        status = update_curl(w, r, http);
    }
    if (status == 401) {
        memset(&w->token, 0, sizeof(w->token));
        w->etag_len = 0;
    }
    return status;
}

static const char* update_status_problem(u32 status) {
    if (status == 0) return "GitHub could not be reached (or curl.exe is missing).";
    if (status == 401) return "GitHub no longer accepts the sign-in. Sign in again to get updates.";
    if (status == 403 || status == 429) return "GitHub refused the request (rate limit). Updates are checked again later.";
    if (status == 404) return "No release was found: the repository has none yet, or the sign-in cannot read it.";
    return "GitHub answered with an error. Updates are checked again later.";
}

// Copies `from` to `to` through the file buffer. Returns 0 on any failure
// (and leaves no `to` behind).
static b32 update_copy_file(UpdateWorker* w, String from, String to) {
    PlatformFile in, out;
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    b32 ok = platform_file_open_read(&w->scratch, from, &in, &info) && info.size <= UPDATE_MAX_EXE_SIZE;
    if (ok) ok = platform_file_create(&w->scratch, to, &out);
    u64 left = ok ? info.size : 0;
    while (ok && left) {
        u32 n = (u32)MIN(left, (u64)UPDATE_FILE_BUFFER);
        ok = platform_file_read(&in, w->file_buffer, n) && platform_file_write(&out, w->file_buffer, n);
        left -= n;
    }
    platform_file_close(&in);
    platform_file_close(&out);
    if (!ok) platform_delete_file(&w->scratch, to);
    return ok;
}

// Puts `fresh` in place of `target`: target becomes target.old (renaming
// works while it runs), then fresh takes its name. With `replace` target is
// not running (an update put in place this session, while .old is the
// running image): fresh simply replaces it. Returns 0 (with target where it
// was) when it cannot.
static b32 update_swap(UpdateWorker* w, String fresh, String target, b32 replace) {
    if (replace) return platform_replace_file(&w->scratch, fresh, target);
    String old = update_sibling_path(&w->scratch, target, ".old");
    if (!old.len) return 0;
    b32 had_target = platform_file_exists(&w->scratch, target);
    // A previous .old may still be the image of a running copy.
    if (had_target && !platform_delete_file(&w->scratch, old)) return 0;
    if (had_target && !platform_replace_file(&w->scratch, target, old)) return 0;
    if (!platform_replace_file(&w->scratch, fresh, target)) {
        if (had_target) platform_replace_file(&w->scratch, old, target);
        return 0;
    }
    return 1;
}

static b32 update_digest_equal(const u8* a, const u8* b) {
    u8 diff = 0;
    for (u32 i = 0; i < SHA256_DIGEST_SIZE; ++i) diff |= (u8)(a[i] ^ b[i]);
    return diff == 0;
}

// Downloads the release's build, checks it and puts it in place.
static void update_download(UpdateWorker* w, const UpdateRelease* release) {
    if (!release->exe_asset || !release->manifest_asset) {
        update_say(w, UPDATE_STATUS_FAILED, "The latest release has no JooballinIDE.exe or latest.txt.");
        return;
    }
    update_say(w, UPDATE_STATUS_DOWNLOADING, "Downloading the new build...");
    update_publish(w);
    ArenaMark mark = arena_mark(&w->scratch);
    char path[64];
    // latest.txt first: what the exe must be.
    snprintf(path, sizeof(path), "/releases/assets/%llu", (unsigned long long)release->manifest_asset);
    String repo_base = str_concat3(&w->scratch, str_cstr(w->api), STR("/repos/"), str_cstr(w->repository));
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = update_url(&w->scratch, repo_base, str_cstr(path));
    r.accept = STR("application/octet-stream");
    r.github_api = 1;
    r.follow = 1;
    r.max_size = KB(16);
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    u32 status = update_api(w, &r, &http);
    UpdateManifest manifest;
    memset(&manifest, 0, sizeof(manifest));
    b32 ok = status == 200 && update_parse_manifest(http.body, &manifest);
    update_forget_response(w);
    if (!ok) {
        update_say(w, UPDATE_STATUS_FAILED, status == 200 ? "The release's latest.txt is not readable."
                                                          : update_status_problem(status));
        arena_restore(mark);
        return;
    }
    if (manifest.version != release->version || (release->exe_size && release->exe_size != manifest.size)) {
        update_say(w, UPDATE_STATUS_FAILED, "The release's latest.txt does not match the release.");
        arena_restore(mark);
        return;
    }
    // Then the exe, next to the running one.
    String exe = str_cstr(w->exe);
    String fresh = update_sibling_path(&w->scratch, exe, ".new");
    snprintf(path, sizeof(path), "/releases/assets/%llu", (unsigned long long)release->exe_asset);
    memset(&r, 0, sizeof(r));
    r.url = update_url(&w->scratch, repo_base, str_cstr(path));
    r.accept = STR("application/octet-stream");
    r.github_api = 1;
    r.follow = 1;
    r.max_size = manifest.size;
    r.max_seconds = 1800;
    r.output = fresh;
    platform_delete_file(&w->scratch, fresh);
    status = fresh.len ? update_api(w, &r, &http) : 0;
    update_forget_response(w);
    u8 digest[SHA256_DIGEST_SIZE] = {};
    u64 size = 0;
    ok = status == 200 && update_hash_file(&w->scratch, fresh, w->file_buffer, UPDATE_FILE_BUFFER, digest, &size) &&
         size == manifest.size && update_digest_equal(digest, manifest.sha256);
    if (!ok) {
        platform_delete_file(&w->scratch, fresh);
        update_say(w, UPDATE_STATUS_FAILED, status == 200 ? "The download did not match its release (size or SHA-256). "
                                                            "It was deleted and is tried again at the next check."
                                                          : update_status_problem(status));
        arena_restore(mark);
        return;
    }
    // Another copy of the IDE may have put it in place already.
    u8 current[SHA256_DIGEST_SIZE] = {};
    u64 current_size = 0;
    b32 same = update_hash_file(&w->scratch, exe, w->file_buffer, UPDATE_FILE_BUFFER, current, &current_size) &&
               current_size == size && update_digest_equal(current, digest);
    if (same) platform_delete_file(&w->scratch, fresh);
    else ok = update_swap(w, fresh, exe, w->report.ready != 0);
    if (!ok) {
        platform_delete_file(&w->scratch, fresh);
        update_say(w, UPDATE_STATUS_FAILED, "The new build could not be put in place of the running one.");
        arena_restore(mark);
        return;
    }
    w->report.ready = release->version;
    char message[128];
    snprintf(message, sizeof(message), "Version %u is ready. Restart to apply it.", release->version);
    update_say(w, UPDATE_STATUS_READY, message);
    arena_restore(mark);
}

static void update_check(UpdateWorker* w, b32 manual) {
    update_schedule(w);
    if (!w->token.token_len) {
        update_say(w, UPDATE_STATUS_SIGNED_OUT, "Sign in to GitHub to get updates.");
        return;
    }
    (void)manual;
    update_say(w, UPDATE_STATUS_CHECKING, "Checking for updates...");
    update_publish(w);
    ArenaMark mark = arena_mark(&w->scratch);
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    String repo_base = str_concat3(&w->scratch, str_cstr(w->api), STR("/repos/"), str_cstr(w->repository));
    r.url = update_url(&w->scratch, repo_base, STR("/releases/latest"));
    r.github_api = 1;
    r.etag = str_make(w->etag, w->etag_len);
    r.max_size = UPDATE_RESPONSE_CAPACITY / 2;
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    u32 status = update_api(w, &r, &http);
    b32 known = status == 304 && w->etag_len;
    if (status == 200) {
        UpdateRelease release;
        memset(&release, 0, sizeof(release));
        known = update_parse_release(http.body, str_cstr(w->exe_name), &release);
        if (known) {
            w->release = release;
            String etag = http.etag;
            // Only an ETag that can go back in a header is kept.
            b32 usable = etag.len && etag.len < sizeof(w->etag);
            for (u32 i = 0; usable && i < etag.len; ++i) usable = (u8)etag.data[i] >= 0x20 && (u8)etag.data[i] < 0x7F;
            if (usable) update_set(w->etag, &w->etag_len, sizeof(w->etag), etag);
            else w->etag_len = 0;
        }
    }
    update_forget_response(w);
    arena_restore(mark);
    if (!known) {
        if (status == 401) update_say(w, UPDATE_STATUS_SIGNED_OUT, update_status_problem(status));
        else if (status == 200) update_say(w, UPDATE_STATUS_FAILED, "GitHub's answer about the latest release is not readable.");
        else update_say(w, UPDATE_STATUS_FAILED, update_status_problem(status));
        return;
    }
    u32 latest = w->release.version;
    w->report.latest = latest;
    char message[192];
    if (w->report.ready && latest == w->report.ready) {
        snprintf(message, sizeof(message), "Version %u is ready. Restart to apply it.", latest);
        update_say(w, UPDATE_STATUS_READY, message);
    } else if (w->build == 0) {
        snprintf(message, sizeof(message), "This is a local build, which never updates itself. The latest release is "
                                           "version %u.", latest);
        update_say(w, UPDATE_STATUS_IDLE, message);
    } else if (latest <= w->build) {
        snprintf(message, sizeof(message), "Jooballin IDE is up to date (version %u).", w->build);
        update_say(w, UPDATE_STATUS_IDLE, message);
    } else if (latest == w->settings.bad) {
        snprintf(message, sizeof(message), "Version %u did not start, so it was undone. A newer build is installed when "
                                           "one is released.", latest);
        update_say(w, UPDATE_STATUS_IDLE, message);
    } else {
        update_download(w, &w->release);
    }
}

static void update_device_end(UpdateWorker* w) {
    memset(w->device_code, 0, sizeof(w->device_code));
    w->device_code_len = 0;
    w->device_next = 0;
    w->report.user_code[0] = 0;
}

static void update_open_page(UpdateWorker* w) {
    if (!w->browser[0]) return;
    ArenaMark mark = arena_mark(&w->scratch);
    String url = update_url(&w->scratch, str_cstr(w->web), STR("/login/device"));
    u32 length = 0;
    u32 prefix = (u32)strlen(w->browser);
    b32 ok = url.len && prefix < sizeof(w->line);
    if (ok) {
        memcpy(w->line, w->browser, prefix + 1);
        length = prefix;
        ok = platform_append_argument(w->line, &length, sizeof(w->line), url);
    }
    PlatformProcess p;
    memset(&p, 0, sizeof(p));
    if (ok && platform_process_start(&p, &w->scratch, str_make(w->line, length), str_make("", 0), PLATFORM_PROCESS_GUI)) {
        platform_process_close(&p);
    }
    arena_restore(mark);
}

// Signed in: who it is, kept, then a check.
static void update_signed_in(UpdateWorker* w, const UpdateToken* token) {
    memcpy(&w->token, token, sizeof(*token));
    w->etag_len = 0;
    b32 stored = update_store_token(w);
    char message[192];
    snprintf(message, sizeof(message), "Signed in to GitHub%s%s.%s", w->token.login_len ? " as " : "", w->token.login,
             stored ? "" : " The sign-in could not be saved: it lasts until the IDE closes.");
    update_say(w, UPDATE_STATUS_IDLE, message);
    update_publish(w);
    update_check(w, 1);
}

static void update_set_token(UpdateWorker* w, String posted) {
    if (!update_token_usable(posted)) {
        update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT,
                   "That is not a GitHub token (they are letters, digits and underscores).");
        return;
    }
    update_device_end(w);
    UpdateToken token;
    memset(&token, 0, sizeof(token));
    update_set(token.token, &token.token_len, sizeof(token.token), posted);
    update_say(w, UPDATE_STATUS_CHECKING, "Checking the token with GitHub...");
    update_publish(w);
    u32 status = update_fetch_login(w, str_make(token.token, token.token_len), token.login, sizeof(token.login),
                                    &token.login_len);
    if (status != 200) {
        memset(&token, 0, sizeof(token));
        update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT,
                   status == 401 ? "GitHub did not accept the token." : update_status_problem(status));
        return;
    }
    update_signed_in(w, &token);
    memset(&token, 0, sizeof(token));
}

static void update_device_start(UpdateWorker* w) {
    if (!w->client_id[0]) {
        update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT,
                   "This build cannot sign in with the browser: paste a token instead.");
        return;
    }
    update_device_end(w);
    ArenaMark mark = arena_mark(&w->scratch);
    char form[UPDATE_NAME_CAPACITY + 32];
    int n = snprintf(form, sizeof(form), "client_id=%s", w->client_id);
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = update_url(&w->scratch, str_cstr(w->web), STR("/login/device/code"));
    r.accept = STR("application/json");
    r.form = str_make(form, (u32)MAX(n, 0));
    r.max_size = KB(64);
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    u32 status = update_curl(w, &r, &http);
    u64 interval = 5, expires = 900;
    char user_code[UPDATE_USER_CODE_CAPACITY] = {};
    u32 user_code_len = 0;
    b32 ok = status == 200 &&
             update_json_string(http.body, STR("device_code"), w->device_code, sizeof(w->device_code),
                                &w->device_code_len) &&
             update_chars_in(str_make(w->device_code, w->device_code_len), "_-", 1, UPDATE_DEVICE_CODE_CAPACITY - 1) &&
             update_json_string(http.body, STR("user_code"), user_code, sizeof(user_code), &user_code_len) &&
             update_chars_in(str_make(user_code, user_code_len), "-", 1, UPDATE_USER_CODE_CAPACITY - 1);
    if (ok) {
        update_json_number(http.body, STR("interval"), &interval);
        update_json_number(http.body, STR("expires_in"), &expires);
    }
    update_forget_response(w);
    arena_restore(mark);
    if (!ok) {
        update_device_end(w);
        update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT,
                   status == 200 ? "GitHub's sign-in answer is not readable." : update_status_problem(status));
        return;
    }
    interval = MIN(MAX(interval, 1ull), 60ull);
    expires = MIN(MAX(expires, 60ull), 3600ull);
    u64 now = update_now_ms();
    w->device_interval_ms = (u32)interval * 1000u;
    w->device_next = now + w->device_interval_ms;
    w->device_deadline = now + expires * 1000u;
    update_set(w->report.user_code, 0, sizeof(w->report.user_code), str_make(user_code, user_code_len));
    update_say(w, UPDATE_STATUS_SIGNING_IN, "Enter the code at github.com/login/device to sign in.");
    update_publish(w);
    update_open_page(w);
}

static void update_device_poll(UpdateWorker* w) {
    u64 now = update_now_ms();
    if (now >= w->device_deadline) {
        update_device_end(w);
        update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT,
                   "The sign-in code expired. Sign in again.");
        return;
    }
    ArenaMark mark = arena_mark(&w->scratch);
    char form[UPDATE_NAME_CAPACITY + UPDATE_DEVICE_CODE_CAPACITY + 96];
    int n = snprintf(form, sizeof(form),
                     "client_id=%s&device_code=%.*s&grant_type=urn:ietf:params:oauth:grant-type:device_code",
                     w->client_id, (int)w->device_code_len, w->device_code);
    UpdateRequest r;
    memset(&r, 0, sizeof(r));
    r.url = update_url(&w->scratch, str_cstr(w->web), STR("/login/oauth/access_token"));
    r.accept = STR("application/json");
    r.form = str_make(form, n > 0 && (u32)n < sizeof(form) ? (u32)n : 0);
    r.max_size = KB(64);
    UpdateHttp http;
    memset(&http, 0, sizeof(http));
    u32 status = r.form.len ? update_curl(w, &r, &http) : 0;
    UpdateToken token;
    memset(&token, 0, sizeof(token));
    char error[64] = {};
    u32 error_len = 0;
    b32 granted = status == 200 &&
                  update_json_string(http.body, STR("access_token"), token.token, sizeof(token.token), &token.token_len) &&
                  update_token_usable(str_make(token.token, token.token_len));
    b32 has_error = !granted && status == 200 &&
                    update_json_string(http.body, STR("error"), error, sizeof(error), &error_len);
    u64 interval = 0;
    if (has_error) update_json_number(http.body, STR("interval"), &interval);
    if (granted && (!update_json_string(http.body, STR("refresh_token"), token.refresh, sizeof(token.refresh),
                                        &token.refresh_len) ||
                    !update_token_usable(str_make(token.refresh, token.refresh_len)))) {
        token.refresh_len = 0;
        token.refresh[0] = 0;
    }
    update_forget_response(w);
    arena_restore(mark);
    String e = str_make(error, error_len);
    if (granted) {
        update_device_end(w);
        update_fetch_login(w, str_make(token.token, token.token_len), token.login, sizeof(token.login), &token.login_len);
        update_signed_in(w, &token);
        memset(&token, 0, sizeof(token));
        return;
    }
    if (!has_error || e == STR("authorization_pending")) {
        // A network hiccup is retried until the code expires.
        w->device_next = now + w->device_interval_ms;
        return;
    }
    if (e == STR("slow_down")) {
        u32 asked = interval >= 1 && interval <= 120 ? (u32)interval * 1000u : 0u;
        w->device_interval_ms = MAX(w->device_interval_ms + 5000u, asked);
        w->device_next = now + w->device_interval_ms;
        return;
    }
    update_device_end(w);
    update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT,
               e == STR("access_denied")   ? "Signing in was cancelled on GitHub."
               : e == STR("expired_token") ? "The sign-in code expired. Sign in again."
                                           : "GitHub did not accept the sign-in.");
}

static void update_sign_out(UpdateWorker* w) {
    update_device_end(w);
    memset(&w->token, 0, sizeof(w->token));
    w->etag_len = 0;
    ArenaMark mark = arena_mark(&w->scratch);
    String path = update_token_path(&w->scratch, str_cstr(w->data_dir));
    if (path.len) platform_delete_file(&w->scratch, path);
    arena_restore(mark);
    update_say(w, UPDATE_STATUS_SIGNED_OUT, "Signed out. Sign in to GitHub to get updates.");
}

static void update_started(UpdateWorker* w) {
    if (!w->build) return;
    if (w->settings.trial == w->build) {
        w->settings.trial = 0;
        update_settings_save(&w->scratch, str_cstr(w->data_dir), &w->settings);
    }
    // The previous build is no longer needed (it may still run elsewhere:
    // then it stays until a later launch).
    ArenaMark mark = arena_mark(&w->scratch);
    String exe = str_cstr(w->exe);
    String old = update_sibling_path(&w->scratch, exe, ".old");
    String bad = update_sibling_path(&w->scratch, exe, ".bad");
    if (old.len) platform_delete_file(&w->scratch, old);
    if (bad.len) platform_delete_file(&w->scratch, bad);
    arena_restore(mark);
}

static void update_install(UpdateWorker* w) {
    if (!w->build || !w->install_dir[0] || w->report.installed) return;
    u32 previous = w->report.status;
    update_say(w, UPDATE_STATUS_INSTALLING, "Installing...");
    update_publish(w);
    ArenaMark mark = arena_mark(&w->scratch);
    String dir = str_cstr(w->install_dir);
    String parent = path_directory(dir);
    String target = str_concat3(&w->scratch, dir, STR(PATH_SEP_STR), str_cstr(w->exe_name));
    String fresh = update_sibling_path(&w->scratch, target, ".new");
    b32 ok = target.len && fresh.len && (!parent.len || platform_create_directory(&w->scratch, parent, 0)) &&
             platform_create_directory(&w->scratch, dir, 0) &&
             update_copy_file(w, str_cstr(w->exe), fresh);
    // The copy must be the running build, byte for byte.
    u8 a[SHA256_DIGEST_SIZE] = {};
    u8 b[SHA256_DIGEST_SIZE] = {};
    u64 size_a = 0, size_b = 0;
    if (ok) {
        ok = update_hash_file(&w->scratch, str_cstr(w->exe), w->file_buffer, UPDATE_FILE_BUFFER, a, &size_a) &&
             update_hash_file(&w->scratch, fresh, w->file_buffer, UPDATE_FILE_BUFFER, b, &size_b) &&
             size_a == size_b && update_digest_equal(a, b);
    }
    if (ok) ok = update_swap(w, fresh, target, 0);
    if (!ok) {
        if (fresh.len) platform_delete_file(&w->scratch, fresh);
        update_say(w, UPDATE_STATUS_FAILED, "Installing failed: the exe could not be copied to the install folder "
                                            "(an installed copy that is running cannot be replaced).");
        arena_restore(mark);
        return;
    }
    // The Start menu shortcut (a failure leaves the installed copy usable).
    b32 shortcut = 0;
    if (w->shortcut[0]) {
        String args[] = { STR("--shortcut"), target, str_cstr(w->shortcut) };
        s32 code = 1;
        shortcut = update_run(w, str_cstr(w->helper), args, ARRAY_COUNT(args), str_make("", 0), &code) && code == 0;
        update_forget_response(w);
    }
    update_set(w->restart_target, 0, sizeof(w->restart_target), target);
    w->report.install_done = 1;
    char message[UPDATE_MESSAGE_CAPACITY];
    snprintf(message, sizeof(message), "Installed to %.300s%s. Restart to run the installed copy.", w->install_dir,
             shortcut ? " with a Start menu shortcut" : " (the Start menu shortcut could not be made)");
    w->report.status = previous == UPDATE_STATUS_READY ? (u32)UPDATE_STATUS_READY
                       : w->token.token_len            ? (u32)UPDATE_STATUS_IDLE
                                                       : (u32)UPDATE_STATUS_SIGNED_OUT;
    snprintf(w->report.message, sizeof(w->report.message), "%s", message);
    arena_restore(mark);
}

static void update_restart(UpdateWorker* w, String arg) {
    String target = w->restart_target[0] ? str_cstr(w->restart_target) : str_cstr(w->exe);
    u32 length = 0;
    w->line[0] = 0;
    b32 ok = platform_append_argument(w->line, &length, sizeof(w->line), target) &&
             (!arg.len || platform_append_argument(w->line, &length, sizeof(w->line), arg));
    PlatformProcess p;
    memset(&p, 0, sizeof(p));
    ArenaMark mark = arena_mark(&w->scratch);
    ok = ok && platform_process_start(&p, &w->scratch, str_make(w->line, length), str_make("", 0), PLATFORM_PROCESS_GUI);
    arena_restore(mark);
    if (ok) {
        platform_process_close(&p);
        w->report.restarted = 1;
        update_say(w, w->report.status, "Restarting...");
    } else {
        update_say(w, UPDATE_STATUS_FAILED, "The new build could not be started.");
    }
}

// Reads the settings and the token, and cleans up what an interrupted
// download left.
static void update_load(UpdateWorker* w) {
    String data_dir = str_cstr(w->data_dir);
    if (data_dir.len) update_settings_load(&w->scratch, data_dir, &w->settings);
    else update_settings_default(&w->settings);
    ArenaMark mark = arena_mark(&w->scratch);
    String fresh = update_sibling_path(&w->scratch, str_cstr(w->exe), ".new");
    if (w->build && fresh.len) platform_delete_file(&w->scratch, fresh);
    String exe_dir = path_directory(str_cstr(w->exe));
    w->report.installed = w->install_dir[0] && str_eq_nocase(exe_dir, str_cstr(w->install_dir));
    arena_restore(mark);
    update_load_token(w);
    w->loaded = 1;
    if (!w->token.token_len) {
        update_say(w, UPDATE_STATUS_SIGNED_OUT, "Sign in to GitHub to get updates.");
    } else {
        update_say(w, UPDATE_STATUS_IDLE, "");
        // Local builds check only when asked.
        if (w->build && update_frequency_on_launch(w->settings.frequency)) w->next_check = update_now_ms();
        else update_schedule(w);
    }
    update_publish(w);
}

static void update_thread(void* data) {
    UpdateWorker* w = (UpdateWorker*)data;
    update_load(w);
    for (;;) {
        u64 now = update_now_ms();
        u64 due = 0;
        if (w->next_check) due = w->next_check;
        if (w->device_next && (!due || w->device_next < due)) due = w->device_next;
        if (!due) platform_semaphore_wait(&w->wake);
        else if (due > now) platform_semaphore_wait_ms(&w->wake, (u32)MIN(due - now, 0x7FFFFFFFull));
        if (atomic_load_u32(&w->quit)) break;

        update_lock(w);
        u32 pending = w->pending;
        w->pending = 0;
        char token[UPDATE_TOKEN_CAPACITY];
        u32 token_len = w->post_token_len;
        memcpy(token, w->post_token, token_len);
        memset(w->post_token, 0, sizeof(w->post_token));
        w->post_token_len = 0;
        u32 frequency = w->post_frequency;
        char restart[UPDATE_PATH_CAPACITY];
        u32 restart_len = w->post_restart_len;
        memcpy(restart, w->post_restart, restart_len);
        update_unlock(w);

        // In this order: what cancels comes before what starts.
        static const u32 order[] = {
            UPDATE_OP_SIGN_OUT, UPDATE_OP_DEVICE_CANCEL, UPDATE_OP_FREQUENCY, UPDATE_OP_DECLINE_INSTALL,
            UPDATE_OP_STARTED,  UPDATE_OP_SET_TOKEN,     UPDATE_OP_DEVICE_START, UPDATE_OP_OPEN_PAGE,
            UPDATE_OP_INSTALL,  UPDATE_OP_CHECK,         UPDATE_OP_RESTART,
        };
        for (u32 i = 0; i < ARRAY_COUNT(order) && !atomic_load_u32(&w->quit); ++i) {
            u32 op = order[i];
            if (!(pending & (1u << op))) continue;
            switch (op) {
            case UPDATE_OP_SIGN_OUT: update_sign_out(w); break;
            case UPDATE_OP_DEVICE_CANCEL:
                if (w->device_code_len) {
                    update_device_end(w);
                    update_say(w, w->token.token_len ? UPDATE_STATUS_IDLE : UPDATE_STATUS_SIGNED_OUT, "");
                }
                break;
            case UPDATE_OP_FREQUENCY:
                if (frequency < UPDATE_FREQUENCY_COUNT) {
                    w->settings.frequency = frequency;
                    update_settings_save(&w->scratch, str_cstr(w->data_dir), &w->settings);
                    update_schedule(w);
                }
                break;
            case UPDATE_OP_DECLINE_INSTALL:
                w->settings.install_declined = 1;
                update_settings_save(&w->scratch, str_cstr(w->data_dir), &w->settings);
                break;
            case UPDATE_OP_STARTED: update_started(w); break;
            case UPDATE_OP_SET_TOKEN: update_set_token(w, str_make(token, token_len)); break;
            case UPDATE_OP_DEVICE_START: update_device_start(w); break;
            case UPDATE_OP_OPEN_PAGE: update_open_page(w); break;
            case UPDATE_OP_INSTALL: update_install(w); break;
            case UPDATE_OP_CHECK: update_check(w, 1); break;
            case UPDATE_OP_RESTART: update_restart(w, str_make(restart, restart_len)); break;
            default: break;
            }
            ++w->report.op_count;
            update_publish(w);
        }
        memset(token, 0, sizeof(token));
        if (atomic_load_u32(&w->quit)) break;
        now = update_now_ms();
        if (w->device_next && now >= w->device_next) {
            update_device_poll(w);
            update_publish(w);
        }
        if (w->next_check && now >= w->next_check) {
            update_check(w, 0);
            update_publish(w);
        }
    }
}

u64 update_worker_memory_required(void) {
    return (u64)UPDATE_RESPONSE_CAPACITY + UPDATE_FILE_BUFFER + 2 * 64;
}

static b32 update_copy_config(char* dest, u32 capacity, String value) {
    if (value.len >= capacity) return 0;
    if (value.len) memcpy(dest, value.data, value.len);
    dest[value.len] = 0;
    return 1;
}

b32 update_worker_init(UpdateWorker* w, Arena* arena, const UpdateConfig* config, void (*notify)(void* user),
                       void* user) {
    memset(w, 0, sizeof(*w));
    w->notify = notify;
    w->user = user;
    w->build = config->version;
    if (!update_repository_usable(config->repository) || !config->curl.len || !config->helper.len ||
        !config->exe.len || !config->exe_name.len || !str_starts_with(config->api, STR("https://")) ||
        !str_starts_with(config->web, STR("https://"))) {
        return 0;
    }
    if (config->client_id.len && !update_client_id_usable(config->client_id)) return 0;
    b32 ok = update_copy_config(w->repository, sizeof(w->repository), config->repository) &&
             update_copy_config(w->client_id, sizeof(w->client_id), config->client_id) &&
             update_copy_config(w->curl, sizeof(w->curl), config->curl) &&
             update_copy_config(w->helper, sizeof(w->helper), config->helper) &&
             update_copy_config(w->browser, sizeof(w->browser), config->browser) &&
             update_copy_config(w->exe, sizeof(w->exe), config->exe) &&
             update_copy_config(w->exe_name, sizeof(w->exe_name), config->exe_name) &&
             update_copy_config(w->data_dir, sizeof(w->data_dir), config->data_dir) &&
             update_copy_config(w->install_dir, sizeof(w->install_dir), config->install_dir) &&
             update_copy_config(w->shortcut, sizeof(w->shortcut), config->shortcut) &&
             update_copy_config(w->api, sizeof(w->api), config->api) &&
             update_copy_config(w->web, sizeof(w->web), config->web);
    if (!ok) return 0;
    w->response = (char*)arena_push(arena, UPDATE_RESPONSE_CAPACITY, 64);
    w->file_buffer = (u8*)arena_push(arena, UPDATE_FILE_BUFFER, 64);
    if (!w->response || !w->file_buffer) return 0;
    arena_init(&w->scratch, w->scratch_block, sizeof(w->scratch_block), "update scratch");
    update_settings_default(&w->settings);
    w->report.status = UPDATE_STATUS_STARTING;
    w->report.frequency = w->settings.frequency;
    w->report.device_flow = w->client_id[0] != 0;
    memcpy(&w->shared, &w->report, sizeof(w->report));
    if (!platform_semaphore_init(&w->wake)) return 0;
    if (!platform_thread_start(&w->thread, update_thread, w)) {
        platform_semaphore_destroy(&w->wake);
        return 0;
    }
    w->started = 1;
    return 1;
}

void update_worker_shutdown(UpdateWorker* w) {
    if (!w->started) return;
    atomic_store_u32(&w->quit, 1);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->started = 0;
}

b32 update_worker_post(UpdateWorker* w, u32 op, String arg) {
    if (!w->started || op >= UPDATE_OP_COUNT) return 0;
    if (op == UPDATE_OP_SET_TOKEN && arg.len >= sizeof(w->post_token)) return 0;
    if (op == UPDATE_OP_RESTART && arg.len >= sizeof(w->post_restart)) return 0;
    u32 frequency = 0;
    if (op == UPDATE_OP_FREQUENCY && (!update_parse_u32(arg, &frequency) || frequency >= UPDATE_FREQUENCY_COUNT)) {
        return 0;
    }
    update_lock(w);
    w->pending |= 1u << op;
    if (op == UPDATE_OP_SET_TOKEN) {
        if (arg.len) memcpy(w->post_token, arg.data, arg.len);
        w->post_token_len = arg.len;
    } else if (op == UPDATE_OP_RESTART) {
        if (arg.len) memcpy(w->post_restart, arg.data, arg.len);
        w->post_restart_len = arg.len;
    } else if (op == UPDATE_OP_FREQUENCY) {
        w->post_frequency = frequency;
    }
    update_unlock(w);
    platform_semaphore_signal(&w->wake, 1);
    return 1;
}

b32 update_worker_take(UpdateWorker* w, u32* version, UpdateReport* out) {
    if (!w->started) return 0;
    update_lock(w);
    b32 changed = w->version != *version;
    if (changed) {
        memcpy(out, &w->shared, sizeof(*out));
        *version = w->version;
    }
    update_unlock(w);
    return changed;
}
