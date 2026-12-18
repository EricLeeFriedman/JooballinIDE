// search.cpp - the file/symbol index, its cache and the search thread.
#include "code/search.h"

#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE2__)
#include <emmintrin.h>
#define SEARCH_SSE2 1
#endif

#define SEARCH_CACHE_MAGIC     0x3158424Au // "JBX1"
#define SEARCH_CACHE_END       0x444E454Au // "JEND"
#define SEARCH_CACHE_VERSION   4u  // 4: External Dependencies (record flags)
#define SEARCH_CACHE_EXTERNAL  1u  // a record's flags: a system header
#define SEARCH_MAX_PATH        4096u
#define SEARCH_PATH_ARENA      KB(256)
#define SEARCH_CHUNK           65536u
#define SEARCH_FIND_BUFFER     (SEARCH_CHUNK + SEARCH_MAX_QUERY + 2 * SEARCH_MAX_PREVIEW)
#define SEARCH_FIND_BATCH      32u
#define SEARCH_LIVE_MEMORY     MB(8)   // the live thread's scan memory, at most
#define SEARCH_MAX_INCLUDES    4096u   // #include lines of a file that are followed
#define SEARCH_STORED_INCLUDES (512u * 1024u) // #include lines kept for the files (External Dependencies)
#define SEARCH_INCLUDE_CHARS   MB(8)
// A worker's memory holds its path arena, the #include lines of a file and
// at least this much for symbols, references and file contents.
#define SEARCH_MIN_SCAN_MEMORY KB(192)
#define SEARCH_MIN_WORKER_MEMORY \
    (SEARCH_PATH_ARENA + (u64)SEARCH_MAX_INCLUDES * sizeof(ScannedInclude) + SEARCH_MIN_SCAN_MEMORY)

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

// Acquire load of a published 64-bit range, without the locked instruction
// atomic_load_u64 uses: queries do this once per file. (x64 MSVC volatile
// loads are acquire loads of aligned 64-bit values.)
static inline u64 load_range(volatile u64* p) {
#if defined(_MSC_VER)
    return *p;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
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
    // One index thread per logical processor (the UI thread is idle while
    // indexing), and at least four: much of a cold index is spent waiting on
    // file opens, which antivirus scanning makes slow, so a few extra threads
    // keep more of them in flight on small machines.
    c.threads = MIN(MAX(logical_processors, 4u), (u32)SEARCH_MAX_THREADS);
    // Room for an Unreal Engine solution: well over a gigabyte of C++ with
    // tens of identifier occurrences per line. Files that no longer fit lose
    // their symbols or references (the index is marked truncated).
    c.max_files = 256 * 1024;
    c.max_symbols = 8 * 1024 * 1024;
    c.max_references = 128 * 1024 * 1024;
    c.file_chars = MB(32);
    c.name_chars = MB(128);
    c.worker_memory = MB(10);
    return c;
}

// The declared-name table has a slot per symbol (at least 1024).
static u32 name_slot_count(u32 max_symbols) {
    u32 count = 1024;
    while (count < max_symbols && count < 0x80000000u) count <<= 1;
    return count;
}

// The file name table has at least two slots per file, so it is at most
// half full and every probe ends.
static u32 stem_slot_count(u32 max_files) {
    u32 count = 16;
    while (count < max_files * 2u) count <<= 1;
    return count;
}

static u64 map_bytes(u32 entries) {
    u64 cap = 16;
    while (cap < (u64)entries * 2) cap <<= 1;
    return cap * (sizeof(u64) + sizeof(String) + sizeof(u32));
}

u64 search_memory_required(SearchConfig c) {
    if (!c.threads) c.threads = 1;
    c.threads = MIN(c.threads, (u32)SEARCH_MAX_THREADS);
    if (c.max_files > 0x40000000u || c.file_chars > 0xFFFFFFFFull || c.name_chars > 0xFFFFFFFFull ||
        c.worker_memory < SEARCH_MIN_WORKER_MEMORY)
        return ~(u64)0;
    u64 per_file = 10 * sizeof(u32) + 3 + 2 * sizeof(u32) + 7 * sizeof(u64) + 3;
    u64 per_symbol = 5 * sizeof(u32) + 2;
    u64 per_reference = 2 * sizeof(u32) + sizeof(u16);
    u64 per_result = sizeof(u64) + SEARCH_REFERENCE_PREVIEW + 2 * sizeof(u32);
    u64 fixed = (u64)c.max_files * per_file + map_bytes(c.max_files) + c.file_chars +
                ((u64)stem_slot_count(c.max_files) + c.max_files) * sizeof(u32) +
                (u64)c.max_symbols * per_symbol + c.name_chars + (u64)name_slot_count(c.max_symbols) * sizeof(u32) +
                64 * 64 + 64 +
                (u64)c.max_references * per_reference + 64 * 8 +
                (u64)SEARCH_MAX_REFERENCES * per_result + sizeof(u32) + 64 * 4 +
                (u64)c.threads * (SEARCH_FIND_BUFFER + SEARCH_PATH_ARENA +
                                  SEARCH_FIND_BATCH * sizeof(SearchResult) +
                                  SEARCH_MAX_REFERENCES * sizeof(u64) + 64);
    // The live thread: its queue, its texts and memory like an index worker's.
    fixed += (u64)SEARCH_LIVE_QUEUE * sizeof(u32) + (u64)SEARCH_LIVE_TEXTS * (SEARCH_LIVE_TEXT_BYTES + 64) + 64 * 4;
    // External Dependencies: the header table and each header's file.
    fixed += system_headers_memory_required() + (u64)SYSTEM_HEADER_MAX * sizeof(u32) + SYSTEM_HEADER_MAX / 8 +
             (u64)SEARCH_STORED_INCLUDES * (sizeof(u32) + 2) + SEARCH_INCLUDE_CHARS + 64 * 7;
    if (c.worker_memory > (~(u64)0 - fixed) / c.threads) return ~(u64)0;
    return fixed + (u64)c.threads * c.worker_memory + MIN(c.worker_memory, (u64)SEARCH_LIVE_MEMORY);
}

static void index_thread(void* data);
static void search_thread(void* data);
static void find_thread(void* data);
static void live_thread(void* data);
static u32 find_file_tier(String path);

b32 search_init(SearchIndex* x, Arena* arena, SearchConfig config) {
    memset(x, 0, sizeof(*x));
    if (config.threads == 0) config.threads = 1;
    if (config.threads > SEARCH_MAX_THREADS) config.threads = SEARCH_MAX_THREADS;
    if (config.worker_memory < KB(512) || config.worker_memory < SEARCH_MIN_WORKER_MEMORY) return 0;
    if (search_memory_required(config) == ~(u64)0) return 0;
    x->config = config;
    u32 nf = config.max_files;
    u32 ns = config.max_symbols;
    u32 nr = config.max_references;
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
    x->file_incomplete = ARENA_PUSH_ARRAY_NOZERO(arena, u8, nf);
    x->find_order = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_header = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_state = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_symbols = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_refs = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_size = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_modified = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->stat_size = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->stat_modified = ARENA_PUSH_ARRAY_NOZERO(arena, u64, nf);
    x->file_stat = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->file_chars = (char*)arena_push(arena, config.file_chars, 1);
    b32 map_ok = strmap_init(&x->file_map, arena, nf);
    u32 stem_slots = stem_slot_count(nf);
    x->stem_heads = ARENA_PUSH_ARRAY_NOZERO(arena, u32, stem_slots);
    x->stem_next = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nf);
    x->stem_mask = stem_slots - 1;
    x->symbol_name = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_name_len = ARENA_PUSH_ARRAY_NOZERO(arena, u8, ns);
    x->symbol_kind = ARENA_PUSH_ARRAY_NOZERO(arena, u8, ns);
    x->symbol_file = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_line = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_parent = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->symbol_mask = ARENA_PUSH_ARRAY_NOZERO(arena, u32, ns);
    x->name_chars = (char*)arena_push(arena, config.name_chars, 1);
    u32 slots = name_slot_count(ns);
    x->name_slots = ARENA_PUSH_ARRAY_NOZERO(arena, u32, slots);
    x->name_mask = slots - 1;
    if (x->name_slots) memset((u32*)x->name_slots, 0xFF, (u64)slots * sizeof(u32));
    x->ref_check = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nr);
    x->ref_pos = ARENA_PUSH_ARRAY_NOZERO(arena, u32, nr);
    x->ref_key = ARENA_PUSH_ARRAY_NOZERO(arena, u16, nr);
    x->ref_results = ARENA_PUSH_ARRAY_NOZERO(arena, u64, SEARCH_MAX_REFERENCES);
    x->ref_previews = (char*)arena_push(arena, (u64)SEARCH_MAX_REFERENCES * SEARCH_REFERENCE_PREVIEW, 1);
    x->ref_preview_ready = ARENA_PUSH_ARRAY(arena, u32, SEARCH_MAX_REFERENCES);
    x->ref_runs = ARENA_PUSH_ARRAY_NOZERO(arena, u32, SEARCH_MAX_REFERENCES + 1);
    x->live_queue = ARENA_PUSH_ARRAY_NOZERO(arena, u32, SEARCH_LIVE_QUEUE);
    x->live_queued = ARENA_PUSH_ARRAY(arena, u8, nf);
    x->live_force = ARENA_PUSH_ARRAY(arena, u8, nf);
    x->file_live_text = ARENA_PUSH_ARRAY(arena, u8, nf);
    x->live_memory = (u8*)arena_push(arena, MIN(config.worker_memory, (u64)SEARCH_LIVE_MEMORY), 64);
    b32 live_ok = x->live_queue && x->live_queued && x->live_force && x->file_live_text && x->live_memory;
    x->header_file = ARENA_PUSH_ARRAY_NOZERO(arena, u32, SYSTEM_HEADER_MAX);
    x->header_wanted = ARENA_PUSH_ARRAY(arena, u32, SYSTEM_HEADER_MAX / 32);
    x->file_includes = ARENA_PUSH_ARRAY(arena, u64, nf);
    x->include_name = ARENA_PUSH_ARRAY_NOZERO(arena, u32, SEARCH_STORED_INCLUDES);
    x->include_len = ARENA_PUSH_ARRAY_NOZERO(arena, u8, SEARCH_STORED_INCLUDES);
    x->include_quoted = ARENA_PUSH_ARRAY_NOZERO(arena, u8, SEARCH_STORED_INCLUDES);
    x->include_chars = (char*)arena_push(arena, SEARCH_INCLUDE_CHARS, 1);
    b32 headers_ok = x->header_file && x->header_wanted && x->file_includes && x->include_name && x->include_len &&
                     x->include_quoted && x->include_chars && system_headers_init(&x->headers, arena);
    if (x->header_file) memset((u32*)x->header_file, 0xFF, (u64)SYSTEM_HEADER_MAX * sizeof(u32));
    for (u32 i = 0; live_ok && i < SEARCH_LIVE_TEXTS; ++i) {
        x->live_texts[i].text = (char*)arena_push(arena, SEARCH_LIVE_TEXT_BYTES, 64);
        live_ok = x->live_texts[i].text != 0;
    }
    b32 ok = (nr == 0 || (x->ref_key && x->ref_pos && x->ref_check)) && x->file_refs && x->ref_results &&
             x->stem_heads && x->stem_next &&
             x->ref_previews && x->ref_preview_ready && x->ref_runs && map_ok && x->file_path && x->file_path_len && x->file_name && x->file_project && x->file_project_len &&
             x->file_node && x->file_name_mask && x->file_path_mask && x->file_lang && x->file_state &&
             x->file_symbols && x->file_size && x->file_modified && x->file_chars && x->symbol_name &&
             x->symbol_name_len && x->symbol_kind && x->symbol_file && x->symbol_line && x->symbol_parent &&
             x->symbol_mask && x->name_chars && x->name_slots && x->file_tier && x->file_incomplete && x->find_order &&
             x->stat_size && x->stat_modified && x->file_stat && live_ok && x->file_header && headers_ok;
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
        f->ref_hits = ARENA_PUSH_ARRAY_NOZERO(arena, u64, SEARCH_MAX_REFERENCES);
        ok = ok && f->buffer && f->path_memory && f->results && f->ref_hits;
    }
    if (!ok) {
        memset(x, 0, sizeof(*x));
        return 0;
    }
    ok = platform_semaphore_init(&x->start_main) && platform_semaphore_init(&x->start_others) &&
         platform_semaphore_init(&x->cache_ready) &&
         platform_semaphore_init(&x->search_wake) && platform_semaphore_init(&x->live_wake);
    for (u32 i = 0; ok && i < config.threads; ++i)
        ok = platform_semaphore_init(&x->find_workers[i].wake);
    if (!ok) {
        platform_semaphore_destroy(&x->start_main);
        platform_semaphore_destroy(&x->start_others);
        platform_semaphore_destroy(&x->cache_ready);
        platform_semaphore_destroy(&x->search_wake);
        platform_semaphore_destroy(&x->live_wake);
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
                         platform_thread_start(&x->search_thread, search_thread, x) &&
                         platform_thread_start(&x->live_thread, live_thread, x);
    x->initialized = 1;
    if (!search_started) {
        // Empty handles are safe to join; retain the configured semaphore count.
        search_shutdown(x);
        memset(x, 0, sizeof(*x));
        return 0;
    }
    return 1;
}

