// search.cpp - the file/symbol index, its cache and the search thread.
#include "search.h"

#define SEARCH_CACHE_MAGIC     0x3158424Au // "JBX1"
#define SEARCH_CACHE_END       0x444E454Au // "JEND"
#define SEARCH_CACHE_VERSION   1u
#define SEARCH_MAX_PATH        4096u
#define SEARCH_PATH_ARENA      KB(256)
#define SEARCH_CHUNK           65536u
#define SEARCH_FIND_BUFFER     (SEARCH_CHUNK + SEARCH_MAX_QUERY + 2 * SEARCH_MAX_PREVIEW)
#define SEARCH_FIND_BATCH      32u

// ---------------------------------------------------------------------------
// Small helpers

static void spin_lock(volatile u32* lock) {
    u32 spins = 0;
    while (atomic_cas_u32(lock, 0, 1) != 0) {
        if (++spins < 64) cpu_relax();
        else platform_yield();
    }
}

static void spin_unlock(volatile u32* lock) {
    atomic_store_u32(lock, 0);
}

static void atomic_store_u64_(volatile u64* p, u64 v) {
    u64 old = atomic_load_u64(p);
    for (;;) {
        u64 seen = atomic_cas_u64(p, old, v);
        if (seen == old) break;
        old = seen;
    }
}

static inline char search_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    if (c == '\\') return '/';
    return c;
}

static inline b32 is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           (u8)c >= 0x80;
}

static inline u32 char_bit(char c) {
    c = search_lower(c);
    if (c >= 'a' && c <= 'z') return 1u << (c - 'a');
    if (c >= '0' && c <= '9') return 1u << 26;
    if (c == '_') return 1u << 27;
    if (c == '.') return 1u << 28;
    if (c == '/') return 1u << 29;
    if (c == ' ' || c == '\t') return 0;
    return 1u << 30;
}

u32 search_char_mask(const char* text, u32 len) {
    u32 mask = 0;
    for (u32 i = 0; i < len; ++i) mask |= char_bit(text[i]);
    return mask;
}

// ---------------------------------------------------------------------------
// Scoring

static inline b32 is_word_start(const char* c, u32 i) {
    if (i == 0) return 1;
    char p = c[i - 1];
    char x = c[i];
    if (!is_ident_char(p)) return 1;
    if (p == '_' && x != '_') return 1;
    if (p >= 'a' && p <= 'z' && x >= 'A' && x <= 'Z') return 1;
    if (!(p >= '0' && p <= '9') && x >= '0' && x <= '9') return 1;
    return 0;
}

s32 search_score(const char* q, u32 qlen, const char* c, u32 clen) {
    if (qlen == 0 || qlen > clen) return -1;
    // Contiguous match: exact > prefix > word start > anywhere.
    char q0 = q[0];
    u32 best = INVALID_INDEX;
    for (u32 i = 0; i + qlen <= clen; ++i) {
        if (search_lower(c[i]) != q0) continue;
        u32 k = 1;
        while (k < qlen && search_lower(c[i + k]) == q[k]) ++k;
        if (k < qlen) continue;
        if (best == INVALID_INDEX) best = i;
        if (is_word_start(c, i)) {
            best = i;
            break;
        }
    }
    s32 length_penalty = (s32)MIN(clen - qlen, 1000u);
    if (best != INVALID_INDEX) {
        if (best == 0 && qlen == clen) return 1000000;
        if (best == 0) return 900000 - length_penalty;
        if (is_word_start(c, best)) return 800000 - length_penalty - (s32)MIN(best, 1000u);
        return 700000 - length_penalty - (s32)MIN(best, 1000u);
    }
    // Subsequence: every query character in order, preferring word starts.
    s32 bonus = 0;
    u32 first = INVALID_INDEX;
    u32 prev = INVALID_INDEX;
    u32 j = 0;
    for (u32 k = 0; k < qlen; ++k) {
        char want = q[k];
        u32 hit = INVALID_INDEX;
        u32 boundary = INVALID_INDEX;
        for (u32 i = j; i < clen; ++i) {
            if (search_lower(c[i]) != want) continue;
            if (hit == INVALID_INDEX) hit = i;
            if (i == j && prev != INVALID_INDEX) break; // consecutive beats a boundary
            if (is_word_start(c, i)) {
                boundary = i;
                break;
            }
        }
        if (hit == INVALID_INDEX) return -1;
        u32 at = hit;
        if (boundary != INVALID_INDEX && !(hit == j && prev != INVALID_INDEX)) at = boundary;
        if (is_word_start(c, at)) bonus += 30;
        if (prev != INVALID_INDEX && at == prev + 1) bonus += 20;
        else if (prev != INVALID_INDEX) bonus -= (s32)MIN(at - prev, 20u);
        if (first == INVALID_INDEX) first = at;
        prev = at;
        j = at + 1;
    }
    return 100000 + bonus * 50 - length_penalty - (s32)MIN(first, 1000u);
}

// ---------------------------------------------------------------------------
// Init / shutdown

SearchConfig search_default_config(u32 logical_processors) {
    SearchConfig c;
    u32 threads = logical_processors > 1 ? logical_processors - 1 : 1;
    c.threads = MIN(threads, 12u);
    c.max_files = 256 * 1024;
    c.max_symbols = 4 * 1024 * 1024;
    c.file_chars = MB(32);
    c.name_chars = MB(48);
    c.worker_memory = MB(6);
    return c;
}

static u64 map_bytes(u32 entries) {
    u64 cap = 16;
    while (cap < (u64)entries * 2) cap <<= 1;
    return cap * (sizeof(u64) + sizeof(String) + sizeof(u32));
}

u64 search_memory_required(SearchConfig c) {
    if (!c.threads) c.threads = 1;
    c.threads = MIN(c.threads, (u32)SEARCH_MAX_THREADS);
    if (c.max_files > 0x40000000u || c.file_chars > 0xFFFFFFFFull || c.name_chars > 0xFFFFFFFFull)
        return ~(u64)0;
    u64 per_file = 9 * sizeof(u32) + 2 + sizeof(u32) + 3 * sizeof(u64);
    u64 per_symbol = 5 * sizeof(u32) + 2;
    u64 fixed = (u64)c.max_files * per_file + map_bytes(c.max_files) + c.file_chars +
                (u64)c.max_symbols * per_symbol + c.name_chars + 64 * 64 +
                (u64)c.threads * (SEARCH_FIND_BUFFER + SEARCH_PATH_ARENA +
                                  SEARCH_FIND_BATCH * sizeof(SearchResult));
    if (c.worker_memory > (~(u64)0 - fixed) / c.threads) return ~(u64)0;
    return fixed + (u64)c.threads * c.worker_memory;
}

static void index_thread(void* data);
static void search_thread(void* data);
static void find_thread(void* data);
static u32 find_file_tier(String path);

