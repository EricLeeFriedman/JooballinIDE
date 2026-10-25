// search.h - "open any file" and "go to symbol" over the loaded solution.
//
// The index is a set of flat, fixed-capacity arrays carved once from the
// search arena (struct-of-arrays, one entry per file and per symbol). It is
// filled by background threads:
//
//   1. search_index_begin copies the files of the solution tree (path, name,
//      project, tree node). File search works from this moment on.
//   2. Index thread 0 streams the on-disk cache of the previous run straight
//      into the symbol arrays, so symbols are searchable almost immediately.
//   3. All index threads then walk the file list: a file whose size and
//      last-write time still match its cached entry is kept, every other
//      source file is read and scanned (symbols.h) and its symbols appended.
//      Symbols of a file that changed are retired, never moved.
//   4. The last thread to finish rewrites the cache (only when something
//      changed) through a temporary file that atomically replaces the old one.
//
// Appends are published with a release store of the symbol count, so
// readers (the search thread) always see a consistent prefix of the arrays
// and can search partial data while the index is still being built.
//
// Searching runs on its own thread as well. search_query posts the query
// and returns immediately; the search thread scans files or symbols with a
// character-set prefilter and a fuzzy score, keeps the best results and
// republishes them whenever the index grows. Content queries are coordinated
// there but run on separate fixed-budget workers. The UI polls search_results.
#pragma once

#include "tree.h"
#include "hash.h"
#include "platform.h"
#include "symbols.h"

#define SEARCH_MAX_THREADS 16
#define SEARCH_MAX_RESULTS 256
#define SEARCH_MAX_QUERY   256
#define SEARCH_MAX_NAME    255
#define SEARCH_MAX_PREVIEW 512

enum SearchMode {
    SEARCH_FILES = 0,
    SEARCH_SYMBOLS,
    SEARCH_FIND_CURRENT,
    SEARCH_FIND_ALL,
};

enum SearchIndexState {
    SEARCH_STATE_EMPTY = 0, // no solution
    SEARCH_STATE_INDEXING,
    SEARCH_STATE_READY,
};

enum SearchFileState {
    SEARCH_FILE_PENDING = 0,
    SEARCH_FILE_CACHED,   // symbols came from the cache, not yet verified
    SEARCH_FILE_DONE,
    SEARCH_FILE_FAILED,   // unreadable, too large or out of capacity
};

struct SearchConfig {
    u32 threads;        // index workers and (separately) content workers
    u32 max_files;
    u32 max_symbols;
    u64 file_chars;     // paths and project names
    u64 name_chars;     // symbol names
    u64 worker_memory;  // per index thread: file contents + scan output
};

struct SearchResult {
    u32 item;           // file index or symbol index
    s32 score;
    u32 line;           // 1-based text-search line; zero for file/symbol results
    u32 column;         // 0-based UTF-16 column for text-search results
    char preview[SEARCH_MAX_PREVIEW]; // copied UTF-8 source-line excerpt, NUL terminated
};

struct SearchProgress {
    u32 state;          // SearchIndexState
    u32 files;          // files in the solution
    u32 source_files;   // files that are scanned for symbols
    u32 files_done;     // source files verified, reused or parsed
    u32 files_parsed;
    u32 files_reused;   // taken from the cache without reading the file
    u32 files_skipped;  // unreadable or too large
    u64 bytes_parsed;   // bytes of source read and scanned this run
    u32 symbols;        // symbols published (including retired ones)
    b32 cache_loaded;
    b32 truncated;      // a capacity was exceeded
};

struct SearchIndex;

struct SearchWorker {
    SearchIndex*   index;
    u32            id;
    u8*            memory;
    u64            memory_size;
    PlatformThread thread;
};

struct SearchFindWorker {
    SearchIndex* index;
    PlatformThread thread;
    PlatformSemaphore wake;
    u8* buffer;
    u8* path_memory;
    SearchResult* results;
    u32 count;
    u32 files_scanned; // owned by this worker; read only after the query completes
    u64 last_flush_ticks;
};

struct SearchIndex {
    SearchConfig config;
    b32          initialized;

    // Files (fixed while indexing). Paths live in file_chars.
    u32*  file_path;        // offset into file_chars
    u32*  file_path_len;
    u32*  file_name;        // offset of the file name inside its path
    u32*  file_project;     // offset of the project label in file_chars
    u32*  file_project_len;
    u32*  file_node;        // tree node
    u32*  file_name_mask;
    u32*  file_path_mask;
    u8*   file_lang;        // SourceLanguage
    u8*   file_tier;        // classified once when the solution is loaded
    u32*  find_order;       // stable file indices, grouped by content-search tier
    u32   find_tier_begin[4];
    volatile u32* file_state;
    volatile u64* file_symbols; // (first << 32) | count of the live symbols
    u64*  file_size;
    u64*  file_modified;
    char* file_chars;
    u64   file_chars_used;
    u32   file_count;
    u32   source_file_count;
    StrMap file_map;        // path -> file