static void hold_live_thread(SearchIndex* x);

void search_shutdown(SearchIndex* x) {
    if (!x->initialized) return;
    hold_live_thread(x);
    search_index_cancel(x);
    search_index_wait(x);
    atomic_store_u32(&x->search_hold, 1);
    atomic_store_u32(&x->reader_hold, 1);
    while (atomic_load_u32(&x->search_busy) || atomic_load_u32(&x->readers)) platform_yield();
    atomic_store_u32(&x->shutdown, 1);
    u32 threads = x->config.threads;
    if (threads) {
        platform_semaphore_signal(&x->start_main, 1);
        if (threads > 1) platform_semaphore_signal(&x->start_others, threads - 1);
    }
    platform_semaphore_signal(&x->search_wake, 1);
    platform_semaphore_signal(&x->live_wake, 1);
    for (u32 i = 0; i < x->find_thread_count; ++i)
        platform_semaphore_signal(&x->find_workers[i].wake, 1);
    for (u32 i = 0; i < threads; ++i) {
        if (x->workers[i].thread.handle) platform_thread_join(&x->workers[i].thread);
        if (x->find_workers[i].thread.handle) platform_thread_join(&x->find_workers[i].thread);
        platform_semaphore_destroy(&x->find_workers[i].wake);
    }
    if (x->search_thread.handle) platform_thread_join(&x->search_thread);
    if (x->live_thread.handle) platform_thread_join(&x->live_thread);
    platform_semaphore_destroy(&x->live_wake);
    platform_semaphore_destroy(&x->start_main);
    platform_semaphore_destroy(&x->start_others);
    platform_semaphore_destroy(&x->cache_ready);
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

// ---------------------------------------------------------------------------
// Declared names
//
// Slots are plain aligned u32 stores and loads: a reader that sees a symbol
// index confirms it with search_symbol_alive, which only accepts published
// symbols, and compares the name.

#define SEARCH_NAME_PROBES 64 // a slot per symbol keeps chains short; this only bounds a pathological fill

static u32 name_hash(const char* text, u32 len) {
    u32 hash = 2166136261u;
    for (u32 i = 0; i < len; ++i) hash = (hash ^ (u8)text[i]) * 16777619u;
    return hash;
}

// How strongly a kind declares its name (0: not entered). A constructor is a
// function named like its class, so types outrank functions. Namespaces and
// variables rank lowest: completion looks them up, colors leave them alone.
static u32 name_rank(u32 kind) {
    switch (kind) {
    case SYMBOL_CLASS: case SYMBOL_STRUCT: case SYMBOL_UNION: case SYMBOL_INTERFACE: case SYMBOL_ENUM:
    case SYMBOL_TYPEDEF: return 6;
    case SYMBOL_FUNCTION: return 5;
    case SYMBOL_MACRO: return 4;
    case SYMBOL_ENUMERATOR: return 3;
    case SYMBOL_NAMESPACE: return 2;
    case SYMBOL_VARIABLE: case SYMBOL_PROPERTY: return 1;
    default: return 0;
    }
}

// Enters published symbols [first, first + count) (publish_lock held). A
// name keeps its strongest live declaration; a new name takes the first
// empty or retired slot of its chain.
static void enter_names(SearchIndex* x, u32 first, u32 count) {
    b32 changed = 0;
    for (u32 s = first; s < first + count; ++s) {
        u32 rank = name_rank(x->symbol_kind[s]);
        if (!rank || !symbol_alive(x, s)) continue;
        String name = str_make(x->name_chars + x->symbol_name[s], x->symbol_name_len[s]);
        u32 slot = name_hash(name.data, name.len) & x->name_mask;
        u32 free_slot = INVALID_INDEX;
        b32 found = 0;
        for (u32 probe = 0; probe < SEARCH_NAME_PROBES; ++probe) {
            u32 held = x->name_slots[slot];
            if (held == INVALID_INDEX) {
                if (free_slot == INVALID_INDEX) free_slot = slot;
                break;
            }
            if (!symbol_alive(x, held)) {
                if (free_slot == INVALID_INDEX) free_slot = slot;
            } else if (name == str_make(x->name_chars + x->symbol_name[held], x->symbol_name_len[held])) {
                if (rank > name_rank(x->symbol_kind[held])) {
                    x->name_slots[slot] = s;
                    changed = 1;
                }
                found = 1;
                break;
            }
            slot = (slot + 1) & x->name_mask;
        }
        if (!found && free_slot != INVALID_INDEX) {
            x->name_slots[free_slot] = s;
            changed = 1;
        }
    }
    if (changed) atomic_add_u32(&x->names_version, 1);
}

u32 search_declared_name(SearchIndex* x, const char* name, u32 len) {
    if (!x->initialized || len == 0 || len > SEARCH_MAX_NAME) return INVALID_INDEX;
    String key = str_make(name, len);
    u32 slot = name_hash(name, len) & x->name_mask;
    for (u32 probe = 0; probe < SEARCH_NAME_PROBES; ++probe) {
        u32 s = x->name_slots[slot];
        if (s == INVALID_INDEX) break;
        if (search_symbol_alive(x, s) && search_symbol_name(x, s) == key) return s;
        slot = (slot + 1) & x->name_mask;
    }
    return INVALID_INDEX;
}

b32 search_read_begin(SearchIndex* x) {
    if (!x || !x->initialized || atomic_load_u32(&x->reader_hold)) return 0;
    atomic_add_u32(&x->readers, 1);
    // The holder sets reader_hold before it waits for readers to leave.
    if (atomic_load_u32(&x->reader_hold)) {
        atomic_add_u32(&x->readers, (u32)-1);
        return 0;
    }
    return 1;
}

void search_read_end(SearchIndex* x) {
    atomic_add_u32(&x->readers, (u32)-1);
}

u32 search_file_index(SearchIndex* x, String path) {
    if (!x->initialized || !path.len) return INVALID_INDEX;
    return strmap_get(&x->file_map, path);
}

// ---------------------------------------------------------------------------
// File names (Toggle Header/Source)

static String file_stem(SearchIndex* x, u32 f) {
    return path_stem(search_file_name(x, f));
}

// The slot of `stem`: the one holding its files, else the empty one where
// they go.
static u32 stem_slot(SearchIndex* x, String stem) {
    u32 slot = (u32)str_hash_nocase(stem) & x->stem_mask;
    while (x->stem_heads[slot] != INVALID_INDEX && !str_eq_nocase(file_stem(x, x->stem_heads[slot]), stem)) {
        slot = (slot + 1) & x->stem_mask;
    }
    return slot;
}

// Enters every file by name (index thread 0, while nothing reads the table).
static void index_stems(SearchIndex* x) {
    memset(x->stem_heads, 0xFF, ((u64)x->stem_mask + 1) * sizeof(u32));
    for (u32 f = 0; f < x->file_count; ++f) {
        x->stem_next[f] = INVALID_INDEX;
        String stem = file_stem(x, f);
        if (!stem.len || x->file_header[f] != INVALID_INDEX) continue;   // the solution's files only
        u32 slot = stem_slot(x, stem);
        u32 head = x->stem_heads[slot];
        if (head == INVALID_INDEX) {
            x->stem_heads[slot] = f;
        } else {
            x->stem_next[f] = x->stem_next[head];
            x->stem_next[head] = f;
        }
    }
    atomic_store_u32(&x->stems_ready, 1);
}

// Splits off the next folder name of `path` (separators skipped); 0 when
// none is left.
static b32 next_folder(String* path, String* name) {
    u32 i = 0;
    while (i < path->len && char_is_sep(path->data[i])) ++i;
    u32 start = i;
    while (i < path->len && !char_is_sep(path->data[i])) ++i;
    *name = str_make(path->data + start, i - start);
    *path = str_skip(*path, i);
    return name->len > 0;
}

// How far apart folders `a` and `b` are: *shared is how many names they share
// from the root (ignoring case); returns how many names either has past them.
static u32 folder_distance(String a, String b, u32* shared) {
    String name_a, name_b;
    b32 more_a = next_folder(&a, &name_a);
    b32 more_b = next_folder(&b, &name_b);
    u32 same = 0;
    while (more_a && more_b && str_eq_nocase(name_a, name_b)) {
        ++same;
        more_a = next_folder(&a, &name_a);
        more_b = next_folder(&b, &name_b);
    }
    u32 rest = 0;
    for (; more_a; more_a = next_folder(&a, &name_a)) ++rest;
    for (; more_b; more_b = next_folder(&b, &name_b)) ++rest;
    *shared = same;
    return rest;
}

u32 search_find_counterpart(SearchIndex* x, String path) {
    if (!x->initialized || !atomic_load_u32(&x->stems_ready)) return INVALID_INDEX;
    const char* const* extensions;
    u32 extension_count = tree_counterpart_extensions(tree_counterpart_kind(path), &extensions);
    String stem = path_stem(path);
    if (!extension_count || !stem.len) return INVALID_INDEX;
    String folder = path_directory(path);
    u32 best = INVALID_INDEX, best_shared = 0, best_distance = 0, best_rank = 0;
    for (u32 f = x->stem_heads[stem_slot(x, stem)]; f != INVALID_INDEX; f = x->stem_next[f]) {
        String candidate = search_file_path(x, f);
        String extension = path_extension(candidate);
        u32 rank = 0;
        while (rank < extension_count && !str_eq_nocase(extension, str_cstr(extensions[rank]))) ++rank;
        if (rank == extension_count) continue;
        u32 shared;
        u32 distance = folder_distance(folder, path_directory(candidate), &shared);
        // The most folders shared, then the fewest apart (the same folder
        // has both), then the more usual extension, then solution order
        // (the chain's order is not).
        b32 better = best == INVALID_INDEX || shared > best_shared ||
                     (shared == best_shared &&
                      (distance < best_distance ||
                       (distance == best_distance && (rank < best_rank || (rank == best_rank && f < best)))));
        if (better) {
            best = f;
            best_shared = shared;
            best_distance = distance;
            best_rank = rank;
        }
    }
    return best;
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
    out->references = atomic_load_u32(&x->ref_count);
    out->cache_loaded = atomic_load_u32(&x->cache_loaded);
    out->truncated = atomic_load_u32(&x->truncated);
    out->files_without_references = atomic_load_u32(&x->files_without_references);
    out->live_updates = atomic_load_u32(&x->live_updates);
    spin_lock(&x->live_lock);
    u32 pending = x->live_count + (x->live_overflow ? 1u : 0u);
    for (u32 i = 0; i < SEARCH_LIVE_TEXTS; ++i) pending += x->live_texts[i].state != 0 ? 1u : 0u;
    spin_unlock(&x->live_lock);
    out->live_pending = pending;
    out->external_files = atomic_load_u32(&x->external_files);
    out->system_headers = x->headers_ready ? x->headers.count : 0;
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
    u64 refs = atomic_load_u64(&x->file_refs[f]);
    if ((u32)range) atomic_store_u64_(&x->file_symbols[f], 0);
    if ((u32)refs) atomic_store_u64_(&x->file_refs[f], 0);
    if ((u32)range || (u32)refs) atomic_add_u32(&x->version, 1);
    if ((u32)range) atomic_add_u32(&x->names_version, 1);
}

// Scanned references of one file, as parallel columns in worker memory.
struct ScannedRefs {
    u16* key;
    u32* check;
    u32* pos;
    u32  count;
};

// Appends the scanned symbols and references of file `f` and makes them its
// live ranges. Symbols or references that no longer fit are dropped (the
// index is marked truncated) without losing the other.
static void publish_scanned(SearchIndex* x, u32 f, const char* text, ScannedSymbol* syms, u32 n,
                            const ScannedRefs* refs) {
    u64 bytes = 0;
    for (u32 i = 0; i < n; ++i) bytes += MIN(syms[i].name_len, (u32)SEARCH_MAX_NAME);
    spin_lock(&x->publish_lock);
    u32 base = x->symbol_count;
    b32 incomplete = 0;
    if ((u64)base + n > x->config.max_symbols || x->name_chars_used + bytes > x->config.name_chars) {
        n = 0;
        incomplete = 1;
        atomic_store_u32(&x->truncated, 1);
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
    u32 ref_base = x->ref_count;
    u32 ref_n = refs->count;
    if ((u64)ref_base + ref_n > x->config.max_references) {
        ref_n = 0;
        incomplete = 1;
        atomic_store_u32(&x->truncated, 1);
        atomic_add_u32(&x->files_without_references, 1);
    }
    x->file_incomplete[f] = (u8)incomplete;
    // Columns are copied whole: the key column stays dense for scanning.
    memcpy(x->ref_key + ref_base, refs->key, (u64)ref_n * sizeof(u16));
    memcpy(x->ref_check + ref_base, refs->check, (u64)ref_n * sizeof(u32));
    memcpy(x->ref_pos + ref_base, refs->pos, (u64)ref_n * sizeof(u32));
    u64 old = atomic_load_u64(&x->file_symbols[f]);
    u64 old_refs = atomic_load_u64(&x->file_refs[f]);
    // The new range becomes visible before the symbols do, so a reader never
    // sees a published symbol whose file does not claim it yet. Reference
    // readers only follow ranges, which are stored after their data.
    atomic_store_u64_(&x->file_symbols[f], ((u64)base << 32) | n);
    atomic_store_u64_(&x->file_refs[f], ((u64)ref_base << 32) | ref_n);
    if ((u32)old || (u32)old_refs) atomic_add_u32(&x->version, 1);
    if ((u32)old) atomic_add_u32(&x->names_version, 1);
    atomic_store_u32(&x->symbol_count, base + n);
    atomic_store_u32(&x->ref_count, ref_base + ref_n);
    // After the old range is retired, so the file's new names replace it.
    enter_names(x, base, n);
    spin_unlock(&x->publish_lock);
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

// Copies `bytes` from the cache into `dest`, or skips them when dest is null.
static b32 reader_copy(CacheReader* r, void* dest, u64 bytes) {
    u8* out = (u8*)dest;
    while (bytes) {
        u32 chunk = (u32)MIN(bytes, (u64)r->cap);
        if (!reader_ensure(r, chunk)) return 0;
        if (out) {
            memcpy(out, r->buf + r->pos, chunk);
            out += chunk;
        }
        r->pos += chunk;
        bytes -= chunk;
    }
    return 1;
}

static u32 add_external(SearchIndex* x, u32 h);
static void wait_headers(SearchIndex* x);
static inline b32 header_is_wanted(SearchIndex* x, u32 h);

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
        if (!reader_ensure(&r, 32)) { ok = 0; break; }
        u32 path_len = read_u32(&r);
        u32 count = read_u32(&r);
        u32 ref_count = read_u32(&r);
        u32 flags = read_u32(&r);
        u64 size = read_u64(&r);
        u64 modified = read_u64(&r);
        if (path_len == 0 || path_len > SEARCH_MAX_PATH || count > (1u << 24) || ref_count > (1u << 26) ||
            !reader_ensure(&r, path_len)) {
            ok = 0;
            break;
        }
        String record_path = str_make((const char*)r.buf + r.pos, path_len);
        u32 f = strmap_get(&x->file_map, record_path);
        if (f == INVALID_INDEX && (flags & SEARCH_CACHE_EXTERNAL)) {
            // A system header the solution included: back in the list while
            // it is still one of the include directories' files.
            wait_headers(x);
            u32 h = system_headers_at_path(&x->headers, record_path);
            if (h != INVALID_INDEX) {
                add_external(x, h);
                f = atomic_load_u32(&x->header_file[h]);
                if (f >= x->file_count || x->file_header[f] != h) f = INVALID_INDEX;
            }
        }
        r.pos += path_len;
        b32 take = f != INVALID_INDEX && x->file_lang[f] != SOURCE_NONE && x->file_state[f] == SEARCH_FILE_PENDING;
        spin_lock(&x->publish_lock);
        u32 base = x->symbol_count;
        u64 used = x->name_chars_used;
        u32 ref_base = x->ref_count;
        if (take && ((u64)base + count > x->config.max_symbols ||
                     (u64)ref_base + ref_count > x->config.max_references)) {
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
        // Reference columns are stored whole and stream straight into place.
        if (ok) {
            ok = reader_copy(&r, take ? x->ref_key + ref_base : 0, (u64)ref_count * sizeof(u16)) &&
                 reader_copy(&r, take ? x->ref_check + ref_base : 0, (u64)ref_count * sizeof(u32)) &&
                 reader_copy(&r, take ? x->ref_pos + ref_base : 0, (u64)ref_count * sizeof(u32));
        }
        // The #include lines that name system headers (External Dependencies).
        u32 include_first = x->include_count;
        u32 include_kept = 0;
        u32 include_used = x->include_chars_used;
        if (ok) {
            u32 includes = reader_ensure(&r, 4) ? read_u32(&r) : 0xFFFFFFFFu;
            if (includes > SEARCH_MAX_INCLUDES) ok = 0;
            for (u32 i = 0; ok && i < includes; ++i) {
                if (!reader_ensure(&r, 2)) {
                    ok = 0;
                    break;
                }
                u8 quoted = r.buf[r.pos++];
                u8 len = r.buf[r.pos++];
                if (quoted > 1 || len == 0 || !reader_ensure(&r, len)) {
                    ok = 0;
                    break;
                }
                if (take && include_first + include_kept < SEARCH_STORED_INCLUDES &&
                    include_used + len <= SEARCH_INCLUDE_CHARS) {
                    u32 at = include_first + include_kept++;
                    x->include_name[at] = include_used;
                    x->include_len[at] = len;
                    x->include_quoted[at] = quoted;
                    memcpy(x->include_chars + include_used, r.buf + r.pos, len);
                    include_used += len;
                } else if (take) {
                    atomic_store_u32(&x->truncated, 1);
                }
                r.pos += len;
            }
        }
        if (ok && take) {
            x->include_count = include_first + include_kept;
            x->include_chars_used = include_used;
            atomic_store_u64_(&x->file_includes[f], include_kept ? ((u64)include_first << 32) | include_kept : 0);
            x->name_chars_used = used;
            x->file_size[f] = size;
            x->file_modified[f] = modified;
            atomic_store_u64_(&x->file_symbols[f], ((u64)base << 32) | count);
            atomic_store_u64_(&x->file_refs[f], ((u64)ref_base << 32) | ref_count);
            atomic_store_u32(&x->file_state[f], SEARCH_FILE_CACHED);
            atomic_store_u32(&x->symbol_count, base + count);
            atomic_store_u32(&x->ref_count, ref_base + ref_count);
            enter_names(x, base, count);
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

// Writes any amount, in pieces that fit the buffer.
static void writer_put_large(CacheWriter* w, const void* data, u64 size) {
    const u8* in = (const u8*)data;
    while (size && w->ok) {
        u32 chunk = (u32)MIN(size, (u64)w->cap);
        writer_put(w, in, chunk);
        in += chunk;
        size -= chunk;
    }
}

static void writer_u32(CacheWriter* w, u32 v) { writer_put(w, &v, 4); }
static void writer_u64(CacheWriter* w, u64 v) { writer_put(w, &v, 8); }

// Whether file `f` gets a cache record: it was indexed whole, and a system
// header is still wanted (one nothing includes any more is dropped).
static b32 cache_record_kept(SearchIndex* x, u32 f) {
    u32 state = x->file_state[f];
    if (x->file_lang[f] == SOURCE_NONE || x->file_incomplete[f] ||
        (state != SEARCH_FILE_DONE && state != SEARCH_FILE_CACHED)) {
        return 0;
    }
    // A cancelled run has not found everything it wants: it keeps them all.
    u32 h = x->file_header[f];
    return h == INVALID_INDEX || atomic_load_u32(&x->cancel) || (h < SYSTEM_HEADER_MAX && header_is_wanted(x, h));
}

static void write_cache(SearchIndex* x, SearchWorker* worker, Arena* path_arena) {
    String path = str_make(x->cache_path, x->cache_path_len);
    ArenaMark mark = arena_mark(path_arena);
    String dir = path_directory(path);
    if (dir.len) platform_create_directory(path_arena, dir, 1);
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
    // Files that did not fit whole are not cached, so they are scanned again.
    u32 records = 0;
    for (u32 f = 0; f < x->file_count; ++f) records += cache_record_kept(x, f);
    writer_u32(&w, SEARCH_CACHE_MAGIC);
    writer_u32(&w, SEARCH_CACHE_VERSION);
    writer_u32(&w, records);
    writer_u32(&w, 0);
    for (u32 f = 0; f < x->file_count && w.ok; ++f) {
        if (!cache_record_kept(x, f)) continue;
        u64 range = x->file_symbols[f];
        u32 first = (u32)(range >> 32);
        u32 count = (u32)range;
        u64 refs = x->file_refs[f];
        u32 ref_first = (u32)(refs >> 32);
        u32 ref_count = (u32)refs;
        writer_u32(&w, x->file_path_len[f]);
        writer_u32(&w, count);
        writer_u32(&w, ref_count);
        writer_u32(&w, x->file_header[f] != INVALID_INDEX ? SEARCH_CACHE_EXTERNAL : 0u);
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
        writer_put_large(&w, x->ref_key + ref_first, (u64)ref_count * sizeof(u16));
        writer_put_large(&w, x->ref_check + ref_first, (u64)ref_count * sizeof(u32));
        writer_put_large(&w, x->ref_pos + ref_first, (u64)ref_count * sizeof(u32));
        u64 includes = x->file_includes[f];
        u32 include_first = (u32)(includes >> 32);
        u32 include_count = (u32)includes;
        if (include_first > x->include_count || include_count > x->include_count - include_first) include_count = 0;
        writer_u32(&w, include_count);
        for (u32 i = include_first; i < include_first + include_count; ++i) {
            u8 head[2] = { x->include_quoted[i], x->include_len[i] };
            writer_put(&w, head, 2);
            writer_put(&w, x->include_chars + x->include_name[i], x->include_len[i]);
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

// A worker's scan memory: path arena | symbols | reference columns | file contents.
struct ScanMemory {
    ScannedSymbol* syms;
    u32 sym_cap;
    ScannedInclude* includes;   // SEARCH_MAX_INCLUDES
    ScannedRefs refs;
    u32 ref_cap;
    u8* content;
    u64 content_cap;
};

static void scan_memory(u8* memory, u64 size, ScanMemory* m) {
    m->includes = (ScannedInclude*)(memory + size - (u64)SEARCH_MAX_INCLUDES * sizeof(ScannedInclude));
    size -= (u64)SEARCH_MAX_INCLUDES * sizeof(ScannedInclude);
    u64 avail = size - SEARCH_PATH_ARENA;
    m->sym_cap = (u32)((avail / 8) / sizeof(ScannedSymbol));
    m->syms = (ScannedSymbol*)(memory + SEARCH_PATH_ARENA);
    m->ref_cap = (u32)MIN((avail * 3 / 8) / (2 * sizeof(u32) + sizeof(u16)), (u64)(1u << 26));
    m->refs.check = (u32*)(m->syms + m->sym_cap);
    m->refs.pos = m->refs.check + m->ref_cap;
    m->refs.key = (u16*)(m->refs.pos + m->ref_cap);
    m->refs.count = 0;
    m->content = (u8*)(m->refs.key + m->ref_cap);
    m->content_cap = size - (u64)(m->content - memory) - 1;
}

// The text of a source file as read (in place): a UTF-8 byte order mark is
// skipped and UTF-16 keeps its ASCII code units, which is all identifiers need.
static String source_text(u8* text, u64 size) {
    if (size >= 3 && text[0] == 0xEF && text[1] == 0xBB && text[2] == 0xBF) {
        text += 3; // UTF-8 BOM (offsets stay relative to `text`)
        size -= 3;
    } else if (size >= 2 && ((text[0] == 0xFF && text[1] == 0xFE) || (text[0] == 0xFE && text[1] == 0xFF))) {
        u32 low = text[0] == 0xFF ? 0 : 1;
        u64 units = (size - 2) / 2;
        for (u64 i = 0; i < units; ++i) {
            u8 lo = text[2 + i * 2 + low];
            u8 hi = text[2 + i * 2 + (1 - low)];
            text[i] = hi ? (u8)'?' : lo;
        }
        size = units;
    }
    return str_make((const char*)text, (u32)size);
}

// Scans symbols and references of file `f`'s `source` into `m`; returns the
// symbols. System headers have no references (Find All References looks in
// the solution).
static u32 scan_source(SearchIndex* x, u32 f, String source, SourceLanguage lang, ScanMemory* m) {
    b32 truncated = 0;
    u32 n = symbols_scan(source, lang, m->syms, m->sym_cap, &truncated);
    if (truncated) atomic_store_u32(&x->truncated, 1);
    truncated = 0;
    m->refs.count = 0;
    if (x->file_header[f] == INVALID_INDEX) {
        m->refs.count = symbols_scan_references(source, lang, m->refs.key, m->refs.check, m->refs.pos, m->ref_cap,
                                                &truncated);
    }
    if (truncated) atomic_store_u32(&x->truncated, 1);
    return n;
}

// ---------------------------------------------------------------------------
// External Dependencies

static b32 push_chars(SearchIndex* x, String s, u32* out_offset);

// Lists the include directories' files, once: index thread 1 does it while
// thread 0 loads the cache (whose system headers come after the solution's
// files, so the table is usually ready before they are reached).
static void prepare_headers(SearchIndex* x, Arena* scratch) {
    if (atomic_load_u32(&x->headers_ready)) return;
    ArenaMark mark = arena_mark(scratch);
    String found[SYSTEM_HEADER_MAX_DIRS];
    const String* dirs = x->include_dirs;
    u32 count = x->include_dir_count;
    if (!x->headers_explicit) {
        count = system_headers_default_dirs(scratch, scratch, found, SYSTEM_HEADER_MAX_DIRS);
        dirs = found;
    }
    system_headers_scan(&x->headers, scratch, dirs, count);
    if (x->headers.truncated) atomic_store_u32(&x->truncated, 1);
    memset((u32*)x->header_file, 0xFF, (u64)SYSTEM_HEADER_MAX * sizeof(u32));
    arena_restore(mark);
    atomic_store_u32(&x->headers_ready, 1);
}

// Waits for prepare_headers on another index thread.
static void wait_headers(SearchIndex* x) {
    while (!atomic_load_u32(&x->headers_ready)) platform_sleep_ms(1);
}

void search_set_include_dirs(SearchIndex* x, const String* dirs, u32 count) {
    if (!x->initialized) return;
    x->include_dir_count = 0;
    u32 used = 0;
    for (u32 i = 0; i < count && x->include_dir_count < SYSTEM_HEADER_MAX_DIRS; ++i) {
        if (used + dirs[i].len > sizeof(x->include_dir_chars)) break;
        memcpy(x->include_dir_chars + used, dirs[i].data, dirs[i].len);
        x->include_dirs[x->include_dir_count++] = str_make(x->include_dir_chars + used, dirs[i].len);
        used += dirs[i].len;
    }
    x->headers_explicit = 1;
    atomic_store_u32(&x->headers_ready, 0);
}

// Appends system header `h` to the files (once). Returns its new file, or
// INVALID_INDEX when it already has one, is one of the solution's files or
// does not fit (the index is marked truncated).
static u32 add_external(SearchIndex* x, u32 h) {
    if (h >= x->headers.count || atomic_load_u32(&x->header_file[h]) != INVALID_INDEX) return INVALID_INDEX;
    char path[SEARCH_MAX_PATH];
    u32 len = system_headers_path(&x->headers, h, path, sizeof(path));
    String p = str_make(path, len);
    u32 added = INVALID_INDEX;
    spin_lock(&x->ext_lock);
    if (x->header_file[h] == INVALID_INDEX) {
        u32 f = x->file_count;
        u32 own = len ? strmap_get(&x->file_map, p) : INVALID_INDEX;
        u32 offset = 0;
        if (own != INVALID_INDEX) {
            atomic_store_u32(&x->header_file[h], own);   // the solution has it already
        } else if (!len || f >= x->config.max_files || !push_chars(x, p, &offset)) {
            atomic_store_u32(&x->header_file[h], SEARCH_HEADER_DROPPED);
            atomic_store_u32(&x->truncated, 1);
        } else {
            String stored = str_make(x->file_chars + offset, len);
            String name = path_file_name(stored);
            x->file_path[f] = offset;
            x->file_path_len[f] = len;
            x->file_name[f] = (u32)(name.data - stored.data);
            x->file_project[f] = x->external_label;
            x->file_project_len[f] = x->external_label_len;
            x->file_node[f] = INVALID_INDEX;
            x->file_name_mask[f] = search_char_mask(name.data, name.len);
            x->file_path_mask[f] = search_char_mask(stored.data, stored.len);
            x->file_lang[f] = SOURCE_C_FAMILY;   // <vector> has no extension
            x->file_tier[f] = 3;                 // not searched for text
            x->file_header[f] = h;
            x->file_includes[f] = 0;
            x->file_state[f] = SEARCH_FILE_PENDING;
            x->file_incomplete[f] = 0;
            x->file_symbols[f] = 0;
            x->file_refs[f] = 0;
            x->file_size[f] = 0;
            x->file_modified[f] = 0;
            x->file_stat[f] = SEARCH_STAT_UNKNOWN;
            x->live_queued[f] = 0;
            x->live_force[f] = 0;
            x->file_live_text[f] = 0;
            atomic_add_u32((volatile u32*)&x->source_file_count, 1);
            atomic_add_u32(&x->external_files, 1);
            atomic_store_u32(&x->header_file[h], f);
            atomic_store_u32(&x->file_count, f + 1);   // publishes the entry
            added = f;
        }
    }
    spin_unlock(&x->ext_lock);
    return added;
}

static inline b32 header_is_wanted(SearchIndex* x, u32 h) {
    return (atomic_load_u32(&x->header_wanted[h >> 5]) >> (h & 31)) & 1;
}

static inline void want_header(SearchIndex* x, u32 h) {
    u32 bit = 1u << (h & 31);
    volatile u32* word = &x->header_wanted[h >> 5];
    for (;;) {
        u32 old = atomic_load_u32(word);
        if ((old & bit) || atomic_cas_u32(word, old, old | bit) == old) return;
    }
}

// The system header an #include line of file `f` names, or INVALID_INDEX.
// A quoted name in a solution file that is the solution's own file next to
// it names that file instead.
static u32 include_header(SearchIndex* x, u32 f, String name, b32 quoted, Arena* scratch) {
    u32 from = x->file_header[f];
    u32 h = system_headers_find(&x->headers, name, quoted, from);
    if (h == INVALID_INDEX || !quoted || from != INVALID_INDEX) return h;
    ArenaMark mark = arena_mark(scratch);
    String own = path_join_normalize(scratch, path_directory(search_file_path(x, f)), name, PATH_SEP);
    b32 solution = own.len && strmap_get(&x->file_map, own) != INVALID_INDEX;
    arena_restore(mark);
    return solution ? INVALID_INDEX : h;
}

// File `f`'s text was scanned: keeps the #include lines that name system
// headers (and every <name> line, which a newer SDK may have) for the file
// and its cache record, and marks the headers a solution file includes as
// wanted (a system header's lines count only once it is wanted itself:
// propagate_wants). A file whose lines do not fit keeps none (the index is
// marked truncated).
static void note_includes(SearchIndex* x, u32 f, String source, ScanMemory* m, Arena* scratch) {
    if (!x->headers.count || x->file_lang[f] != SOURCE_C_FAMILY) return;
    b32 truncated = 0;
    u32 n = symbols_scan_includes(source, m->includes, SEARCH_MAX_INCLUDES, &truncated);
    u32 kept = 0;
    u32 chars = 0;
    for (u32 i = 0; i < n; ++i) {
        ScannedInclude* inc = &m->includes[i];
        String name = str_make(source.data + inc->start, inc->len);
        u32 h = name.len <= 255 ? include_header(x, f, name, inc->quoted, scratch) : INVALID_INDEX;
        if (h != INVALID_INDEX && x->file_header[f] == INVALID_INDEX) want_header(x, h);
        if (name.len > 255 || (h == INVALID_INDEX && inc->quoted)) continue;
        m->includes[kept++] = *inc;   // in place: kept <= i
        chars += name.len;
    }
    spin_lock(&x->publish_lock);
    u64 range = 0;
    if (kept && x->include_count + kept <= SEARCH_STORED_INCLUDES && x->include_chars_used + chars <= SEARCH_INCLUDE_CHARS) {
        range = ((u64)x->include_count << 32) | kept;
        for (u32 i = 0; i < kept; ++i) {
            u32 at = x->include_count + i;
            x->include_name[at] = x->include_chars_used;
            x->include_len[at] = (u8)m->includes[i].len;
            x->include_quoted[at] = m->includes[i].quoted;
            memcpy(x->include_chars + x->include_chars_used, source.data + m->includes[i].start, m->includes[i].len);
            x->include_chars_used += m->includes[i].len;
        }
        x->include_count += kept;
    } else if (kept) {
        atomic_store_u32(&x->truncated, 1);
    }
    atomic_store_u64_(&x->file_includes[f], range);
    spin_unlock(&x->publish_lock);
}

// The system headers file `f`'s kept #include lines name in this run's
// table are wanted.
static void want_kept_includes(SearchIndex* x, u32 f, Arena* scratch) {
    if (!x->headers.count) return;
    u64 range = atomic_load_u64(&x->file_includes[f]);
    u32 first = (u32)(range >> 32);
    u32 count = (u32)range;
    if (first > x->include_count || count > x->include_count - first) return;
    for (u32 i = first; i < first + count; ++i) {
        String name = str_make(x->include_chars + x->include_name[i], x->include_len[i]);
        u32 h = include_header(x, f, name, x->include_quoted[i], scratch);
        if (h != INVALID_INDEX) want_header(x, h);
    }
}

// The wanted system headers' own includes are wanted too, until nothing
// changes (one thread at a time, between rounds).
static void propagate_wants(SearchIndex* x, Arena* scratch) {
    for (b32 changed = 1; changed;) {
        changed = 0;
        for (u32 f = 0; f < x->file_count; ++f) {
            u32 h = x->file_header[f];
            if (h == INVALID_INDEX || h >= SYSTEM_HEADER_MAX || !header_is_wanted(x, h)) continue;
            u64 range = x->file_includes[f];
            u32 first = (u32)(range >> 32);
            u32 count = (u32)range;
            if (first > x->include_count || count > x->include_count - first) continue;
            for (u32 i = first; i < first + count; ++i) {
                String name = str_make(x->include_chars + x->include_name[i], x->include_len[i]);
                u32 g = include_header(x, f, name, x->include_quoted[i], scratch);
                if (g == INVALID_INDEX || header_is_wanted(x, g)) continue;
                want_header(x, g);
                changed = 1;
            }
        }
    }
}

// Appends every wanted header without a file, in header table order (one
// thread at a time). Writes up to `capacity` new files to `added` (may be
// null) and returns how many were appended.
static u32 append_wanted(SearchIndex* x, u32* added, u32 capacity) {
    u32 count = 0;
    for (u32 word = 0; word < (x->headers.count + 31) / 32; ++word) {
        u32 bits = atomic_load_u32(&x->header_wanted[word]);
        while (bits) {
            u32 low = bits & (0u - bits);
            bits &= bits - 1;
            u32 h = word * 32;
            while (!((low >> (h & 31)) & 1)) ++h;
            if (h >= x->headers.count || atomic_load_u32(&x->header_file[h]) != INVALID_INDEX) continue;
            u32 f = add_external(x, h);
            if (f == INVALID_INDEX) continue;
            if (added && count < capacity) added[count] = f;
            ++count;
        }
    }
    return count;
}

// Whether a system header in the files is no longer wanted (the cache is
// rewritten without it).
static b32 unwanted_externals(SearchIndex* x) {
    for (u32 f = 0; f < x->file_count; ++f) {
        u32 h = x->file_header[f];
        if (h != INVALID_INDEX && !header_is_wanted(x, h)) return 1;
    }
    return 0;
}

// The next file to index, or INVALID_INDEX when the round has none left.
static u32 claim_file(SearchIndex* x) {
    u32 f = atomic_add_u32(&x->next_file, 1);
    return f < x->file_count ? f : INVALID_INDEX;
}

// Indexes file `f`: keeps its cached symbols when its size and time still
// match, else reads and scans it. Either way the system headers it includes
// are wanted.
static void index_file(SearchIndex* x, u32 f, ScanMemory* m, Arena* path_arena) {
    SourceLanguage lang = (SourceLanguage)x->file_lang[f];
    if (lang == SOURCE_NONE) return;
    String path = search_file_path(x, f);
    ArenaMark mark = arena_mark(path_arena);
    b32 cached = x->file_state[f] == SEARCH_FILE_CACHED;
    if (cached) {
        PlatformFileInfo info = {};
        u32 stat = atomic_load_u32(&x->file_stat[f]);
        b32 known = stat == SEARCH_STAT_READ;
        if (known) {
            info.size = x->stat_size[f];
            info.modified = x->stat_modified[f];
        } else if (stat == SEARCH_STAT_UNKNOWN) {
            known = platform_file_info(path_arena, path, &info);
        }
        if (known && info.size == x->file_size[f] && info.modified == x->file_modified[f]) {
            arena_restore(mark);
            if (x->file_header[f] == INVALID_INDEX) want_kept_includes(x, f, path_arena);
            atomic_store_u32(&x->file_state[f], SEARCH_FILE_DONE);
            atomic_add_u32(&x->files_reused, 1);
            atomic_add_u32(&x->files_done, 1);
            return;
        }
    }
    PlatformFile file;
    PlatformFileInfo info;
    b32 ok = platform_file_open_read(path_arena, path, &file, &info);
    arena_restore(mark);
    if (ok) {
        if (info.size > m->content_cap) ok = 0;
        else ok = platform_file_read(&file, m->content, info.size);
        platform_file_close(&file);
    }
    if (ok) {
        String source = source_text(m->content, info.size);
        u32 n = scan_source(x, f, source, lang, m);
        publish_scanned(x, f, source.data, m->syms, n, &m->refs);
        note_includes(x, f, source, m, path_arena);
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
    // The cache changes when its record of the file went stale or the file
    // gets one. A file that still cannot be read (or still does not fit
    // whole) leaves it as it is, so it is not rewritten on every load.
    if (cached || (ok && !x->file_incomplete[f])) atomic_store_u32(&x->dirty, 1);
    atomic_add_u32(&x->files_done, 1);
}

// Indexes the files in rounds. In each round the threads index every file
// not indexed yet; the last thread to finish appends the system headers the
// round wanted (append_wanted) and, when there are any, starts the next
// round with them.
static void index_files(SearchIndex* x, SearchWorker* w, Arena* path_arena) {
    ScanMemory m;
    scan_memory(w->memory, w->memory_size, &m);
    u32 threads = x->config.threads;
    for (;;) {
        for (;;) {
            if (atomic_load_u32(&x->cancel)) break;
            u32 f = claim_file(x);
            if (f == INVALID_INDEX) break;
            index_file(x, f, &m, path_arena);
        }
        if (!x->headers.count) break;   // no system headers: a single round, as ever
        u32 round = atomic_load_u32(&x->round_seq);   // before leaving, so the next round is seen
        if (atomic_add_u32(&x->round_active, (u32)-1) == 1) {
            // Last one out of the round: nobody indexes now.
            u32 first = x->file_count;
            u32 added = 0;
            if (!atomic_load_u32(&x->cancel) && x->headers.count) {
                propagate_wants(x, path_arena);
                added = append_wanted(x, 0, 0);
            }
            b32 more = added != 0;
            atomic_store_u32(&x->round_more, more);
            if (more) {
                atomic_store_u32(&x->next_file, first);
                atomic_store_u32(&x->round_active, threads);
            }
            atomic_add_u32(&x->round_seq, 1);
            if (!more) break;
        } else {
            // The others wait briefly: the round ends with its slowest file.
            for (u32 spins = 0; atomic_load_u32(&x->round_seq) == round; ++spins) {
                if (spins < 64) platform_yield();
                else platform_sleep_ms(1);
            }
            if (!atomic_load_u32(&x->round_more)) break;
        }
    }
}

// Index threads 1..N-1 while thread 0 loads the cache: the size and time of
// each source file, in file order, until the cache is loaded. Checking a
// cached file is then a compare; the files not reached are checked as before.
static void stat_files(SearchIndex* x, Arena* path_arena) {
    while (!atomic_load_u32(&x->cache_done) && !atomic_load_u32(&x->cancel)) {
        u32 f = atomic_add_u32(&x->next_stat, 1);
        if (f >= atomic_load_u32(&x->file_count)) break;
        if (x->file_lang[f] == SOURCE_NONE) continue;
        ArenaMark mark = arena_mark(path_arena);
        PlatformFileInfo info;
        b32 found = platform_file_info(path_arena, search_file_path(x, f), &info);
        arena_restore(mark);
        x->stat_size[f] = info.size;
        x->stat_modified[f] = info.modified;
        atomic_store_u32(&x->file_stat[f], found ? SEARCH_STAT_READ : SEARCH_STAT_MISSING);
    }
}

static void index_thread(void* data) {
    SearchWorker* w = (SearchWorker*)data;
    SearchIndex* x = w->index;
    Arena path_arena;
    arena_init(&path_arena, w->memory, SEARCH_PATH_ARENA, "search path");
    for (;;) {
        platform_semaphore_wait(w->id == 0 ? &x->start_main : &x->start_others);
        if (atomic_load_u32(&x->shutdown)) break;
        u32 others = x->config.threads - 1;
        if (w->id == 0) {
            // The others read the source files' sizes and times meanwhile.
            if (others) platform_semaphore_signal(&x->start_others, others);
            index_stems(x);
            if (!others) prepare_headers(x, &path_arena);
            if (x->discard_cache) {
                if (x->cache_path_len) platform_delete_file(&path_arena, str_make(x->cache_path, x->cache_path_len));
            } else if (!atomic_load_u32(&x->cancel)) {
                load_cache(x, w, &path_arena);
            }
            atomic_store_u32(&x->cache_done, 1);
            if (others) platform_semaphore_signal(&x->cache_ready, others);
        } else {
            if (w->id == 1) prepare_headers(x, &path_arena);
            if (!x->discard_cache) stat_files(x, &path_arena);
            platform_semaphore_wait(&x->cache_ready);
        }
        wait_headers(x);   // the files' includes are looked up in it
        index_files(x, w, &path_arena);
        if (atomic_add_u32(&x->active, (u32)-1) == 1) {
            // Last one out: persist what was learned (also after a cancel,
            // which leaves the system headers as they were).
            if (!atomic_load_u32(&x->cancel) && unwanted_externals(x)) atomic_store_u32(&x->dirty, 1);
            if (atomic_load_u32(&x->dirty) && x->cache_path_len) write_cache(x, w, &path_arena);
            atomic_store_u32(&x->state, SEARCH_STATE_READY);
            atomic_store_u32(&x->busy, 0);
            // Live updates posted meanwhile go in now.
            platform_semaphore_signal(&x->live_wake, 1);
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

// Also holds outside readers (search_read_begin): they leave within a slice.
static void hold_search_thread(SearchIndex* x) {
    atomic_store_u32(&x->search_hold, 1);
    atomic_store_u32(&x->reader_hold, 1);
    while (atomic_load_u32(&x->search_busy) || atomic_load_u32(&x->readers)) platform_yield();
}

static void reset_index(SearchIndex* x, u32 state) {
    atomic_store_u32(&x->stems_ready, 0);
    x->file_count = 0;
    x->source_file_count = 0;
    memset((u32*)x->header_file, 0xFF, (u64)x->headers.count * sizeof(u32));
    memset((u32*)x->header_wanted, 0, SYSTEM_HEADER_MAX / 8);
    x->include_count = 0;
    x->include_chars_used = 0;
    atomic_store_u32(&x->external_files, 0);
    memset(x->find_tier_begin, 0, sizeof(x->find_tier_begin));
    x->file_chars_used = 0;
    memset(x->file_map.hashes, 0, (u64)x->file_map.capacity * sizeof(u64));
    x->file_map.count = 0;
    x->name_chars_used = 0;
    atomic_store_u32(&x->symbol_count, 0);
    atomic_store_u32(&x->ref_count, 0);
    atomic_store_u32(&x->next_file, 0);
    atomic_store_u32(&x->next_stat, 0);
    atomic_store_u32(&x->cache_done, 0);
    atomic_store_u32(&x->files_done, 0);
    atomic_store_u32(&x->files_parsed, 0);
    atomic_store_u64(&x->bytes_parsed, 0);
    atomic_store_u32(&x->files_reused, 0);
    atomic_store_u32(&x->files_skipped, 0);
    atomic_store_u32(&x->cache_loaded, 0);
    atomic_store_u32(&x->dirty, 0);
    atomic_store_u32(&x->truncated, 0);
    atomic_store_u32(&x->files_without_references, 0);
    atomic_store_u32(&x->cancel, 0);
    atomic_add_u32(&x->version, 1);
    memset((u32*)x->name_slots, 0xFF, ((u64)x->name_mask + 1) * sizeof(u32));
    atomic_add_u32(&x->names_version, 1);
    atomic_store_u32(&x->state, state);
    spin_lock(&x->results_lock);
    x->result_count = 0;
    x->ref_result_count = 0;
    memset(&x->ref_info, 0, sizeof(x->ref_info));
    atomic_store_u32(&x->searching, 0);
    x->ref_searching = 0;
    atomic_add_u32(&x->results_version, 1);
    atomic_add_u32(&x->ref_results_version, 1);
    spin_unlock(&x->results_lock);
}

static b32 push_chars(SearchIndex* x, String s, u32* out_offset) {
    if (x->file_chars_used + s.len > x->config.file_chars) return 0;
    *out_offset = (u32)x->file_chars_used;
    memcpy(x->file_chars + x->file_chars_used, s.data, s.len);
    x->file_chars_used += s.len;
    return 1;
}

// Both post under query_lock: a new number for the slot's query, whose
// results start empty.
static void replace_query_results(SearchIndex* x) {
    u32 seq = atomic_add_u32(&x->seq_counter, 1) + 1;
    x->search_prefer = 0;
    spin_lock(&x->results_lock);
    atomic_store_u32(&x->query_seq, seq);
    x->result_seq = seq;
    x->result_count = 0;
    x->searching = 1;
    ++x->results_version;
    spin_unlock(&x->results_lock);
}

static void replace_reference_results(SearchIndex* x) {
    u32 seq = atomic_add_u32(&x->seq_counter, 1) + 1;
    x->search_prefer = 0;
    spin_lock(&x->results_lock);
    atomic_store_u32(&x->ref_query_seq, seq);
    x->ref_searching = 1;
    ++x->ref_results_version;
    spin_unlock(&x->results_lock);
}

static void release_search_thread(SearchIndex* x) {
    atomic_store_u32(&x->reader_hold, 0);
    atomic_store_u32(&x->search_hold, 0);
    spin_lock(&x->query_lock);
    b32 rerun = x->query_len > 0;
    b32 rerun_refs = x->ref_query_len > 0;
    if (rerun) replace_query_results(x);
    if (rerun_refs) replace_reference_results(x);
    spin_unlock(&x->query_lock);
    if (rerun || rerun_refs) platform_semaphore_signal(&x->search_wake, 1);
}

// Keeps the live thread out (it finishes the file it is scanning) and
// takes control_lock; release_live_thread gives both back.
static void hold_live_thread(SearchIndex* x) {
    spin_lock(&x->control_lock);
    atomic_store_u32(&x->live_hold, 1);
    while (atomic_load_u32(&x->live_busy)) platform_yield();
}

static void release_live_thread(SearchIndex* x) {
    atomic_store_u32(&x->live_hold, 0);
    spin_unlock(&x->control_lock);
    platform_semaphore_signal(&x->live_wake, 1);
}

// Drops every live update (the files are about to change; search readers
// and posters are held).
static void reset_live(SearchIndex* x) {
    spin_lock(&x->live_lock);
    x->live_head = 0;
    x->live_count = 0;
    x->live_overflow = 0;
    x->live_overflow_next = 0;
    for (u32 i = 0; i < SEARCH_LIVE_TEXTS; ++i) x->live_texts[i].state = 0;
    memset(x->live_queued, 0, x->config.max_files);
    memset(x->live_force, 0, x->config.max_files);
    memset(x->file_live_text, 0, x->config.max_files);
    spin_unlock(&x->live_lock);
    x->live_spent_symbols = 0;
    x->live_spent_references = 0;
    x->live_spent_chars = 0;
    atomic_store_u32(&x->live_updates, 0);
    atomic_add_u32(&x->live_generation, 1);
    atomic_add_u32(&x->files_generation, 1);
}

void search_index_clear(SearchIndex* x) {
    if (!x->initialized) return;
    hold_live_thread(x);
    search_index_cancel(x);
    search_index_wait(x);
    hold_search_thread(x);
    reset_index(x, SEARCH_STATE_EMPTY);
    reset_live(x);
    release_search_thread(x);
    release_live_thread(x);
}

static void index_begin(SearchIndex* x, Tree* tree, Solution* sol, String cache_path, b32 discard_cache) {
    if (!x->initialized) return;
    hold_live_thread(x);
    search_index_cancel(x);
    search_index_wait(x);
    hold_search_thread(x);
    reset_index(x, SEARCH_STATE_INDEXING);
    reset_live(x);
    x->discard_cache = discard_cache;
    if (discard_cache) atomic_store_u32(&x->headers_ready, 0);   // a rebuild lists the include directories again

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
        // An opened folder's root is the folder, not a file.
        if (n->kind == NODE_SOLUTION && sol->format == SOLUTION_FORMAT_FOLDER) continue;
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
        x->file_header[f] = INVALID_INDEX;
        x->file_includes[f] = 0;
        if (x->file_tier[f] < 3) ++x->find_tier_begin[x->file_tier[f] + 1];
        x->file_state[f] = SEARCH_FILE_PENDING;
        x->file_incomplete[f] = 0;
        x->file_symbols[f] = 0;
        x->file_refs[f] = 0;
        x->file_size[f] = 0;
        x->file_modified[f] = 0;
        x->file_stat[f] = SEARCH_STAT_UNKNOWN;
        x->source_file_count += x->file_lang[f] != SOURCE_NONE;
        x->file_count = f + 1;
    }

    x->external_label_len = 0;
    if (push_chars(x, STR("External Dependencies"), &x->external_label)) x->external_label_len = 21;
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
        atomic_store_u32(&x->round_active, x->config.threads);
        platform_semaphore_signal(&x->start_main, 1);
    } else {
        index_stems(x);
        atomic_store_u32(&x->state, SEARCH_STATE_READY);
    }
    release_search_thread(x);
    release_live_thread(x);
}

void search_index_begin(SearchIndex* x, Tree* tree, Solution* sol, String cache_path) {
    index_begin(x, tree, sol, cache_path, 0);
}

void search_index_rebuild(SearchIndex* x, Tree* tree, Solution* sol, String cache_path) {
    index_begin(x, tree, sol, cache_path, 1);
}

// ---------------------------------------------------------------------------
// Live updates

enum SearchLiveTextState {
    SEARCH_LIVE_FREE = 0,
    SEARCH_LIVE_WRITING,   // the poster is copying the text in
    SEARCH_LIVE_READY,
    SEARCH_LIVE_BUSY,      // the live thread is copying it out
};

// The source file of `path` while the caller is a reader, or INVALID_INDEX.
static u32 live_file(SearchIndex* x, String path) {
    if (!path.len) return INVALID_INDEX;
    u32 f = strmap_get(&x->file_map, path);
    if (f >= x->file_count || x->file_lang[f] == SOURCE_NONE) return INVALID_INDEX;
    return f;
}

// Queues file `f` (live_lock held). A full ring checks every file instead.
static void live_enqueue(SearchIndex* x, u32 f, b32 force) {
    if (force) x->live_force[f] = 1;
    if (x->live_queued[f]) return;
    if (x->live_count >= SEARCH_LIVE_QUEUE) {
        if (!x->live_overflow) x->live_overflow_next = 0;
        x->live_overflow = 1;
        return;
    }
    x->live_queue[(x->live_head + x->live_count) % SEARCH_LIVE_QUEUE] = f;
    ++x->live_count;
    x->live_queued[f] = 1;
}

b32 search_live_text(SearchIndex* x, String path, String text) {
    if (!x->initialized || text.len > SEARCH_LIVE_TEXT_BYTES) return 0;
    if (!search_read_begin(x)) return 0;
    u32 f = live_file(x, path);
    SearchLiveText* slot = 0;
    if (f != INVALID_INDEX) {
        spin_lock(&x->live_lock);
        // A text of the file not taken yet is replaced; else a free slot.
        for (u32 i = 0; i < SEARCH_LIVE_TEXTS && !slot; ++i) {
            SearchLiveText* t = &x->live_texts[i];
            if (t->state == SEARCH_LIVE_READY && t->file == f) slot = t;
        }
        for (u32 i = 0; i < SEARCH_LIVE_TEXTS && !slot; ++i) {
            if (x->live_texts[i].state == SEARCH_LIVE_FREE) slot = &x->live_texts[i];
        }
        if (slot) {
            slot->state = SEARCH_LIVE_WRITING;
            slot->file = f;
        }
        spin_unlock(&x->live_lock);
    }
    if (slot) {
        if (text.len) memcpy(slot->text, text.data, text.len);
        spin_lock(&x->live_lock);
        slot->length = text.len;
        slot->seq = ++x->live_seq;
        slot->state = SEARCH_LIVE_READY;
        spin_unlock(&x->live_lock);
    }
    search_read_end(x);
    if (slot) platform_semaphore_signal(&x->live_wake, 1);
    return slot != 0;
}

static b32 live_post_file(SearchIndex* x, String path, b32 force) {
    if (!x->initialized || !search_read_begin(x)) return 0;
    u32 f = live_file(x, path);
    if (f != INVALID_INDEX) {
        spin_lock(&x->live_lock);
        live_enqueue(x, f, force);
        spin_unlock(&x->live_lock);
    }
    search_read_end(x);
    if (f != INVALID_INDEX) platform_semaphore_signal(&x->live_wake, 1);
    return f != INVALID_INDEX;
}

b32 search_live_disk(SearchIndex* x, String path) {
    return live_post_file(x, path, 0);
}

b32 search_live_close(SearchIndex* x, String path) {
    return live_post_file(x, path, 1);
}

void search_live_check_all(SearchIndex* x) {
    if (!x->initialized) return;
    spin_lock(&x->live_lock);
    if (!x->live_overflow) x->live_overflow_next = 0;
    x->live_overflow = 1;
    spin_unlock(&x->live_lock);
    platform_semaphore_signal(&x->live_wake, 1);
}

void search_live_wait(SearchIndex* x) {
    if (!x->initialized) return;
    for (;;) {
        SearchProgress progress;
        search_progress(x, &progress);
        b32 waiting = progress.live_pending && !atomic_load_u32(&x->live_hold) &&
                      progress.state != SEARCH_STATE_EMPTY;
        if (!waiting && !atomic_load_u32(&x->live_busy) && !atomic_load_u32(&x->busy)) break;
        platform_sleep_ms(1);
    }
}

// Starts the index over from its cache, keeping the files: the room retired
// data took is free again, and files that changed on disk are read again.
// Runs on the live thread (live_busy set). Returns 0 when it cannot now.
static b32 live_restart(SearchIndex* x) {
    if (atomic_cas_u32(&x->control_lock, 0, 1) != 0) return 0;   // index_begin is replacing the index
    if (atomic_load_u32(&x->live_hold) || atomic_load_u32(&x->state) != SEARCH_STATE_READY ||
        atomic_load_u32(&x->busy) || !x->config.threads) {
        spin_unlock(&x->control_lock);
        return 0;
    }
    hold_search_thread(x);
    x->name_chars_used = 0;
    atomic_store_u32(&x->symbol_count, 0);
    atomic_store_u32(&x->ref_count, 0);
    atomic_store_u32(&x->next_file, 0);
    atomic_store_u32(&x->next_stat, 0);
    atomic_store_u32(&x->cache_done, 0);
    atomic_store_u32(&x->files_done, 0);
    atomic_store_u32(&x->files_parsed, 0);
    atomic_store_u64(&x->bytes_parsed, 0);
    atomic_store_u32(&x->files_reused, 0);
    atomic_store_u32(&x->files_skipped, 0);
    atomic_store_u32(&x->cache_loaded, 0);
    atomic_store_u32(&x->dirty, 0);
    atomic_store_u32(&x->truncated, 0);
    atomic_store_u32(&x->files_without_references, 0);
    atomic_store_u32(&x->cancel, 0);
    // The run rebuilds the stem table: Toggle Header/Source waits for it.
    atomic_store_u32(&x->stems_ready, 0);
    memset((u32*)x->header_wanted, 0, SYSTEM_HEADER_MAX / 8);
    x->include_count = 0;
    x->include_chars_used = 0;
    for (u32 f = 0; f < x->file_count; ++f) {
        x->file_includes[f] = 0;
        x->file_state[f] = SEARCH_FILE_PENDING;
        x->file_incomplete[f] = 0;
        x->file_symbols[f] = 0;
        x->file_refs[f] = 0;
        x->file_size[f] = 0;
        x->file_modified[f] = 0;
        x->file_stat[f] = SEARCH_STAT_UNKNOWN;
    }
    atomic_add_u32(&x->version, 1);
    memset((u32*)x->name_slots, 0xFF, ((u64)x->name_mask + 1) * sizeof(u32));
    atomic_add_u32(&x->names_version, 1);
    spin_lock(&x->results_lock);
    x->result_count = 0;
    x->ref_result_count = 0;
    memset(&x->ref_info, 0, sizeof(x->ref_info));
    atomic_add_u32(&x->results_version, 1);
    atomic_add_u32(&x->ref_results_version, 1);
    spin_unlock(&x->results_lock);
    // The run reads changed files itself; open documents post their texts again.
    spin_lock(&x->live_lock);
    x->live_head = 0;
    x->live_count = 0;
    x->live_overflow = 0;
    memset(x->live_queued, 0, x->file_count);
    memset(x->live_force, 0, x->file_count);
    memset(x->file_live_text, 0, x->file_count);
    spin_unlock(&x->live_lock);
    x->live_spent_symbols = 0;
    x->live_spent_references = 0;
    x->live_spent_chars = 0;
    atomic_add_u32(&x->live_generation, 1);
    atomic_add_u32(&x->live_restarts, 1);
    x->discard_cache = 0;
    atomic_store_u32(&x->state, SEARCH_STATE_INDEXING);
    atomic_store_u32(&x->busy, 1);
    atomic_store_u32(&x->active, x->config.threads);
    atomic_store_u32(&x->round_active, x->config.threads);
    platform_semaphore_signal(&x->start_main, 1);
    release_search_thread(x);
    spin_unlock(&x->control_lock);
    return 1;
}

// Whether publishing `n` symbols and the scanned references of file `f` fits
// the room left. When it does not but starting over would free enough, 0.
static b32 live_fits(SearchIndex* x, ScanMemory* m, u32 n) {
    u64 chars = 0;
    for (u32 i = 0; i < n; ++i) chars += MIN(m->syms[i].name_len, (u32)SEARCH_MAX_NAME);
    u64 symbols = atomic_load_u32(&x->symbol_count);
    u64 refs = atomic_load_u32(&x->ref_count);
    b32 fits = symbols + n <= x->config.max_symbols && refs + m->refs.count <= x->config.max_references &&
               x->name_chars_used + chars <= x->config.name_chars;
    if (fits) return 1;
    // Starting over frees what live updates retired.
    b32 helps = symbols - x->live_spent_symbols + n <= x->config.max_symbols &&
                refs - x->live_spent_references + m->refs.count <= x->config.max_references &&
                x->name_chars_used - x->live_spent_chars + chars <= x->config.name_chars;
    return !helps;   // nothing to gain: publish what fits (the index is marked truncated)
}

// Counts the live data of file `f` as retired (it is about to be replaced).
static void live_spend(SearchIndex* x, u32 f) {
    u64 range = atomic_load_u64(&x->file_symbols[f]);
    u64 refs = atomic_load_u64(&x->file_refs[f]);
    u32 first = (u32)(range >> 32);
    u32 count = (u32)range;
    x->live_spent_symbols += count;
    x->live_spent_references += (u32)refs;
    for (u32 i = 0; i < count; ++i) x->live_spent_chars += x->symbol_name_len[first + i];
}

// Appends the wanted system headers without a file and queues them (the
// live thread reads them next). A ring that fills checks every file.
static void live_append_wanted(SearchIndex* x, Arena* path_arena) {
    if (!x->headers.count) return;
    u32 first = x->file_count;
    propagate_wants(x, path_arena);
    append_wanted(x, 0, 0);
    u32 end = x->file_count;
    spin_lock(&x->live_lock);
    for (u32 f = first; f < end; ++f) live_enqueue(x, f, 0);
    spin_unlock(&x->live_lock);
}

// Scans `source` as file `f` and publishes it. Returns 0 (nothing changed)
// when the index must start over first.
static b32 live_publish(SearchIndex* x, u32 f, String source, ScanMemory* m, Arena* path_arena) {
    u32 n = scan_source(x, f, source, (SourceLanguage)x->file_lang[f], m);
    if (!live_fits(x, m, n) && live_restart(x)) return 0;
    live_spend(x, f);
    publish_scanned(x, f, source.data, m->syms, n, &m->refs);
    atomic_add_u32(&x->live_updates, 1);
    // System headers it now includes are read next (`#include <Windows.h>`
    // just typed), and the ones those include after them.
    note_includes(x, f, source, m, path_arena);
    live_append_wanted(x, path_arena);
    return 1;
}

// File `f` changed on disk (or must be read again with `force`).
static void live_disk(SearchIndex* x, u32 f, b32 force, ScanMemory* m, Arena* path_arena) {
    if (x->file_lang[f] == SOURCE_NONE || (x->file_live_text[f] && !force)) return;
    String path = search_file_path(x, f);
    ArenaMark mark = arena_mark(path_arena);
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    b32 found = platform_file_info(path_arena, path, &info);
    if (found && !force && x->file_state[f] == SEARCH_FILE_DONE && info.size == x->file_size[f] &&
        info.modified == x->file_modified[f]) {
        arena_restore(mark);
        return;
    }
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    b32 ok = found && platform_file_open_read(path_arena, path, &file, &info);
    arena_restore(mark);
    if (ok && info.size > m->content_cap) {
        // Too large for the live thread: the next load reads it.
        platform_file_close(&file);
        x->file_size[f] = 0;
        x->file_modified[f] = 0;
        return;
    }
    if (ok) {
        ok = platform_file_read(&file, m->content, info.size);
        platform_file_close(&file);
    }
    if (!ok && found) {
        // There but not readable now (another program has it open): keep
        // what the index has and read it at the next report, check or load.
        x->file_size[f] = 0;
        x->file_modified[f] = 0;
        if (force) x->file_live_text[f] = 0;
        return;
    }
    if (!ok) {
        // Gone: it has no symbols now.
        live_spend(x, f);
        spin_lock(&x->publish_lock);
        retire_file(x, f);
        spin_unlock(&x->publish_lock);
        x->file_live_text[f] = 0;
        atomic_store_u32(&x->file_state[f], SEARCH_FILE_FAILED);
        return;
    }
    if (!live_publish(x, f, source_text(m->content, info.size), m, path_arena)) return;   // the run reads it
    x->file_size[f] = info.size;
    x->file_modified[f] = info.modified;
    x->file_live_text[f] = 0;
    atomic_store_u32(&x->file_state[f], SEARCH_FILE_DONE);
}

// Takes and scans one live update. Returns 0 when there is none.
static b32 live_step(SearchIndex* x, ScanMemory* m, Arena* path_arena) {
    // Open documents first, oldest post first.
    spin_lock(&x->live_lock);
    SearchLiveText* text = 0;
    for (u32 i = 0; i < SEARCH_LIVE_TEXTS; ++i) {
        SearchLiveText* t = &x->live_texts[i];
        if (t->state == SEARCH_LIVE_READY && (!text || t->seq < text->seq)) text = t;
    }
    if (text) text->state = SEARCH_LIVE_BUSY;
    spin_unlock(&x->live_lock);
    if (text) {
        u32 f = text->file;
        // A text longer than this thread's buffer is scanned as far as it
        // fits and the file is marked incomplete (the app's sizes never cut).
        b32 cut = (u64)text->length > m->content_cap;
        u32 length = (u32)MIN((u64)text->length, m->content_cap);
        memcpy(m->content, text->text, length);
        spin_lock(&x->live_lock);
        text->state = SEARCH_LIVE_FREE;
        spin_unlock(&x->live_lock);
        if (f < x->file_count && x->file_lang[f] != SOURCE_NONE) {
            if (live_publish(x, f, source_text(m->content, length), m, path_arena)) {
                // Read from the disk again at the next load, and left alone until closed.
                x->file_size[f] = 0;
                x->file_modified[f] = 0;
                x->file_live_text[f] = 1;
                if (cut) {
                    x->file_incomplete[f] = 1;
                    atomic_store_u32(&x->truncated, 1);
                }
                atomic_store_u32(&x->file_state[f], SEARCH_FILE_DONE);
            } else {
                // The index starts over; the poster sends its texts again.
            }
        }
        return 1;
    }
    spin_lock(&x->live_lock);
    u32 f = INVALID_INDEX;
    b32 force = 0;
    if (x->live_count) {
        f = x->live_queue[x->live_head];
        x->live_head = (x->live_head + 1) % SEARCH_LIVE_QUEUE;
        --x->live_count;
        x->live_queued[f] = 0;
    } else if (x->live_overflow) {
        if (x->live_overflow_next < x->file_count) f = x->live_overflow_next++;
        else x->live_overflow = 0;
    }
    if (f != INVALID_INDEX) {
        force = x->live_force[f];
        x->live_force[f] = 0;
    }
    b32 more = x->live_overflow;
    spin_unlock(&x->live_lock);
    if (f == INVALID_INDEX) return more;
    live_disk(x, f, force, m, path_arena);
    return 1;
}

static void live_thread(void* data) {
    SearchIndex* x = (SearchIndex*)data;
    Arena path_arena;
    arena_init(&path_arena, x->live_memory, SEARCH_PATH_ARENA, "search live path");
    ScanMemory m;
    scan_memory(x->live_memory, MIN(x->config.worker_memory, (u64)SEARCH_LIVE_MEMORY), &m);
    for (;;) {
        platform_semaphore_wait(&x->live_wake);
        while (!atomic_load_u32(&x->shutdown)) {
            atomic_store_u32(&x->live_busy, 1);
            // The holder sets live_hold before it waits for live_busy to clear.
            if (atomic_load_u32(&x->live_hold) || atomic_load_u32(&x->state) != SEARCH_STATE_READY) {
                atomic_store_u32(&x->live_busy, 0);
                break;
            }
            b32 did = live_step(x, &m, &path_arena);
            atomic_store_u32(&x->live_busy, 0);
            if (!did) break;
        }
        if (atomic_load_u32(&x->shutdown)) break;
    }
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

void search_references_query(SearchIndex* x, String name) {
    if (!x->initialized) return;
    spin_lock(&x->query_lock);
    u32 len = 0;
    while (len < name.len && len < SEARCH_MAX_QUERY && name.data[len] != ' ' && name.data[len] != '\t' &&
           name.data[len] != '\r' && name.data[len] != '\n') {
        x->ref_query_text[len] = name.data[len];
        ++len;
    }
    x->ref_query_len = len;
    replace_reference_results(x);
    spin_unlock(&x->query_lock);
    platform_semaphore_signal(&x->search_wake, 1);
}

u32 search_reference_results(SearchIndex* x, u64* out, u32 capacity, u32* version, b32* searching,
                             SearchReferenceInfo* info) {
    if (info) memset(info, 0, sizeof(*info));
    if (!x->initialized) {
        if (version) *version = 0;
        if (searching) *searching = 0;
        return 0;
    }
    spin_lock(&x->results_lock);
    u32 seq = atomic_load_u32(&x->ref_query_seq);
    b32 current = x->ref_result_seq == seq;
    u32 n = current ? MIN(x->ref_result_count, capacity) : 0;
    memcpy(out, x->ref_results, (u64)n * sizeof(u64));
    if (info && current) *info = x->ref_info;
    if (version) *version = x->ref_results_version;
    if (searching) *searching = x->ref_searching || x->ref_result_seq != seq;
    spin_unlock(&x->results_lock);
    return n;
}

b32 search_reference_preview(SearchIndex* x, u32 generation, u32 result, char* out, u32 capacity) {
    if (!capacity) return 0;
    out[0] = 0;
    if (!x->initialized || !generation || result >= SEARCH_MAX_REFERENCES) return 0;
    // A per-result sequence lock: the generation that wrote the text, read
    // before and after copying it.
    if (atomic_load_u32(&x->ref_preview_ready[result]) != generation) return 0;
    const char* text = x->ref_previews + (u64)result * SEARCH_REFERENCE_PREVIEW;
    u32 n = 0;
    while (n + 1 < capacity && n + 1 < SEARCH_REFERENCE_PREVIEW && text[n]) {
        out[n] = text[n];
        ++n;
    }
    out[n] = 0;
    if (atomic_load_u32(&x->ref_preview_ready[result]) != generation) {
        out[0] = 0;
        return 0;
    }
    return 1;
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
        b32 searching, references;
        SearchResult dummy;
        u64 key;
        search_results(x, &dummy, 0, 0, &searching);
        search_reference_results(x, &key, 0, 0, &references, 0);
        if (!searching && !references) break;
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
    u32  other_seq;  // the other slot's query when this one started
    u32  skip[256];
    u16  ref_key;    // reference queries
    u32  ref_check;
};

static inline b32 better(const SearchResult& a, const SearchResult& b) {
    if (a.score != b.score) return a.score > b.score;
    if (a.tie != b.tie) return a.tie < b.tie;
    return a.item < b.item;
}

static void top_insert(SearchIndex* x, u32 item, s32 score, u32 tie) {
    SearchResult r = { item, score, 0, 0, tie, {} };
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

// A query stops for a newer one in either slot, a hold or shutdown.
static b32 interrupted(SearchIndex* x, const Query* q) {
    b32 refs = q->mode == SEARCH_REFERENCES;
    u32 own = atomic_load_u32(refs ? &x->ref_query_seq : &x->query_seq);
    u32 other = atomic_load_u32(refs ? &x->query_seq : &x->ref_query_seq);
    return own != q->seq || other != q->other_seq || atomic_load_u32(&x->search_hold) ||
           atomic_load_u32(&x->shutdown);
}

// A query that only waits for the index to grow lets a waiting query of the
// other slot run first; it is answered again afterwards.
static b32 yield_to_other_slot(SearchIndex* x, const Query* q) {
    b32 refs = q->mode == SEARCH_REFERENCES;
    spin_lock(&x->query_lock);
    b32 waiting = refs ? x->query_seq != x->main_answered : x->ref_query_seq != x->ref_answered;
    if (waiting) x->search_prefer = refs ? 1u : 2u;
    spin_unlock(&x->query_lock);
    return waiting;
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
        if (x->file_header[f] != INVALID_INDEX) continue;   // External Dependencies are not opened by name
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
        top_insert(x, f, score, 0);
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
        // Symbol indices follow publishing order, which varies with thread
        // timing; within a file they follow the source.
        u32 tie = x->symbol_file[s];
        if (x->top_count == SEARCH_MAX_RESULTS) {
            SearchResult r = { s, score, 0, 0, tie, {} };
            if (!better(r, x->top[SEARCH_MAX_RESULTS - 1])) continue;
        }
        top_insert(x, s, score, tie);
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
    if (!x->find_dirty || interrupted(x, q)) return;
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
    if (!interrupted(x, q)) {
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
        if (interrupted(x, q) || file_index > atomic_load_u32(&x->find_cutoff)) {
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
                if (interrupted(x, q) || file_index > atomic_load_u32(&x->find_cutoff)) {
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
        if (file_hits == SEARCH_MAX_RESULTS || interrupted(x, q)) {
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
    return !interrupted(x, q);
}

static void ref_scan_group(SearchIndex* x, SearchFindWorker* w, Query* q, u32 group);
static void ref_preview_runs(SearchFindWorker* w, Query* q, Arena* scratch);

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
        if (q->mode == SEARCH_REFERENCES) {
            if (x->ref_phase == 0) ref_scan_group(x, w, q, (u32)(w - x->find_workers));
            else ref_preview_runs(w, q, &scratch);
            atomic_add_u32(&x->find_pending, (u32)-1);
            continue;
        }
        w->count = 0;
        w->last_flush_ticks = 0;
        for (;;) {
            if (interrupted(x, q)) break;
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
        if (interrupted(x, q)) return 0;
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
        if (interrupted(x, q)) return 0;
        if (x->top_count == SEARCH_MAX_RESULTS) break;
    }
    publish_results(x, q->seq, 0);
    return 1;
}

// ---------------------------------------------------------------------------
// Find All References

// Streams over the key column of one file's live range. Only key matches
// touch the check and position columns.
static void ref_scan_range(SearchIndex* x, SearchFindWorker* w, Query* q, u32 file, u32 first, u32 count) {
    const u16* keys = x->ref_key + first;
    const u16 key = q->ref_key;
    u32 i = 0;
#if defined(SEARCH_SSE2)
    // 32 keys (one cache line) per step; a 16-bit key matches by chance once
    // in 65536 references, so the check column is almost never read.
    __m128i want = _mm_set1_epi16((short)key);
    for (; i + 32 <= count; i += 32) {
        __m128i a = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(keys + i)), want);
        __m128i b = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(keys + i + 8)), want);
        __m128i c = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(keys + i + 16)), want);
        __m128i d = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(keys + i + 24)), want);
        if (!_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(a, b), _mm_or_si128(c, d)))) continue;
        for (u32 j = i; j < i + 32; ++j) {
            if (keys[j] != key || x->ref_check[first + j] != q->ref_check) continue;
            if (w->ref_hit_count < SEARCH_MAX_REFERENCES)
                w->ref_hits[w->ref_hit_count++] = ((u64)file << 32) | x->ref_pos[first + j];
            ++w->ref_hit_total;
        }
    }
#endif
    for (; i < count; ++i) {
        if (keys[i] != key || x->ref_check[first + i] != q->ref_check) continue;
        if (w->ref_hit_count < SEARCH_MAX_REFERENCES)
            w->ref_hits[w->ref_hit_count++] = ((u64)file << 32) | x->ref_pos[first + i];
        ++w->ref_hit_total;
    }
}

// Scans the files of one contiguous group in order, so the hits of a group
// are sorted and the groups concatenate into a sorted result.
static void ref_scan_group(SearchIndex* x, SearchFindWorker* w, Query* q, u32 group) {
    w->ref_hit_count = 0;
    w->ref_hit_total = 0;
    u32 end = x->ref_group_begin[group + 1];
    for (u32 f = x->ref_group_begin[group]; f < end; ++f) {
        if ((f & 1023) == 0 && interrupted(x, q)) return;
        // Ranges are published after their data, with whole 64-bit stores.
        u64 range = load_range(&x->file_refs[f]);
        if ((u32)range) ref_scan_range(x, w, q, f, (u32)(range >> 32), (u32)range);
    }
}

static void ref_copy_preview(char* out, const u8* line, u32 length, u32 column) {
    // Find the byte of the UTF-16 column, then show the line from a little
    // before it (or from its first non-blank character).
    u32 at = 0;
    for (u32 units = 0; at < length && units < column; ++at) {
        if ((line[at] & 0xC0) != 0x80) units += (line[at] & 0xF8) == 0xF0 ? 2 : 1;
    }
    while (at < length && (line[at] & 0xC0) == 0x80) ++at;
    u32 begin = 0;
    while (begin < at && (line[begin] == ' ' || line[begin] == '\t')) ++begin;
    if (at - begin > 64) {
        begin = at - 48;
        while (begin < at && (line[begin] & 0xC0) == 0x80) ++begin;
    }
    u32 end = begin;
    while (end < length && end - begin < SEARCH_REFERENCE_PREVIEW - 1) ++end;
    if (end < length) {
        while (end > begin && (line[end] & 0xC0) == 0x80) --end; // whole code points only
    }
    for (u32 i = begin; i < end; ++i) out[i - begin] = line[i] == '\t' || !line[i] ? ' ' : (char)line[i];
    out[end - begin] = 0;
}

static void ref_store_preview(SearchIndex* x, u32 result, u32 generation, const u8* line, u32 length) {
    while (length && (line[length - 1] == '\r' || line[length - 1] == ' ' || line[length - 1] == '\t')) --length;
    atomic_store_u32(&x->ref_preview_ready[result], 0);
    ref_copy_preview(x->ref_previews + (u64)result * SEARCH_REFERENCE_PREVIEW, line, length,
                     search_reference_column(x->ref_results[result]));
    atomic_store_u32(&x->ref_preview_ready[result], generation);
}

// Reads one file once, in chunks, and fills the previews of its results
// [begin, end) (sorted by line).
static void ref_preview_file(SearchFindWorker* w, Query* q, u32 begin, u32 end, u32 generation, Arena* scratch) {
    SearchIndex* x = w->index;
    u32 file = search_reference_file(x->ref_results[begin]);
    arena_reset(scratch);
    PlatformFile handle;
    PlatformFileInfo info;
    if (file >= x->file_count || !platform_file_open_read(scratch, search_file_path(x, file), &handle, &info)) return;
    u8* buffer = w->buffer;
    const u32 capacity = SEARCH_FIND_BUFFER;
    u64 remaining = info.size;
    u32 length = 0;     // bytes in the buffer
    u32 line_start = 0; // start of the current line in the buffer
    u32 cursor = 0;     // next byte to look at for a newline
    u32 line = 1;
    b32 first = 1;
    b32 skipping = 0;   // the rest of an overlong line is being discarded
    u32 r = begin;
    while (r < end) {
        if (interrupted(x, q)) break;
        u32 target = search_reference_line(x->ref_results[r]);
        const u8* newline = cursor < length ? (const u8*)memchr(buffer + cursor, '\n', length - cursor) : 0;
        u32 line_end;
        if (newline) {
            line_end = (u32)(newline - buffer);
        } else if (remaining) {
            if (skipping) {
                line_start = cursor = length = 0;
            } else if (line_start == 0 && length == capacity) {
                // An overlong line: preview its head, discard the rest.
                while (r < end && search_reference_line(x->ref_results[r]) == line) {
                    ref_store_preview(x, r, generation, buffer, length);
                    ++r;
                }
                skipping = 1;
                line_start = cursor = length = 0;
            } else {
                memmove(buffer, buffer + line_start, length - line_start);
                length -= line_start;
                cursor = length;
                line_start = 0;
            }
            u32 amount = (u32)MIN((u64)(capacity - length), remaining);
            if (!platform_file_read(&handle, buffer + length, amount)) break;
            remaining -= amount;
            if (first) {
                first = 0;
                if (amount >= 2 && ((buffer[0] == 0xFF && buffer[1] == 0xFE) || (buffer[0] == 0xFE && buffer[1] == 0xFF)))
                    break; // UTF-16 text: no preview
                if (amount >= 3 && buffer[0] == 0xEF && buffer[1] == 0xBB && buffer[2] == 0xBF) {
                    memmove(buffer, buffer + 3, amount - 3);
                    amount -= 3;
                }
            }
            length += amount;
            continue;
        } else {
            if (line_start >= length && !skipping) break; // past the end of the file
            line_end = length;
        }
        if (skipping) {
            skipping = 0;
        } else if (line == target) {
            while (r < end && search_reference_line(x->ref_results[r]) == line) {
                ref_store_preview(x, r, generation, buffer + line_start, line_end - line_start);
                ++r;
            }
        } else if (target < line) {
            ++r; // stale position (the file changed since it was indexed)
            continue;
        }
        ++line;
        line_start = cursor = line_end + 1;
        if (!newline) break;
    }
    platform_file_close(&handle);
}

static void ref_preview_runs(SearchFindWorker* w, Query* q, Arena* scratch) {
    SearchIndex* x = w->index;
    u32 generation = x->ref_generation;
    for (;;) {
        if (interrupted(x, q)) break;
        u32 run = atomic_add_u32(&x->ref_next_run, 1);
        if (run >= x->ref_run_count) break;
        ref_preview_file(w, q, x->ref_runs[run], x->ref_runs[run + 1], generation, scratch);
    }
}

// Wakes `workers` content workers for the current reference phase and waits
// for them. Short phases are waited for by yielding, not sleeping.
static void ref_run_workers(SearchIndex* x, Query* q, u32 workers, b32 publish_progress) {
    x->find_query = q;
    atomic_store_u32(&x->find_pending, workers);
    for (u32 i = 0; i < workers; ++i) platform_semaphore_signal(&x->find_workers[i].wake, 1);
    u64 last = platform_ticks();
    while (atomic_load_u32(&x->find_pending)) {
        if (publish_progress) {
            platform_sleep_ms(1);
            u64 now = platform_ticks();
            if (platform_ticks_to_ms(now - last) >= 16) {
                // Previews arrived: let readers repaint.
                spin_lock(&x->results_lock);
                if (x->ref_result_seq == q->seq) ++x->ref_results_version;
                spin_unlock(&x->results_lock);
                last = now;
            }
        } else {
            platform_yield();
        }
    }
}

static void publish_references(SearchIndex* x, Query* q, u32 count, const SearchReferenceInfo* info, b32 searching) {
    spin_lock(&x->results_lock);
    if (q->seq == atomic_load_u32(&x->ref_query_seq)) {
        x->ref_result_count = count;
        x->ref_info = *info;
        x->ref_result_seq = q->seq;
        x->ref_searching = searching;
        ++x->ref_results_version;
    }
    spin_unlock(&x->results_lock);
}

// One full pass: scan every file's references, then load previews. Returns 0
// when interrupted.
static b32 ref_query_pass(SearchIndex* x, Query* q, b32 more_coming) {
    u64 start = platform_ticks();
    // Split the files into contiguous groups of about equal reference counts.
    u32 files = x->file_count;
    u64 total = 0;
    for (u32 f = 0; f < files; ++f) total += (u32)load_range(&x->file_refs[f]);
    u32 workers = (u32)MIN((u64)x->find_thread_count, total / 65536 + 1);
    if (workers == 0) workers = 1;
    u32 group = 0;
    u64 seen = 0;
    x->ref_group_begin[0] = 0;
    for (u32 f = 0; f < files && group + 1 < workers; ++f) {
        seen += (u32)load_range(&x->file_refs[f]);
        if (seen * workers >= total * (group + 1)) x->ref_group_begin[++group] = f + 1;
    }
    while (group < workers) x->ref_group_begin[++group] = files;

    x->ref_phase = 0;
    if (workers == 1 || x->find_thread_count == 0) {
        ref_scan_group(x, &x->find_workers[0], q, 0); // small: no thread hop
    } else {
        ref_run_workers(x, q, workers, 0);
    }
    if (interrupted(x, q)) return 0;

    // Concatenate the groups (already in order) and count distinct files.
    SearchReferenceInfo info;
    memset(&info, 0, sizeof(info));
    u32 count = 0;
    for (u32 g = 0; g < workers; ++g) {
        SearchFindWorker* w = &x->find_workers[g];
        u32 take = MIN(w->ref_hit_count, (u32)SEARCH_MAX_REFERENCES - count);
        memcpy(x->ref_results + count, w->ref_hits, (u64)take * sizeof(u64));
        count += take;
        info.total += w->ref_hit_total;
    }
    x->ref_run_count = 0;
    for (u32 i = 0; i < count; ++i) {
        if (i == 0 || search_reference_file(x->ref_results[i]) != search_reference_file(x->ref_results[i - 1]))
            x->ref_runs[x->ref_run_count++] = i;
    }
    x->ref_runs[x->ref_run_count] = count;
    info.files = x->ref_run_count;
    u32 generation = atomic_add_u32(&x->ref_generation, 1) + 1;
    if (generation == 0) generation = atomic_add_u32(&x->ref_generation, 1) + 1; // 0 means "not loaded"
    info.generation = generation;
    info.scan_ms = platform_ticks_to_ms(platform_ticks() - start);
    publish_references(x, q, count, &info, 1);

    if (x->ref_run_count) {
        x->ref_phase = 1;
        atomic_store_u32(&x->ref_next_run, 0);
        ref_run_workers(x, q, MIN(x->find_thread_count, x->ref_run_count), 1);
        if (interrupted(x, q)) return 0;
    }
    publish_references(x, q, count, &info, more_coming);
    return 1;
}

static b32 run_references(SearchIndex* x, Query* q) {
    u64 hash = symbols_identifier_hash(q->text, q->len);
    q->ref_key = reference_key(hash);
    q->ref_check = reference_check(hash);
    if (!x->find_thread_count || q->len == 0) {
        SearchReferenceInfo none;
        memset(&none, 0, sizeof(none));
        publish_references(x, q, 0, &none, 0);
        return 1;
    }
    u32 scanned_count = INVALID_INDEX;
    u32 scanned_version = 0;
    for (;;) {
        u32 state = atomic_load_u32(&x->state);
        u32 count = atomic_load_u32(&x->ref_count);
        u32 version = atomic_load_u32(&x->version);
        b32 final = state != SEARCH_STATE_INDEXING;
        if (final && count == scanned_count && version == scanned_version) {
            // Indexing ended without new references: the last pass stands.
            spin_lock(&x->results_lock);
            if (x->ref_result_seq == q->seq && q->seq == atomic_load_u32(&x->ref_query_seq)) {
                x->ref_searching = 0;
                ++x->ref_results_version;
            }
            spin_unlock(&x->results_lock);
            return 1;
        }
        if (count != scanned_count || version != scanned_version || final) {
            scanned_count = count;
            scanned_version = version;
            if (!ref_query_pass(x, q, !final)) return 0;
        }
        if (final) return 1;
        // While indexing, rescan (a few milliseconds) as references arrive.
        for (u32 i = 0; i < 25; ++i) {
            platform_sleep_ms(4);
            if (interrupted(x, q)) return 0;
        }
        if (yield_to_other_slot(x, q)) return 0;
    }
}

// Answers one query. Returns 0 when interrupted by a newer query, a hold or
// shutdown, 1 when the answer is final.
static b32 run_query(SearchIndex* x, Query* q) {
    x->top_count = 0;
    if (q->mode == SEARCH_REFERENCES) return run_references(x, q);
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
            if (interrupted(x, q)) return 0;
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
            if (interrupted(x, q)) return 0;
        }
        if (yield_to_other_slot(x, q)) return 0;
    }
}

static void search_thread(void* data) {
    SearchIndex* x = (SearchIndex*)data;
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
            // The slot asked to go next, else the newer of the waiting queries.
            spin_lock(&x->query_lock);
            b32 main_waiting = x->query_seq != x->main_answered;
            b32 refs_waiting = x->ref_query_seq != x->ref_answered;
            b32 refs = refs_waiting && (!main_waiting || (x->search_prefer ? x->search_prefer == 2
                                                                           : x->ref_query_seq > x->query_seq));
            x->search_prefer = 0;
            if (refs) {
                q.seq = x->ref_query_seq;
                q.other_seq = x->query_seq;
                q.len = x->ref_query_len;
                q.mode = SEARCH_REFERENCES;
                q.file = INVALID_INDEX;
                memcpy(q.text, x->ref_query_text, q.len);
            } else {
                q.seq = x->query_seq;
                q.other_seq = x->ref_query_seq;
                q.len = x->query_len;
                q.mode = x->query_mode;
                q.file = x->query_file;
                memcpy(q.text, x->query_text, q.len);
            }
            spin_unlock(&x->query_lock);
            if (!main_waiting && !refs_waiting) {
                atomic_store_u32(&x->search_busy, 0);
                break;
            }
            q.parent_len = 0;
            q.match_path = 0;
            if (q.mode == SEARCH_FIND_CURRENT || q.mode == SEARCH_FIND_ALL || q.mode == SEARCH_REFERENCES) {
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
            if (run_query(x, &q)) atomic_store_u32(refs ? &x->ref_answered : &x->main_answered, q.seq);
            atomic_store_u32(&x->search_busy, 0);
        }
    }
}