b32 search_init(SearchIndex* x, Arena* arena, SearchConfig config) {
    memset(x, 0, sizeof(*x));
    if (config.threads == 0) config.threads = 1;
    if (config.threads > SEARCH_MAX_THREADS) config.threads = SEARCH_MAX_THREADS;
    if (config.worker_memory < KB(512)) return 0;
    if (search_memory_required(config) == ~(u64)0) return 0;
    x->config = config;
    u32 nf = config.max_files;
    u32 ns = config.max_symbols;
    x->file_path = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_path_len = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_name = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_project = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_project_len = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_node = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_name_mask = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_path_mask = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_lang = ARENA_PUSH_ARRAY_NOZERO(arena, u8, nf);
    x->file_tier = ARENA_PUSH_ARRAY_NOZERO(arena, u8, nf);
    x->find_order = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_state = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_symbols = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_size = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_modified = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_chars = (char*)arena_push(arena, config.file_chars, 1);
    b32 map_ok = strmap_init(&x->file_map, arena, nf);
    x->symbol_name = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_name_len = ARENA_PUSH_ARRAY_NOZERO(arena, u8, ns);
    x->symbol_kind = ARENA_PUSH_ARRAY_NOZERO(arena, u8, ns);
    x->symbol_file = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_line = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_parent = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_mask = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->name_chars = (char*)arena_push(arena, config.name_chars, 1);
    b32 ok = map_ok && x->file_path && x->file_path_len && x->file_name && x->file_project && x->file_project_len &&
             x->file_node && x->file_name_mask && x->file_path_mask && x->file_lang && x->file_state &&
             x->file_symbols && x->file_size && x->file_modified && x->file_chars && x->symbol_name &&
             x->symbol_name_len && x->symbol_kind && x->symbol_file && x->symbol_line && x->symbol_parent &&
             x->symbol_mask && x->name_chars && x->file_tier && x->find_order;
    for (u32 i = 0; ok && i < config.threads; ++i) {
        SearchWorker* w = &x->workers[i];
        w->index = x;
        w->id = i;
        w->memory = (u8*)arena_push(arena, config.worker_memory, 64);
        w->memory_size = config.worker_memory;
        ok = w->memory != 0;
        SearchFindWorker* f = &x->find_workers[i];
        f->index = x;
        f->buffer = (u8*)arena_push(arena, SEARCH_FIND_BUFFER, 16);
        f->path_memory = (u8*)arena_push(arena, SEARCH_PATH_ARENA, 16);
        f->results = ARENA_PUSH_ARRAY_NOZERO(arena, SearchResult, SEARCH_FIND_BATCH);
        ok = ok && f->buffer && f->path_memory && f->results;
    }
    if (!ok) {
        memset(x, 0, sizeof(*x));
        return 0;
    }
    ok = platform_semaphore_init(&x->start_main) && platform_semaphore_init(&x->start_others) &&
         platform_semaphore_init(&x->search_wake);
    for (u32 i = 0; ok && i < config.threads; ++i)
        ok = platform_semaphore_init(&x->find_workers[i].wake);
    if (!ok) {
        platform_semaphore_destroy(&x->start_main);
        platform_semaphore_destroy(&x->start_others);
        platform_semaphore_destroy(&x->search_wake);
        for (u32 i = 0; i < config.threads; ++i)
            platform_semaphore_destroy(&x->find_workers[i].wake);
        memset(x, 0, sizeof(*x));
        return 0;
    }
    u32 started = 0;
    for (; started < config.threads; ++started) {
        if (!platform_thread_start(&x->workers[started].thread, index_thread, &x->workers[started])) break;
    }
    if (started == config.threads) {
        for (u32 i = 0; i < config.threads; ++i) {
            if (!platform_thread_start(&x->find_workers[i].thread, find_thread, &x->find_workers[i])) break;
            ++x->find_thread_count;
        }
    }
    b32 search_started = started == config.threads && x->find_thread_count == config.threads &&
                         platform_thread_start(&x->search_thread, search_thread, x);
    x->initialized = 1;
    if (!search_started) {
        // Empty handles are safe to join; retain the configured semaphore count.
        search_shutdown(x);
        memset(x, 0, sizeof(*x));
        return 0;
    }
    return 1;
}

void search_shutdown(SearchIndex* x) {
    if (!x->initialized) return;
    search_index_cancel(x);
    search_index_wait(x);
    atomic_store_u32(&x->search_hold, 1);
    while (atomic_load_u32(&x->search_busy)) platform_yield();
    atomic_store_u32(&x->shutdown, 1);
    u32 threads = x->config.threads;
    if (threads) {
        platform_semaphore_signal(&x->start_main, 1);
        if (threads > 1) platform_semaphore_signal(&x->start_others, threads - 1);
    }
    platform_semaphore_signal(&x->search_wake, 1);
    for (u32 i = 0; i < x->find_thread_count; ++i)
        platform_semaphore_signal(&x->find_workers[i].wake, 1);
    for (u32 i = 0; i < threads; ++i) {
        if (x->workers[i].thread.handle) platform_thread_join(&x->workers[i].thread);
        if (x->find_workers[i].thread.handle) platform_thread_join(&x->find_workers[i].thread);
        platform_semaphore_destroy(&x->find_workers[i].wake);
    }
    if (x->search_thread.handle) platform_thread_join(&x->search_thread);
    platform_semaphore_destroy(&x->start_main);
    platform_semaphore_destroy(&x->start_others);
    platform_semaphore_destroy(&x->search_wake);
    x->initialized = 0;
}

// ---------------------------------------------------------------------------
// Accessors

String search_file_path(SearchIndex* x, u32 f) {
    if (f >= x->file_count) return str_make("", 0);
    return str_make(x->file_chars + x->file_path[f], x->file_path_len[f]);
}

String search_file_name(SearchIndex* x, u32 f) {
    if (f >= x->file_count) return str_make("", 0);
    return str_make(x->file_chars + x->file_path[f] + x->file_name[f], x->file_path_len[f] - x->file_name[f]);
}

String search_file_project(SearchIndex* x, u32 f) {
    if (f >= x->file_count) return str_make("", 0);
    return str_make(x->file_chars + x->file_project[f], x->file_project_len[f]);
}

String search_symbol_name(SearchIndex* x, u32 s) {
    if (s >= atomic_load_u32(&x->symbol_count)) return str_make("", 0);
    return str_make(x->name_chars + x->symbol_name[s], x->symbol_name_len[s]);
}

static inline b32 symbol_alive(SearchIndex* x, u32 s) {
    u64 range = atomic_load_u64(&x->file_symbols[x->symbol_file[s]]);
    return s - (u32)(range >> 32) < (u32)range;
}

b32 search_symbol_alive(SearchIndex* x, u32 s) {
    if (s >= atomic_load_u32(&x->symbol_count)) return 0;
    return symbol_alive(x, s);
}

void search_progress(SearchIndex* x, SearchProgress* out) {
    memset(out, 0, sizeof(*out));
    if (!x->initialized) return;
    out->state = atomic_load_u32(&x->state);
    out->files = x->file_count;
    out->source_files = x->source_file_count;
    out->files_done = atomic_load_u32(&x->files_done);
    out->files_parsed = atomic_load_u32(&x->files_parsed);
    out->bytes_parsed = atomic_load_u64(&x->bytes_parsed);
    out->files_reused = atomic_load_u32(&x->files_reused);
    out->files_skipped = atomic_load_u32(&x->files_skipped);
    out->symbols = atomic_load_u32(&x->symbol_count);
    out->cache_loaded = atomic_load_u32(&x->cache_loaded);
    out->truncated = atomic_load_u32(&x->truncated);
}

// ---------------------------------------------------------------------------
// Publishing symbols

// Copies a name collapsing whitespace ("operator ==" -> "operator==", but
// "operator bool" keeps its space). Returns the length written.
static u32 copy_name(char* dest, const char* src, u32 len) {
    u32 out = 0;
    b32 space = 0;
    for (u32 i = 0; i < len && out < SEARCH_MAX_NAME; ++i) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            space = 1;
            continue;
        }
        if (space && out && is_ident_char(dest[out - 1]) && is_ident_char(c)) {
            dest[out++] = ' ';
            if (out == SEARCH_MAX_NAME) break;
        }
        dest[out++] = c;
        space = 0;
    }
    return out;
}

static void retire_file(SearchIndex* x, u32 f) {
    u64 range = atomic_load_u64(&x->file_symbols[f]);
    if ((u32)range) {
        atomic_store_u64_(&x->file_symbols[f], 0);
        atomic_add_u32(&x->version, 1);
    }
}