    // Symbols (append only).
    u32*  symbol_name;      // offset into name_chars
    u8*   symbol_name_len;
    u8*   symbol_kind;
    u32*  symbol_file;
    u32*  symbol_line;
    u32*  symbol_parent;    // symbol index or INVALID_INDEX
    u32*  symbol_mask;
    char* name_chars;
    u64   name_chars_used;
    volatile u32 symbol_count;   // published
    volatile u32 publish_lock;

    // Indexing control and progress.
    char          cache_path[1024];
    u32           cache_path_len;
    volatile u32  state;
    volatile u32  cancel;
    volatile u32  shutdown;
    volatile u32  active;        // index threads still working
    volatile u32  busy;          // indexing or cache writing in progress
    volatile u32  next_file;
    volatile u32  files_done;
    volatile u32  files_parsed;
    volatile u64  bytes_parsed;
    volatile u32  files_reused;
    volatile u32  files_skipped;
    volatile u32  cache_loaded;
    volatile u32  dirty;         // the cache needs rewriting
    volatile u32  truncated;
    volatile u32  version;       // bumped whenever symbols are retired
    SearchWorker  workers[SEARCH_MAX_THREADS];
    PlatformSemaphore start_main;    // wakes index thread 0
    PlatformSemaphore start_others;  // wakes index threads 1..N-1

    // Search thread.
    PlatformThread    search_thread;
    PlatformSemaphore search_wake;
    volatile u32 query_lock;
    char         query_text[SEARCH_MAX_QUERY];
    u32          query_len;
    u32          query_mode;
    u32          query_file;
    volatile u32 query_seq;
    volatile u32 search_busy;
    volatile u32 search_hold;    // index_begin asks the search thread to let go
    volatile u32 results_lock;
    SearchResult results[SEARCH_MAX_RESULTS];
    u32          result_count;
    u32          result_seq;     // query the results belong to
    volatile u32 results_version;
    volatile u32 searching;      // the current query is still being refined
    // Owned by the coordinator, or by content workers under find_merge_lock
    // while the coordinator waits for them.
    SearchResult top[SEARCH_MAX_RESULTS];
    u32          top_count;
    SearchFindWorker find_workers[SEARCH_MAX_THREADS];
    u32          find_thread_count;
    void*        find_query;     // coordinator's immutable query, valid until all workers drain
    volatile u32 find_pending;
    volatile u32 find_next;
    u32          find_end;
    volatile u32 find_cutoff;    // last useful file when the result cap is full
    volatile u32 find_merge_lock;
    u64          find_publish_ticks;
    b32          find_dirty;     // protected by find_merge_lock
};

// Defaults sized for memory_default_budget's search arena.
SearchConfig search_default_config(u32 logical_processors);
u64          search_memory_required(SearchConfig config);
// Carves every array from `arena` and starts the threads. Returns 0 when the
// arena is too small or threads cannot be created (the index stays unusable).
b32  search_init(SearchIndex* index, Arena* arena, SearchConfig config);
// Stops and joins every thread (a cache write in progress is completed).
void search_shutdown(SearchIndex* index);

// Replaces the indexed solution: stops current indexing (waiting for the
// threads to go idle), copies the files of `tree` and starts indexing.
// `cache_path` may be empty (no cache). The caller must not read index
// arrays concurrently.
void search_index_begin(SearchIndex* index, Tree* tree, Solution* sol, String cache_path);
// Asks indexing to stop soon; does not wait. Progress made so far is still
// written to the cache.
void search_index_cancel(SearchIndex* index);
// Waits until the index threads are idle.
void search_index_wait(SearchIndex* index);
void search_index_clear(SearchIndex* index);
void search_progress(SearchIndex* index, SearchProgress* out);

// Posts a query; the search thread picks it up immediately.
void search_query(SearchIndex* index, SearchMode mode, String text);
// Searches UTF-8 text contents on a dedicated startup-created worker pool. Current-file
// queries target one indexed file; all-file queries scan every indexed text
// file. Results are literal, ASCII-case-insensitive matches: code first, then
// ordinary text, then solution/project metadata, in stable file/line order
// within each tier when complete. Partial results may be replaced by earlier
// matches in the same tier as workers finish; lower tiers never crowd out code.
void search_find_query(SearchIndex* index, SearchMode mode, u32 file, String text);
// Copies the newest results. Returns their count; *version changes whenever
// they change, *searching is set while they may still improve.
u32  search_results(SearchIndex* index, SearchResult* out, u32 capacity, u32* version, b32* searching);
// Blocks until the current query has been fully answered (tests and tools).
void search_wait_results(SearchIndex* index);

String search_file_path(SearchIndex* index, u32 file);
String search_file_name(SearchIndex* index, u32 file);
String search_file_project(SearchIndex* index, u32 file);
String search_symbol_name(SearchIndex* index, u32 symbol);
b32    search_symbol_alive(SearchIndex* index, u32 symbol);

// Fuzzy match score of `candidate` for a lower-case query, or -1.
s32 search_score(const char* query, u32 query_len, const char* candidate, u32 candidate_len);
u32 search_char_mask(const char* text, u32 len);