// Appends the scanned symbols of file `f` and makes them its live range.
static b32 publish_scanned(SearchIndex* x, u32 f, const char* text, ScannedSymbol* syms, u32 n) {
    u64 bytes = 0;
    for (u32 i = 0; i < n; ++i) bytes += MIN(syms[i].name_len, (u32)SEARCH_MAX_NAME);
    spin_lock(&x->publish_lock);
    u32 base = x->symbol_count;
    if ((u64)base + n > x->config.max_symbols || x->name_chars_used + bytes > x->config.name_chars) {
        spin_unlock(&x->publish_lock);
        atomic_store_u32(&x->truncated, 1);
        return 0;
    }
    u64 used = x->name_chars_used;
    for (u32 i = 0; i < n; ++i) {
        ScannedSymbol* s = &syms[i];
        u32 at = base + i;
        char* dest = x->name_chars + used;
        u32 len = copy_name(dest, text + s->name_start, s->name_len);
        x->symbol_name[at] = (u32)used;
        x->symbol_name_len[at] = (u8)len;
        x->symbol_kind[at] = s->kind;
        x->symbol_file[at] = f;
        x->symbol_line[at] = s->line;
        x->symbol_parent[at] = s->parent < n ? base + s->parent : INVALID_INDEX;
        x->symbol_mask[at] = search_char_mask(dest, len);
        used += len;
    }
    x->name_chars_used = used;
    u64 old = atomic_load_u64(&x->file_symbols[f]);
    // The new range becomes visible before the symbols do, so a reader never
    // sees a published symbol whose file does not claim it yet.
    atomic_store_u64_(&x->file_symbols[f], ((u64)base << 32) | n);
    if ((u32)old) atomic_add_u32(&x->version, 1);
    atomic_store_u32(&x->symbol_count, base + n);
    spin_unlock(&x->publish_lock);
    return 1;
}

// ---------------------------------------------------------------------------
// Cache

struct CacheReader {
    PlatformFile file;
    u64 remaining;  // bytes not yet read from the file
    u8* buf;
    u32 cap;
    u32 pos;
    u32 len;
};

static b32 reader_ensure(CacheReader* r, u32 n) {
    if (r->len - r->pos >= n) return 1;
    if (n > r->cap) return 0;
    u32 keep = r->len - r->pos;
    memmove(r->buf, r->buf + r->pos, keep);
    r->pos = 0;
    r->len = keep;
    u64 want = MIN((u64)(r->cap - keep), r->remaining);
    if (want) {
        if (!platform_file_read(&r->file, r->buf + keep, want)) return 0;
        r->len += (u32)want;
        r->remaining -= want;
    }
    return r->len - r->pos >= n;
}

static inline u32 read_u32(CacheReader* r) {
    u32 v;
    memcpy(&v, r->buf + r->pos, 4);
    r->pos += 4;
    return v;
}

static inline u64 read_u64(CacheReader* r) {
    u64 v;
    memcpy(&v, r->buf + r->pos, 8);
    r->pos += 8;
    return v;
}

static b32 load_cache(SearchIndex* x, SearchWorker* w, Arena* path_arena) {
    if (!x->cache_path_len) return 0;
    CacheReader r;
    memset(&r, 0, sizeof(r));
    PlatformFileInfo info;
    ArenaMark mark = arena_mark(path_arena);
    b32 opened = platform_file_open_read(path_arena, str_make(x->cache_path, x->cache_path_len), &r.file, &info);
    arena_restore(mark);
    if (!opened) {
        atomic_store_u32(&x->dirty, 1);
        return 0;
    }
    r.remaining = info.size;
    r.buf = w->memory + SEARCH_PATH_ARENA;
    r.cap = (u32)MIN(w->memory_size - SEARCH_PATH_ARENA, (u64)MB(1));
    b32 ok = reader_ensure(&r, 16) && read_u32(&r) == SEARCH_CACHE_MAGIC && read_u32(&r) == SEARCH_CACHE_VERSION;
    u32 records = ok ? read_u32(&r) : 0;
    if (ok) read_u32(&r);
    u32 used_records = 0;
    for (u32 rec = 0; ok && rec < records; ++rec) {
        if (atomic_load_u32(&x->cancel)) {
            ok = 0;
            break;
        }
        if (!reader_ensure(&r, 24)) { ok = 0; break; }
        u32 path_len = read_u32(&r);
        u32 count = read_u32(&r);
        u64 size = read_u64(&r);
        u64 modified = read_u64(&r);
        if (path_len == 0 || path_len > SEARCH_MAX_PATH || count > (1u << 24) || !reader_ensure(&r, path_len)) {
            ok = 0;
            break;
        }
        u32 f = strmap_get(&x->file_map, str_make((const char*)r.buf + r.pos, path_len));
        r.pos += path_len;
        b32 take = f != INVALID_INDEX && x->file_lang[f] != SOURCE_NONE && x->file_state[f] == SEARCH_FILE_PENDING;
        spin_lock(&x->publish_lock);
        u32 base = x->symbol_count;
        u64 used = x->name_chars_used;
        if (take && (u64)base + count > x->config.max_symbols) {
            take = 0;
            atomic_store_u32(&x->truncated, 1);
        }
        for (u32 i = 0; i < count; ++i) {
            if (!reader_ensure(&r, 10)) { ok = 0; break; }
            u32 line = read_u32(&r);
            u32 parent = read_u32(&r);
            u8 kind = r.buf[r.pos++];
            u8 len = r.buf[r.pos++];
            if (kind >= SYMBOL_KIND_COUNT || len == 0 || (parent != INVALID_INDEX && parent >= count) ||
                !reader_ensure(&r, len)) {
                ok = 0;
                break;
            }
            if (take && used + len > x->config.name_chars) {
                take = 0;
                atomic_store_u32(&x->truncated, 1);
            }
            if (take) {
                u32 at = base + i;
                char* dest = x->name_chars + used;
                memcpy(dest, r.buf + r.pos, len);
                x->symbol_name[at] = (u32)used;
                x->symbol_name_len[at] = len;
                x->symbol_kind[at] = kind;
                x->symbol_file[at] = f;
                x->symbol_line[at] = line;
                x->symbol_parent[at] = parent == INVALID_INDEX ? INVALID_INDEX : base + parent;
                x->symbol_mask[at] = search_char_mask(dest, len);
                used += len;
            }
            r.pos += len;
        }
        if (ok && take) {
            x->name_chars_used = used;
            x->file_size[f] = size;
            x->file_modified[f] = modified;
            atomic_store_u64_(&x->file_symbols[f], ((u64)base << 32) | count);
            atomic_store_u32(&x->file_state[f], SEARCH_FILE_CACHED);
            atomic_store_u32(&x->symbol_count, base + count);
            ++used_records;
        }
        spin_unlock(&x->publish_lock);
        if (ok && !take) atomic_store_u32(&x->dirty, 1); // a stale record: rewrite without it
    }
    if (ok) ok = reader_ensure(&r, 4) && read_u32(&r) == SEARCH_CACHE_END;
    platform_file_close(&r.file);
    if (!ok) atomic_store_u32(&x->dirty, 1);
    atomic_store_u32(&x->cache_loaded, used_records > 0);
    return ok;
}

struct CacheWriter {
    PlatformFile file;
    u8* buf;
    u32 cap;
    u32 len;
    b32 ok;
};

static void writer_flush(CacheWriter* w) {
    if (w->ok && w->len) w->ok = platform_file_write(&w->file, w->buf, w->len);
    w->len = 0;
}

static void writer_put(CacheWriter* w, const void* data, u32 size) {
    if (w->len + size > w->cap) writer_flush(w);
    if (!w->ok || size > w->cap) {
        w->ok = 0;
        return;
    }
    memcpy(w->buf + w->len, data, size);
    w->len += size;
}

static void writer_u32(CacheWriter* w, u32 v) { writer_put(w, &v, 4); }
static void writer_u64(CacheWriter* w, u64 v) { writer_put(w, &v, 8); }

static void write_cache(SearchIndex* x, SearchWorker* worker, Arena* path_arena) {
    String path = str_make(x->cache_path, x->cache_path_len);
    ArenaMark mark = arena_mark(path_arena);
    String dir = path_directory(path);
    if (dir.len) platform_create_directory(path_arena, dir);
    String temp = str_concat(path_arena, path, STR(".tmp"));
    CacheWriter w;
    memset(&w, 0, sizeof(w));
    w.buf = worker->memory + SEARCH_PATH_ARENA;
    w.cap = (u32)MIN(worker->memory_size - SEARCH_PATH_ARENA, (u64)MB(1));
    w.ok = temp.len && platform_file_create(path_arena, temp, &w.file);
    if (!w.ok) {
        arena_restore(mark);
        return;
    }
    u32 records = 0;
    for (u32 f = 0; f < x->file_count; ++f) {
        u32 state = x->file_state[f];
        records += x->file_lang[f] != SOURCE_NONE && (state == SEARCH_FILE_DONE || state == SEARCH_FILE_CACHED);
    }
    writer_u32(&w, SEARCH_CACHE_MAGIC);
    writer_u32(&w, SEARCH_CACHE_VERSION);
    writer_u32(&w, records);
    writer_u32(&w, 0);
    for (u32 f = 0; f < x->file_count && w.ok; ++f) {
        u32 state = x->file_state[f];
        if (x->file_lang[f] == SOURCE_NONE || (state != SEARCH_FILE_DONE && state != SEARCH_FILE_CACHED)) continue;
        u64 range = x->file_symbols[f];
        u32 first = (u32)(range >> 32);
        u32 count = (u32)range;
        writer_u32(&w, x->file_path_len[f]);
        writer_u32(&w, count);
        writer_u64(&w, x->file_size[f]);
        writer_u64(&w, x->file_modified[f]);
        writer_put(&w, x->file_chars + x->file_path[f], x->file_path_len[f]);
        for (u32 i = 0; i < count; ++i) {
            u32 s = first + i;
            u32 parent = x->symbol_parent[s];
            u8 head[10];
            u32 line = x->symbol_line[s];
            u32 local = parent == INVALID_INDEX ? INVALID_INDEX : parent - first;
            memcpy(head, &line, 4);
            memcpy(head + 4, &local, 4);
            head[8] = x->symbol_kind[s];
            head[9] = x->symbol_name_len[s];
            writer_put(&w, head, 10);
            writer_put(&w, x->name_chars + x->symbol_name[s], x->symbol_name_len[s]);
        }
    }
    writer_u32(&w, SEARCH_CACHE_END);
    writer_flush(&w);
    platform_file_close(&w.file);
    if (w.ok && platform_replace_file(path_arena, temp, path)) atomic_store_u32(&x->dirty, 0);
    arena_restore(mark);
}

// ---------------------------------------------------------------------------
// Indexing

static void index_files(SearchIndex* x, SearchWorker* w, Arena* path_arena) {
    u64 avail = w->memory_size - SEARCH_PATH_ARENA;
    u32 sym_cap = (u32)((avail / 5) / sizeof(ScannedSymbol));
    ScannedSymbol* syms = (ScannedSymbol*)(w->memory + SEARCH_PATH_ARENA);
    u8* content = (u8*)(syms + sym_cap);
    u64 content_cap = w->memory_size - (u64)(content - w->memory) - 1;
    for (;;) {
        if (atomic_load_u32(&x->cancel)) break;
        u32 f = atomic_add_u32(&x->next_file, 1);
        if (f >= x->file_count) break;
        SourceLanguage lang = (SourceLanguage)x->file_lang[f];
        if (lang == SOURCE_NONE) continue;
        String path = search_file_path(x, f);
        ArenaMark mark = arena_mark(path_arena);
        if (x->file_state[f] == SEARCH_FILE_CACHED) {
            PlatformFileInfo info;
            if (platform_file_info(path_arena, path, &info) && info.size == x->file_size[f] &&
                info.modified == x->file_modified[f]) {
                arena_restore(mark);
                atomic_store_u32(&x->file_state[f], SEARCH_FILE_DONE);
                atomic_add_u32(&x->files_reused, 1);
                atomic_add_u32(&x->files_done, 1);
                continue;
            }
        }
        atomic_store_u32(&x->dirty, 1);
        PlatformFile file;
        PlatformFileInfo info;
        b32 ok = platform_file_open_read(path_arena, path, &file, &info);
        arena_restore(mark);
        if (ok) {
            if (info.size > content_cap) ok = 0;
            else ok = platform_file_read(&file, content, info.size);
            platform_file_close(&file);
        }
        u32 n = 0;
        if (ok) {
            u8* text = content;
            u64 size = info.size;
            if (size >= 3 && text[0] == 0xEF && text[1] == 0xBB && text[2] == 0xBF) {
                text += 3; // UTF-8 BOM (offsets stay relative to `text`)
                size -= 3;
            } else if (size >= 2 && ((text[0] == 0xFF && text[1] == 0xFE) || (text[0] == 0xFE && text[1] == 0xFF))) {
                // UTF-16: keep the ASCII code units, which is all identifiers need.
                u32 low = text[0] == 0xFF ? 0 : 1;
                u64 units = (size - 2) / 2;
                for (u64 i = 0; i < units; ++i) {
                    u8 lo = text[2 + i * 2 + low];
                    u8 hi = text[2 + i * 2 + (1 - low)];
                    text[i] = hi ? (u8)'?' : lo;
                }
                size = units;
            }
            b32 truncated = 0;
            n = symbols_scan(str_make((const char*)text, (u32)size), lang, syms, sym_cap, &truncated);
            if (truncated) atomic_store_u32(&x->truncated, 1);
            ok = publish_scanned(x, f, (const char*)text, syms, n);
        }
        if (ok) {
            x->file_size[f] = info.size;
            x->file_modified[f] = info.modified;
            atomic_store_u32(&x->file_state[f], SEARCH_FILE_DONE);
            atomic_add_u32(&x->files_parsed, 1);
            atomic_add_u64(&x->bytes_parsed, info.size);
        } else {
            retire_file(x, f);
            atomic_store_u32(&x->file_state[f], SEARCH_FILE_FAILED);
            atomic_add_u32(&x->files_skipped, 1);
        }
        atomic_add_u32(&x->files_done, 1);
    }
}

static void index_thread(void* data) {
    SearchWorker* w = (SearchWorker*)data;
    SearchIndex* x = w->index;
    platform_thread_lower_priority();
    Arena path_arena;
    arena_init(&path_arena, w->memory, SEARCH_PATH_ARENA, "search path");
    for (;;) {
        platform_semaphore_wait(w->id == 0 ? &x->start_main : &x->start_others);
        if (atomic_load_u32(&x->shutdown)) break;
        if (w->id == 0) {
            if (!atomic_load_u32(&x->cancel)) load_cache(x, w, &path_arena);
            if (x->config.threads > 1) platform_semaphore_signal(&x->start_others, x->config.threads - 1);
        }
        index_files(x, w, &path_arena);
        if (atomic_add_u32(&x->active, (u32)-1) == 1) {
            // Last one out: persist what was learned (also after a cancel).
            if (atomic_load_u32(&x->dirty) && x->cache_path_len) write_cache(x, w, &path_arena);
            atomic_store_u32(&x->state, SEARCH_STATE_READY);
            atomic_store_u32(&x->busy, 0);
        }
    }
}

void search_index_cancel(SearchIndex* x) {
    if (x->initialized) atomic_store_u32(&x->cancel, 1);
}

void search_index_wait(SearchIndex* x) {
    if (!x->initialized) return;
    while (atomic_load_u32(&x->busy)) platform_sleep_ms(1);
}

static void hold_search_thread(SearchIndex* x) {
    atomic_store_u32(&x->search_hold, 1);
    while (atomic_load_u32(&x->search_busy)) platform_yield();
}

static void reset_index(SearchIndex* x, u32 state) {
    x->file_count = 0;
    x->source_file_count = 0;
    memset(x->find_tier_begin, 0, sizeof(x->find_tier_begin));
    x->file_chars_used = 0;
    memset(x->file_map.hashes, 0, (u64)x->file_map.capacity * sizeof(u64));
    x->file_map.count = 0;
    x->name_chars_used = 0;
    atomic_store_u32(&x->symbol_count, 0);
    atomic_store_u32(&x->next_file, 0);
    atomic_store_u32(&x->files_done, 0);
    atomic_store_u32(&x->files_parsed, 0);
    atomic_store_u64(&x->bytes_parsed, 0);
    atomic_store_u32(&x->files_reused, 0);
    atomic_store_u32(&x->files_skipped, 0);
    atomic_store_u32(&x->cache_loaded, 0);
    atomic_store_u32(&x->dirty, 0);
    atomic_store_u32(&x->truncated, 0);
    atomic_store_u32(&x->cancel, 0);
    atomic_add_u32(&x->version, 1);
    atomic_store_u32(&x->state, state);
    spin_lock(&x->results_lock);
    x->result_count = 0;
    atomic_store_u32(&x->searching, 0);
    atomic_add_u32(&x->results_version, 1);
    spin_unlock(&x->results_lock);
}

static b32 push_chars(SearchIndex* x, String s, u32* out_offset) {
    if (x->file_chars_used + s.len > x->config.file_chars) return 0;
    *out_offset = (u32)x->file_chars_used;
    memcpy(x->file_chars + x->file_chars_used, s.data, s.len);
    x->file_chars_used += s.len;
    return 1;
}

static void replace_query_results(SearchIndex* x) {
    spin_lock(&x->results_lock);
    x->result_seq = atomic_add_u32(&x->query_seq, 1) + 1;
    x->result_count = 0;
    x->searching = 1;
    ++x->results_version;
    spin_unlock(&x->results_lock);
}

static void release_search_thread(SearchIndex* x) {
    atomic_store_u32(&x->search_hold, 0);
    spin_lock(&x->query_lock);
    b32 rerun = x->query_len > 0;
    if (rerun) replace_query_results(x);
    spin_unlock(&x->query_lock);
    if (rerun) platform_semaphore_signal(&x->search_wake, 1);
}

void search_index_clear(SearchIndex* x) {
    if (!x->initialized) return;
    search_index_cancel(x);
    search_index_wait(x);
    hold_search_thread(x);
    reset_index(x, SEARCH_STATE_EMPTY);
    release_search_thread(x);
}

void search_index_begin(SearchIndex* x, Tree* tree, Solution* sol, String cache_path) {
    if (!x->initialized) return;
    search_index_cancel(x);
    search_index_wait(x);
    hold_search_thread(x);
    reset_index(x, SEARCH_STATE_INDEXING);

    x->cache_path_len = 0;
    if (cache_path.len < sizeof(x->cache_path)) {
        memcpy(x->cache_path, cache_path.data, cache_path.len);
        x->cache_path[cache_path.len] = 0;
        x->cache_path_len = cache_path.len;
    }

    // Files in tree order. The project label of a file is that of its
    // nearest project ancestor.
    u32 project_node = INVALID_INDEX;
    u32 project_offset = 0, project_len = 0;
    for (u32 node = 0; node < tree->count; ++node) {
        TreeNode* n = &tree->nodes[node];
        if (n->kind != NODE_FILE && n->kind != NODE_SOLUTION_FILE && n->kind != NODE_PROJECT &&
            n->kind != NODE_SOLUTION) {
            continue;
        }
        String path = tree_node_path(tree, sol, node);
        if (path.len == 0 || path.len > SEARCH_MAX_PATH) continue;
        if (x->file_count >= x->config.max_files) {
            atomic_store_u32(&x->truncated, 1);
            break;
        }
        u32 f = x->file_count;
        u64 chars_before = x->file_chars_used;
        u32 offset;
        if (!push_chars(x, path, &offset)) {
            if (strmap_get(&x->file_map, path) != INVALID_INDEX) continue;
            atomic_store_u32(&x->truncated, 1);
            break;
        }
        String stored = str_make(x->file_chars + offset, path.len);
        u32 existing = strmap_get_or_insert(&x->file_map, stored, f);
        if (existing != f) {
            x->file_chars_used = chars_before;
            if (existing == INVALID_INDEX) {
                atomic_store_u32(&x->truncated, 1);
                break;
            }
            continue;
        }
        u32 owner = INVALID_INDEX;
        for (u32 p = n->kind == NODE_PROJECT ? node : n->parent; p < tree->count; p = tree->nodes[p].parent) {
            if (tree->nodes[p].kind == NODE_PROJECT) {
                owner = p;
                break;
            }
            if (p == 0) break;
        }
        if (owner != project_node) {
            project_node = owner;
            project_len = 0;
            if (owner != INVALID_INDEX && push_chars(x, tree->nodes[owner].label, &project_offset)) {
                project_len = tree->nodes[owner].label.len;
            }
        }
        String name = path_file_name(stored);
        x->file_path[f] = offset;
        x->file_path_len[f] = path.len;
        x->file_name[f] = (u32)(name.data - stored.data);
        x->file_project[f] = project_offset;
        x->file_project_len[f] = owner != INVALID_INDEX ? project_len : 0;
        x->file_node[f] = node;
        x->file_name_mask[f] = search_char_mask(name.data, name.len);
        x->file_path_mask[f] = search_char_mask(stored.data, stored.len);
        x->file_lang[f] = (u8)source_language_from_path(stored);
        x->file_tier[f] = (u8)find_file_tier(stored);
        if (x->file_tier[f] < 3) ++x->find_tier_begin[x->file_tier[f] + 1];
        x->file_state[f] = SEARCH_FILE_PENDING;
        x->file_symbols[f] = 0;
        x->file_size[f] = 0;
        x->file_modified[f] = 0;
        x->source_file_count += x->file_lang[f] != SOURCE_NONE;
        x->file_count = f + 1;
    }

    for (u32 i = 1; i < ARRAY_COUNT(x->find_tier_begin); ++i)
        x->find_tier_begin[i] += x->find_tier_begin[i - 1];
    u32 next[3];
    memcpy(next, x->find_tier_begin, sizeof(next));
    for (u32 f = 0; f < x->file_count; ++f) {
        u32 tier = x->file_tier[f];
        if (tier < 3) x->find_order[next[tier]++] = f;
    }
    if (x->config.threads) {
        atomic_store_u32(&x->busy, 1);
        atomic_store_u32(&x->active, x->config.threads);
        platform_semaphore_signal(&x->start_main, 1);
    } else {
        atomic_store_u32(&x->state, SEARCH_STATE_READY);
    }
    release_search_thread(x);
}

// ---------------------------------------------------------------------------
// Searching

void search_query(SearchIndex* x, SearchMode mode, String text) {
    if (!x->initialized) return;
    spin_lock(&x->query_lock);
    u32 len = 0;
    for (u32 i = 0; i < text.len && len < SEARCH_MAX_QUERY; ++i) {
        char c = text.data[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        x->query_text[len++] = search_lower(c);
    }
    x->query_len = len;
    x->query_mode = (u32)mode;
    x->query_file = INVALID_INDEX;
    replace_query_results(x);
    spin_unlock(&x->query_lock);
    platform_semaphore_signal(&x->search_wake, 1);
}

void search_find_query(SearchIndex* x, SearchMode mode, u32 file, String text) {
    if (!x->initialized || (mode != SEARCH_FIND_CURRENT && mode != SEARCH_FIND_ALL)) return;
    spin_lock(&x->query_lock);
    u32 len = MIN(text.len, (u32)SEARCH_MAX_QUERY);
    while (len && len < text.len && ((u8)text.data[len] & 0xC0) == 0x80) --len;
    for (u32 i = 0; i < len; ++i) {
        char c = text.data[i];
        x->query_text[i] = c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
    }
    x->query_len = len;
    x->query_mode = (u32)mode;
    x->query_file = file;
    replace_query_results(x);
    spin_unlock(&x->query_lock);
    platform_semaphore_signal(&x->search_wake, 1);
}

u32 search_results(SearchIndex* x, SearchResult* out, u32 capacity, u32* version, b32* searching) {
    if (!x->initialized) {
        if (version) *version = 0;
        if (searching) *searching = 0;
        return 0;
    }
    spin_lock(&x->results_lock);
    u32 seq = atomic_load_u32(&x->query_seq);
    u32 n = x->result_seq == seq ? MIN(x->result_count, capacity) : 0;
    memcpy(out, x->results, n * sizeof(SearchResult));
    if (version) *version = x->results_version;
    if (searching) *searching = x->searching || x->result_seq != seq;
    spin_unlock(&x->results_lock);
    return n;
}

void search_wait_results(SearchIndex* x) {
    if (!x->initialized) return;
    for (;;) {
        b32 searching;
        SearchResult dummy;
        search_results(x, &dummy, 0, 0, &searching);
        if (!searching) break;
        platform_sleep_ms(1);
    }
}

struct Query {
    char text[SEARCH_MAX_QUERY];
    u32  len;
    u32  mask;
    // Symbols: "Outer::name" or "Outer.name" splits into parent and name.
    char parent[SEARCH_MAX_QUERY];
    u32  parent_len;
    u32  mode;
    u32  file;
    b32  match_path;
    u32  seq;
    u32  skip[256];
};

static inline b32 better(const SearchResult& a, const SearchResult& b) {
    return a.score > b.score || (a.score == b.score && a.item < b.item);
}

static void top_insert(SearchIndex* x, u32 item, s32 score) {
    SearchResult r = { item, score, 0, 0, {} };
    u32 n = x->top_count;
    if (n == SEARCH_MAX_RESULTS) {
        if (!better(r, x->top[n - 1])) return;
        --n;
    }
    u32 i = n;
    while (i > 0 && better(r, x->top[i - 1])) {
        x->top[i] = x->top[i - 1];
        --i;
    }
    x->top[i] = r;
    x->top_count = n + 1;
}

static void publish_results(SearchIndex* x, u32 seq, b32 searching) {
    spin_lock(&x->results_lock);
    if (seq == atomic_load_u32(&x->query_seq)) {
        memcpy(x->results, x->top, x->top_count * sizeof(SearchResult));
        x->result_count = x->top_count;
        x->result_seq = seq;
        x->searching = searching;
        ++x->results_version;
    }
    spin_unlock(&x->results_lock);
}

static b32 interrupted(SearchIndex* x, u32 seq) {
    return atomic_load_u32(&x->query_seq) != seq || atomic_load_u32(&x->search_hold) ||
           atomic_load_u32(&x->shutdown);
}

static s32 kind_bonus(u32 kind) {
    switch (kind) {
    case SYMBOL_CLASS: case SYMBOL_STRUCT: case SYMBOL_UNION: case SYMBOL_INTERFACE: case SYMBOL_ENUM: return 6;
    case SYMBOL_TYPEDEF: case SYMBOL_NAMESPACE: return 4;
    case SYMBOL_FUNCTION: return 3;
    case SYMBOL_PROPERTY: case SYMBOL_MACRO: return 2;
    default: return 0;
    }
}

static b32 scan_files(SearchIndex* x, Query* q, u32 begin, u32 end) {
    b32 changed = 0;
    const u32* masks = q->match_path ? x->file_path_mask : x->file_name_mask;
    for (u32 f = begin; f < end; ++f) {
        if (q->mask & ~masks[f]) continue;
        const char* path = x->file_chars + x->file_path[f];
        s32 score;
        if (q->match_path) {
            score = search_score(q->text, q->len, path, x->file_path_len[f]);
        } else {
            u32 name = x->file_name[f];
            score = search_score(q->text, q->len, path + name, x->file_path_len[f] - name);
        }
        if (score < 0) continue;
        u32 before = x->top_count;
        u32 last_item = before ? x->top[before - 1].item : 0;
        s32 last_score = before ? x->top[before - 1].score : 0;
        top_insert(x, f, score);
        changed |= x->top_count != before || x->top[x->top_count - 1].item != last_item ||
                   x->top[x->top_count - 1].score != last_score;
    }
    return changed;
}

static b32 scan_symbols(SearchIndex* x, Query* q, u32 begin, u32 end) {
    b32 changed = 0;
    u32 qmask = q->mask;
    for (u32 s = begin; s < end; ++s) {
        if (qmask & ~x->symbol_mask[s]) continue;
        if (!symbol_alive(x, s)) continue;
        s32 score = search_score(q->text, q->len, x->name_chars + x->symbol_name[s], x->symbol_name_len[s]);
        if (score < 0) continue;
        if (q->parent_len) {
            u32 p = x->symbol_parent[s];
            if (p >= s) continue;
            s32 ps = search_score(q->parent, q->parent_len, x->name_chars + x->symbol_name[p], x->symbol_name_len[p]);
            if (ps < 0) continue;
            score += ps / 1000;
        }
        score += kind_bonus(x->symbol_kind[s]);
        if (x->top_count == SEARCH_MAX_RESULTS) {
            SearchResult r = { s, score, 0, 0, {} };
            if (!better(r, x->top[SEARCH_MAX_RESULTS - 1])) continue;
        }
        top_insert(x, s, score);
        changed = 1;
    }
    return changed;
}

static inline char find_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

enum FindFileTier {
    FIND_FILE_CODE,
    FIND_FILE_TEXT,
    FIND_FILE_METADATA,
    FIND_FILE_UNSEARCHABLE,
};

static u32 find_file_tier(String path) {
    // Include every language/extension known to the symbol parser, as well as
    // code in languages that only text search supports.
    if (source_language_from_path(path) != SOURCE_NONE) return FIND_FILE_CODE;
    static const char* const code[] = {
        ".vb", ".fs", ".java", ".js", ".jsx", ".ts", ".tsx", ".py", ".rs", ".go",
        ".html", ".htm", ".css", ".xaml", ".cmake", ".sql", ".sh", ".bat", ".ps1", ".gradle",
    };
    static const char* const text[] = {
        ".xml", ".resx", ".json", ".yaml", ".yml", ".toml", ".ini", ".cfg", ".conf",
        ".md", ".txt", ".editorconfig",
    };
    static const char* const metadata[] = {
        ".sln", ".slnx", ".vcproj", ".vcxproj", ".vcxitems", ".csproj", ".vbproj", ".fsproj",
        ".props", ".targets", ".filters",
    };
    String ext = path_extension(path);
    for (u32 i = 0; i < ARRAY_COUNT(code); ++i) {
        if (str_eq_nocase(ext, str_cstr(code[i]))) return FIND_FILE_CODE;
    }
    for (u32 i = 0; i < ARRAY_COUNT(text); ++i) {
        if (str_eq_nocase(ext, str_cstr(text[i]))) return FIND_FILE_TEXT;
    }
    for (u32 i = 0; i < ARRAY_COUNT(metadata); ++i) {
        if (str_eq_nocase(ext, str_cstr(metadata[i]))) return FIND_FILE_METADATA;
    }
    return FIND_FILE_UNSEARCHABLE;
}

static void find_insert(SearchFindWorker* w, u32 file, u32 line, u32 column,
                        const u8* buffer, u32 length, u32 match) {
    if (w->count >= SEARCH_FIND_BATCH) return;
    SearchResult* result = &w->results[w->count++];
    memset(result, 0, sizeof(*result));
    result->item = file;
    result->line = line;
    result->column = column;
    u32 begin = match;
    while (begin && match - begin < 96 && buffer[begin - 1] != '\n' && buffer[begin - 1] != '\r') --begin;
    while (begin < match && (buffer[begin] & 0xC0) == 0x80) ++begin;
    u32 end = begin;
    while (end < length && end - begin < SEARCH_MAX_PREVIEW - 1 &&
           buffer[end] && buffer[end] != '\n' && buffer[end] != '\r') ++end;
    // Do not split a UTF-8 code point at the fixed-capacity excerpt boundary.
    if (end < length) {
        while (end > begin && (buffer[end] & 0xC0) == 0x80) --end;
    }
    for (u32 i = begin; i < end; ++i) {
        result->preview[i - begin] = buffer[i] == '\t' ? ' ' : (char)buffer[i];
    }
}

static void find_advance_position(const u8* begin, const u8* end, u32* line, u32* column) {
    // Count line breaks in bulk; only the last line needs UTF-16 column work.
    const u8* cursor = begin;
    while (cursor < end) {
        const u8* newline = (const u8*)memchr(cursor, '\n', (size_t)(end - cursor));
        if (!newline) break;
        ++*line;
        *column = 0;
        cursor = newline + 1;
    }
    while ((size_t)(end - cursor) >= 8) {
        u64 word;
        memcpy(&word, cursor, sizeof(word));
        if (word & 0x8080808080808080ull) break;
        *column += 8;
        cursor += 8;
    }
    while (cursor < end) {
        u8 c = *cursor++;
        if ((c & 0xC0) != 0x80) *column += (c & 0xF8) == 0xF0 ? 2 : 1;
    }
}

static b32 find_result_before(SearchIndex* x, const SearchResult* a, const SearchResult* b) {
    if (x->file_tier[a->item] != x->file_tier[b->item])
        return x->file_tier[a->item] < x->file_tier[b->item];
    if (a->item != b->item) return a->item < b->item;
    if (a->line != b->line) return a->line < b->line;
    return a->column < b->column;
}

static void find_publish_pending(SearchIndex* x, Query* q) {
    if (!x->find_dirty || interrupted(x, q->seq)) return;
    u64 now = platform_ticks();
    if (!x->find_publish_ticks || platform_ticks_to_ms(now - x->find_publish_ticks) >= 16) {
        publish_results(x, q->seq, 1);
        x->find_publish_ticks = now;
        x->find_dirty = 0;
    }
}

static void find_flush(SearchFindWorker* w, Query* q, b32 force) {
    if (!w->count) return;
    u64 now = platform_ticks();
    if (!force && w->count < SEARCH_FIND_BATCH && w->last_flush_ticks &&
        platform_ticks_to_ms(now - w->last_flush_ticks) < 16) return;
    SearchIndex* x = w->index;
    spin_lock(&x->find_merge_lock);
    if (!interrupted(x, q->seq)) {
        // Both runs are ordered. Select the capped prefix, then merge backward
        // in place: bounded linear work per batch, not a full shift per match.
        u32 kept = 0, old = 0, added = 0;
        while (kept < SEARCH_MAX_RESULTS && (old < x->top_count || added < w->count)) {
            if (added < w->count && (old == x->top_count ||
                find_result_before(x, &w->results[added], &x->top[old]))) {
                ++added;
            } else {
                ++old;
            }
            ++kept;
        }
        if (added) {
            x->top_count = kept;
            while (kept) {
                if (added && (!old || find_result_before(x, &x->top[old - 1], &w->results[added - 1])))
                    x->top[--kept] = w->results[--added];
                else
                    x->top[--kept] = x->top[--old];
            }
            x->find_dirty = 1;
        }
        if (x->top_count == SEARCH_MAX_RESULTS)
            atomic_store_u32(&x->find_cutoff, x->top[x->top_count - 1].item);
        find_publish_pending(x, q);
    }
    spin_unlock(&x->find_merge_lock);
    w->count = 0;
    w->last_flush_ticks = now;
}

static b32 scan_find_file(SearchFindWorker* w, Query* q, u32 file_index, Arena* scratch) {
    SearchIndex* x = w->index;
    u8* buffer = w->buffer;
    String path = search_file_path(x, file_index);

    arena_reset(scratch);
    PlatformFile file;
    PlatformFileInfo info;
    if (!platform_file_open_read(scratch, path, &file, &info)) return 1;
    if (info.size < q->len) {
        platform_file_close(&file);
        return 1;
    }

    u64 bytes_read = 0;
    u32 carry = 0;
    u32 scan_start = 0;
    u32 carry_line = 1;
    u32 carry_column = 0;
    b32 first_chunk = 1;
    u32 file_hits = 0;
    while (bytes_read < info.size) {
        if (interrupted(x, q->seq) || file_index > atomic_load_u32(&x->find_cutoff)) {
            platform_file_close(&file);
            return 0;
        }
        u32 amount = (u32)MIN((u64)SEARCH_CHUNK, info.size - bytes_read);
        if (!platform_file_read(&file, buffer + carry, amount)) break;
        u32 length = carry + amount;
        if (first_chunk) {
            first_chunk = 0;
            if (length >= 2 && (((u8)buffer[0] == 0xFF && (u8)buffer[1] == 0xFE) ||
                                ((u8)buffer[0] == 0xFE && (u8)buffer[1] == 0xFF))) {
                platform_file_close(&file);
                return 1;
            }
            if (length >= 3 && (u8)buffer[0] == 0xEF && (u8)buffer[1] == 0xBB && (u8)buffer[2] == 0xBF) {
                memmove(buffer, buffer + 3, length - 3);
                length -= 3;
            }
        }

        u32 line = carry_line;
        u32 column = carry_column;
        u32 line_cursor = scan_start;

        // Retain both left context and right lookahead so excerpts and matches
        // spanning reads are identical to those wholly inside a chunk.
        b32 final_chunk = bytes_read + amount == info.size;
        u32 lookahead = final_chunk ? 0 : SEARCH_MAX_PREVIEW;
        u32 required = q->len + lookahead;
        u32 last = length >= required ? length - required : 0;
        b32 has_candidate = length >= required && scan_start <= last;
        u32 cancel_at = scan_start + 4096;
        for (u32 i = scan_start; has_candidate && i <= last;) {
            if (i >= cancel_at) {
                if (interrupted(x, q->seq) || file_index > atomic_load_u32(&x->find_cutoff)) {
                    platform_file_close(&file);
                    return 0;
                }
                cancel_at = i + 4096;
            }
            u32 matched = 0;
            while (matched < q->len &&
                   find_lower((char)buffer[i + q->len - 1 - matched]) == q->text[q->len - 1 - matched]) {
                ++matched;
            }
            if (matched == q->len) {
                find_advance_position(buffer + line_cursor, buffer + i, &line, &column);
                line_cursor = i;
                find_insert(w, file_index, line, column, buffer, length, i);
                ++file_hits;
                if (w->count == SEARCH_FIND_BATCH) find_flush(w, q, 1);
                if (file_hits == SEARCH_MAX_RESULTS) break;
                ++i;
            } else {
                u32 advance = q->skip[(u8)find_lower((char)buffer[i + q->len - 1])];
                i += advance ? advance : 1;
            }
        }

        bytes_read += amount;
        find_flush(w, q, 0);
        if (file_hits == SEARCH_MAX_RESULTS || interrupted(x, q->seq)) {
            platform_file_close(&file);
            return file_hits == SEARCH_MAX_RESULTS;
        }

        u32 next_start = has_candidate ? last + 1 : scan_start;
        find_advance_position(buffer + line_cursor, buffer + next_start, &line, &column);
        carry_line = line;
        carry_column = column;
        u32 keep_start = next_start > SEARCH_MAX_PREVIEW ? next_start - SEARCH_MAX_PREVIEW : 0;
        carry = length - keep_start;
        scan_start = next_start - keep_start;
        if (carry) memmove(buffer, buffer + keep_start, carry);
    }
    platform_file_close(&file);
    return !interrupted(x, q->seq);
}

static void find_thread(void* data) {
    SearchFindWorker* w = (SearchFindWorker*)data;
    SearchIndex* x = w->index;
    Arena scratch;
    arena_init(&scratch, w->path_memory, SEARCH_PATH_ARENA, "content search paths");
    platform_thread_lower_priority();
    for (;;) {
        platform_semaphore_wait(&w->wake);
        if (atomic_load_u32(&x->shutdown)) break;
        Query* q = (Query*)x->find_query;
        w->count = 0;
        w->last_flush_ticks = 0;
        for (;;) {
            if (interrupted(x, q->seq)) break;
            u32 at = atomic_add_u32(&x->find_next, 1);
            if (at >= x->find_end) break;
            u32 file = q->mode == SEARCH_FIND_CURRENT ? q->file : x->find_order[at];
            if (file > atomic_load_u32(&x->find_cutoff)) break;
            ++w->files_scanned;
            if (!scan_find_file(w, q, file, &scratch)) break;
        }
        find_flush(w, q, 1);
        atomic_add_u32(&x->find_pending, (u32)-1);
    }
}

static b32 scan_find_files(SearchIndex* x, Query* q) {
    for (u32 i = 0; i < ARRAY_COUNT(q->skip); ++i) q->skip[i] = q->len;
    for (u32 i = 0; i + 1 < q->len; ++i) q->skip[(u8)q->text[i]] = q->len - i - 1;
    for (u32 i = 0; i < x->find_thread_count; ++i) x->find_workers[i].files_scanned = 0;
    x->find_query = q;
    x->find_publish_ticks = 0;
    x->find_dirty = 0;
    atomic_store_u32(&x->find_cutoff, INVALID_INDEX);
    // Drain each tier before scheduling the next, so the cap cannot hide code.
    for (u32 tier = FIND_FILE_CODE; tier <= FIND_FILE_METADATA; ++tier) {
        if (interrupted(x, q->seq)) return 0;
        u32 begin = x->find_tier_begin[tier];
        u32 end = x->find_tier_begin[tier + 1];
        if (q->mode == SEARCH_FIND_CURRENT) {
            if (q->file >= x->file_count || x->file_tier[q->file] != tier) continue;
            begin = 0;
            end = 1;
        }
        if (begin == end) continue;
        atomic_store_u32(&x->find_next, begin);
        x->find_end = end;
        u32 workers = MIN(x->find_thread_count, end - begin);
        atomic_store_u32(&x->find_pending, workers);
        for (u32 i = 0; i < workers; ++i) platform_semaphore_signal(&x->find_workers[i].wake, 1);
        // Only the coordinator waits. The UI keeps polling and posting queries.
        while (atomic_load_u32(&x->find_pending)) {
            spin_lock(&x->find_merge_lock);
            find_publish_pending(x, q);
            spin_unlock(&x->find_merge_lock);
            platform_sleep_ms(1);
        }
        if (interrupted(x, q->seq)) return 0;
        if (x->top_count == SEARCH_MAX_RESULTS) break;
    }
    publish_results(x, q->seq, 0);
    return 1;
}

// Answers one query. Returns 0 when interrupted by a newer query, a hold or
// shutdown, 1 when the answer is final.
static b32 run_query(SearchIndex* x, Query* q) {
    x->top_count = 0;
    if (q->len == 0) {
        publish_results(x, q->seq, 0);
        return 1;
    }
    if (q->mode == SEARCH_FIND_CURRENT || q->mode == SEARCH_FIND_ALL) {
        publish_results(x, q->seq, 1);
        return scan_find_files(x, q);
    }
    u32 scanned = 0;
    u32 version = atomic_load_u32(&x->version);
    b32 published = 0;
    for (;;) {
        u32 state = atomic_load_u32(&x->state);
        u32 total = q->mode == SEARCH_FILES ? x->file_count : atomic_load_u32(&x->symbol_count);
        b32 changed = 0;
        while (scanned < total) {
            u32 end = MIN(total, scanned + SEARCH_CHUNK);
            if (q->mode == SEARCH_FILES) changed |= scan_files(x, q, scanned, end);
            else changed |= scan_symbols(x, q, scanned, end);
            scanned = end;
            if (interrupted(x, q->seq)) return 0;
        }
        u32 now = atomic_load_u32(&x->version);
        if (q->mode == SEARCH_SYMBOLS && now != version) {
            // Symbols were retired: drop them from the kept results.
            version = now;
            u32 keep = 0;
            for (u32 i = 0; i < x->top_count; ++i) {
                if (symbol_alive(x, x->top[i].item)) x->top[keep++] = x->top[i];
            }
            changed |= keep != x->top_count;
            x->top_count = keep;
        }
        b32 final = q->mode == SEARCH_FILES || state != SEARCH_STATE_INDEXING;
        if (final) {
            publish_results(x, q->seq, 0);
            return 1;
        }
        if (changed || !published) {
            publish_results(x, q->seq, 1);
            published = 1;
        }
        for (u32 i = 0; i < 4; ++i) {
            platform_sleep_ms(4);
            if (interrupted(x, q->seq)) return 0;
        }
    }
}

static void search_thread(void* data) {
    SearchIndex* x = (SearchIndex*)data;
    u32 answered = 0;
    Query q;
    for (;;) {
        platform_semaphore_wait(&x->search_wake);
        if (atomic_load_u32(&x->shutdown)) break;
        for (;;) {
            atomic_store_u32(&x->search_busy, 1);
            if (atomic_load_u32(&x->search_hold) || atomic_load_u32(&x->shutdown)) {
                atomic_store_u32(&x->search_busy, 0);
                break;
            }
            spin_lock(&x->query_lock);
            q.seq = x->query_seq;
            q.len = x->query_len;
            q.mode = x->query_mode;
            q.file = x->query_file;
            memcpy(q.text, x->query_text, q.len);
            spin_unlock(&x->query_lock);
            if (q.seq == answered) {
                atomic_store_u32(&x->search_busy, 0);
                break;
            }
            q.parent_len = 0;
            q.match_path = 0;
            if (q.mode == SEARCH_FIND_CURRENT || q.mode == SEARCH_FIND_ALL) {
                q.parent_len = 0;
                q.match_path = 0;
                q.mask = 0;
            } else if (q.mode == SEARCH_FILES) {
                for (u32 i = 0; i < q.len; ++i) q.match_path |= q.text[i] == '/';
            } else {
                // "Vector::length" / "Vector.length": the part after the last
                // separator is the name, the part before must match the parent.
                for (u32 i = q.len; i > 0; --i) {
                    char c = q.text[i - 1];
                    if ((c == ':' && i >= 2 && q.text[i - 2] == ':') || c == '.') {
                        u32 sep = c == '.' ? 1 : 2;
                        if (i < q.len && i > sep) {
                            q.parent_len = i - sep;
                            memcpy(q.parent, q.text, q.parent_len);
                            memmove(q.text, q.text + i, q.len - i);
                            q.len -= i;
                        }
                        break;
                    }
                }
            }
            q.mask = search_char_mask(q.text, q.len);
            if (run_query(x, &q)) answered = q.seq;
            atomic_store_u32(&x->search_busy, 0);
        }
    }
}
