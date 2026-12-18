// search.h - "open any file" and "go to symbol" over the loaded solution.
//
// The index is a set of flat, fixed-capacity arrays carved once from the
// search arena (struct-of-arrays, one entry per file and per symbol). It is
// filled by background threads:
//
//   1. search_index_begin copies the files of the solution tree (path, name,
//      project, tree node). File search works from this moment on.
//   2. Index thread 0 streams the on-disk cache of the previous run straight
//      into the symbol arrays, so symbols are searchable almost immediately
//      (search_index_rebuild deletes the cache here instead). Meanwhile the
//      other index threads read each source file's size and last-write time.
//   3. All index threads then walk the file list: a file whose size and
//      last-write time still match its cached entry is kept, every other
//      source file is read and scanned (symbols.h) and its symbols appended.
//      Symbols of a file that changed are retired, never moved.
//   4. The last thread to finish rewrites the cache (only when something
//      changed: a file got scanned or its cached entry went stale; a file
//      that still cannot be read changes nothing) through a temporary file
//      that atomically replaces the old one.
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
//
// Reference queries have a slot of their own, so their results stay while
// other searches come and go (a results panel next to the search box). The
// search thread answers one query at a time: a query posted to the other
// slot interrupts the running one, which is answered again afterwards, and
// queries that only wait for the index to grow take turns.
//
// Find All References uses a second, wider index built in the same pass:
// every identifier occurrence of every source file (symbols.h) is appended to
// three parallel arrays (a 16-bit key, a 32-bit check, a packed line/column),
// one contiguous live range per file, and cached with the symbols. A query
// hashes the name once and streams over the key column of each file's range
// (SIMD compares, no pointer chasing), split into contiguous file groups
// across the content workers, so results come out already in solution order.
// Source line previews are then filled in the background.
//
// Live updates keep the index current between loads. The UI posts the text
// of an open document as it is edited (search_live_text) and files that
// changed on disk (search_live_disk); a live thread of the index scans each
// one again and publishes it like an index thread would, retiring its old
// symbols and references, so symbols, Find All References, colors and
// completion follow edits within moments. A newer text of a file replaces
// one not yet scanned. While a document's text is live its file on disk is
// left alone, until search_live_close hands the file back to the disk.
// Posts made while indexing runs wait for it to end; replacing the index
// (search_index_begin) drops them and bumps live_generation, so the poster
// knows to post its open documents again. Retired data is never moved:
// when live updates have used up the room an update needs, the live thread
// starts the index over from its cache (only changed files are read again),
// which also bumps live_generation.
//
// External Dependencies. The system headers (system_headers.h: the MSVC
// toolset's and the Windows SDK's) that the solution's C and C++ files
// include, and the headers those include, are indexed too, as Visual
// Studio's IntelliSense reads them: after a file is scanned its #include
// lines are looked up in the header table and each header not yet indexed
// is marked wanted (a system header's own #include lines count once it is
// wanted itself), so `#include <Windows.h>` brings WNDCLASS,
// CreateWindowExW and the rest to completion. Indexing runs in rounds: the
// threads index every file in the list, then the last one appends the
// wanted headers that have no file yet, in header table order, and the
// next round indexes those; a run ends with a round that wants nothing new.
// The order files are appended in never depends on which thread scanned
// what (the live thread does the same, alone, for an edit). Each file keeps
// the #include lines that name system headers (stored with its cache
// record), so an unchanged file still wants its headers, looked up again
// in the table of this run (a new SDK). External files have symbols but no
// references, no tree node and no project, and file and text searches
// leave them out. They are cached like the solution's files, so a load that
// finds the cache unchanged reads none of them; one nothing wants any more
// is left out of the next cache. The table is listed once, at the first
// index run (again on a rebuild).
#pragma once

#include "solution/tree.h"
#include "base/hash.h"
#include "base/platform.h"
#include "code/symbols.h"
#include "code/system_headers.h"

#define SEARCH_MAX_THREADS 32
#define SEARCH_MAX_RESULTS 256
#define SEARCH_MAX_QUERY   256
#define SEARCH_MAX_NAME    255
#define SEARCH_MAX_PREVIEW 512
#define SEARCH_MAX_REFERENCES 32768  // reference results kept per query
#define SEARCH_REFERENCE_PREVIEW 160 // bytes per reference preview, NUL terminated
#define SEARCH_LIVE_TEXTS      8        // open documents' texts waiting to be scanned
#define SEARCH_LIVE_TEXT_BYTES MB(1)    // largest text followed while it is edited; larger documents reach the index when saved
#define SEARCH_LIVE_QUEUE      4096     // files on disk waiting to be scanned again

enum SearchMode {
    SEARCH_FILES = 0,
    SEARCH_SYMBOLS,
    SEARCH_FIND_CURRENT,
    SEARCH_FIND_ALL,
    SEARCH_REFERENCES,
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

// What is known about a source file on disk before it is indexed.
enum SearchFileStat {
    SEARCH_STAT_UNKNOWN = 0,
    SEARCH_STAT_READ,      // stat_size and stat_modified hold its size and time
    SEARCH_STAT_MISSING,   // it could not be found
};

struct SearchConfig {
    u32 threads;        // index workers and (separately) content workers
    u32 max_files;
    u32 max_symbols;
    u32 max_references; // identifier occurrences (Find All References)
    u64 file_chars;     // paths and project names
    u64 name_chars;     // symbol names
    u64 worker_memory;  // per index thread: file contents + scan output
};

struct SearchResult {
    u32 item;           // file index or symbol index
    s32 score;
    u32 line;           // 1-based text-search line; zero for file/symbol results
    u32 column;         // 0-based UTF-16 column for text-search results
    u32 tie;            // orders equal scores: the file index for symbols (solution
                        // order, independent of which index thread finished first)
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
    u32 references;     // identifier occurrences published (including retired ones)
    b32 cache_loaded;
    b32 truncated;      // a capacity was exceeded
    u32 files_without_references; // source files whose references did not fit
    u32 live_updates;   // files scanned again by live updates since the index started
    u32 live_pending;   // live updates waiting
    u32 external_files; // system headers the solution includes (External Dependencies)
    u32 system_headers; // files in the include directories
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
    u64* ref_hits;     // SEARCH_MAX_REFERENCES reference keys of this worker's file group
    u32 ref_hit_count;
    u32 ref_hit_total; // matches, including those past the capacity
};

// Summary of the newest reference results (search_reference_results).
struct SearchReferenceInfo {
    u32 total;          // occurrences found; more than the results when capped
    u32 files;          // files with at least one kept result
    u32 generation;     // identifies the result set for search_reference_preview
    f64 scan_ms;        // time of the last full scan of the index
};

// An open document's text waiting for the live thread.
struct SearchLiveText {
    u32   state;    // SEARCH_LIVE_FREE / _WRITING / _READY / _BUSY (under live_lock)
    u32   file;
    u32   seq;      // newer posts have higher numbers
    u32   length;
    char* text;     // SEARCH_LIVE_TEXT_BYTES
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
    u8*   file_incomplete;  // its symbols or references did not fit (not cached)
    u32*  file_header;      // the file's system header (External Dependencies), or INVALID_INDEX
    u32*  find_order;       // stable file indices, grouped by content-search tier
    u32   find_tier_begin[4];
    volatile u32* file_state;
    volatile u64* file_symbols; // (first << 32) | count of the live symbols
    u64*  file_size;
    u64*  file_modified;
    // Each source file's size and time on disk, read by index threads 1..N-1
    // while thread 0 loads the cache (they have nothing else to do then), so
    // checking a cached file is a compare. file_stat: SEARCH_STAT_*.
    u64*  stat_size;
    u64*  stat_modified;
    volatile u32* file_stat;
    char* file_chars;
    u64   file_chars_used;
    u32   file_count;
    u32   source_file_count;
    StrMap file_map;        // path -> file
    // Files by name without extension, ignoring case (Toggle Header/Source):
    // open addressing over stem_heads, the first file of each name, the
    // others chained through stem_next. Index thread 0 fills it at the start
    // of each run, then sets stems_ready (cleared when the files change).
    u32*  stem_heads;       // stem_mask + 1 slots, INVALID_INDEX when empty
    u32*  stem_next;        // per file
    u32   stem_mask;
    volatile u32 stems_ready;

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

    // Declared names, for the editor's colors and completion: open
    // addressing over symbol indices with a slot per symbol the index can
    // hold, so every name fits. A name maps to its strongest declaration (a
    // type, then a function, macro, enumerator, namespace, variable or
    // property); other kinds are not entered. Index threads enter names as
    // they publish symbols (under publish_lock); lookups are lock-free.
    volatile u32* name_slots;    // symbol index or INVALID_INDEX
    u32           name_mask;     // slot count - 1 (a power of two)
    volatile u32  names_version; // bumped whenever a name is entered or retired

    // References (append only, like symbols). Kept as separate columns so a
    // query only streams the keys.
    u16*  ref_key;          // reference_key(hash): the only column a query streams
    u32*  ref_check;        // reference_check(hash): read on key matches only
    u32*  ref_pos;          // reference_pos(line, column)
    volatile u64* file_refs;     // (first << 32) | count of the live references
    volatile u32 ref_count;      // published

    // External Dependencies: the header table, each header's file
    // (INVALID_INDEX until it is appended, SEARCH_HEADER_DROPPED when it did
    // not fit) and which headers the files include (a bit per header, set
    // by any thread). Files are appended under ext_lock, by one thread at a
    // time between rounds, and published with a release store of
    // file_count.
    SystemHeaders headers;
    volatile u32* header_file;
    volatile u32* header_wanted;   // SYSTEM_HEADER_MAX bits
    volatile u32  ext_lock;
    volatile u32  external_files;
    // The #include lines of each file that name system headers (append
    // only, like symbols; under publish_lock): file_includes is
    // (first << 32) | count into the include_* columns.
    volatile u64* file_includes;
    u32*  include_name;            // offset into include_chars
    u8*   include_len;
    u8*   include_quoted;
    char* include_chars;
    u32   include_count;
    u32   include_chars_used;
    // Rounds: the threads still in the round, whether another follows, and
    // a count of rounds ended (the others wait for it to change).
    volatile u32  round_active;
    volatile u32  round_more;
    volatile u32  round_seq;
    u32           external_label;  // "External Dependencies" in file_chars
    u32           external_label_len;
    volatile u32  headers_ready;   // the table was listed (by index thread 1 while thread 0 loads the cache)
    b32           headers_explicit;// search_set_include_dirs chose the directories
    u32           include_dir_count;
    String        include_dirs[SYSTEM_HEADER_MAX_DIRS];
    char          include_dir_chars[SYSTEM_HEADER_DIR_CHARS];

    // Indexing control and progress.
    char          cache_path[1024];
    u32           cache_path_len;
    b32           discard_cache; // this run deletes the cache instead of loading it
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
    volatile u32  files_without_references;
    volatile u32  version;       // bumped whenever symbols are retired
    SearchWorker  workers[SEARCH_MAX_THREADS];
    PlatformSemaphore start_main;    // wakes index thread 0
    PlatformSemaphore start_others;  // wakes index threads 1..N-1
    PlatformSemaphore cache_ready;   // thread 0 loaded the cache: threads 1..N-1 index
    volatile u32  next_stat;
    volatile u32  cache_done;

    // Live updates (search_live_*). The ring of files and the text slots are
    // under live_lock; posters are readers (search_read_begin), so replacing
    // the index waits for them. The live thread scans only while the index
    // is ready and not held.
    PlatformThread    live_thread;
    PlatformSemaphore live_wake;
    volatile u32  live_lock;
    u32*          live_queue;     // SEARCH_LIVE_QUEUE file indices (a ring)
    u32           live_head;      // next to take
    u32           live_count;     // queued
    u8*           live_queued;    // per file: in the ring
    u8*           live_force;     // per file: read it again even if its size and time did not change
    u8*           file_live_text; // per file: its symbols come from an open document's text
    b32           live_overflow;  // the ring ran over: every file is checked against the disk
    u32           live_overflow_next;
    SearchLiveText live_texts[SEARCH_LIVE_TEXTS];
    u32           live_seq;
    volatile u32  live_hold;      // index_begin keeps the live thread out
    volatile u32  live_busy;      // the live thread is scanning or publishing
    volatile u32  live_generation;// bumped when posted texts were dropped (the index started over)
    volatile u32  files_generation;// bumped when the file list was replaced or cleared
    volatile u32  live_updates;
    volatile u32  live_restarts;  // times live updates started the index over
    u32           live_spent_symbols;  // retired by live updates since the index started
    u32           live_spent_references;
    u64           live_spent_chars;
    u8*           live_memory;    // the live thread's scan memory (like an index worker's)
    volatile u32  control_lock;   // index_begin, clear and the live thread's restart take turns

    // Search thread.
    PlatformThread    search_thread;
    PlatformSemaphore search_wake;
    volatile u32 query_lock;
    char         query_text[SEARCH_MAX_QUERY];
    u32          query_len;
    u32          query_mode;
    u32          query_file;
    volatile u32 query_seq;      // the posted file, symbol or text query
    volatile u32 main_answered;  // the last of those answered in full
    volatile u32 seq_counter;    // both slots take their query numbers from it
    char         ref_query_text[SEARCH_MAX_QUERY];
    u32          ref_query_len;
    volatile u32 ref_query_seq;  // the posted reference query
    volatile u32 ref_answered;
    u32          search_prefer;  // 1 / 2: answer the main / reference slot next (query_lock)
    volatile u32 search_busy;
    volatile u32 search_hold;    // index_begin asks the search thread to let go
    volatile u32 reader_hold;    // ... and outside readers (search_read_begin)
    volatile u32 readers;        // outside readers between search_read_begin and _end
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

    // Reference queries. Results are (file << 32) | reference_pos keys, in
    // file then source order; written by the coordinator, copied by readers
    // under results_lock, versioned and flagged separately from the others. Previews are written by content workers and guarded
    // per result by ref_preview_ready (the generation that wrote it, 0 while
    // being written).
    u64*  ref_results;
    u32   ref_result_count;      // published under results_lock
    u32   ref_result_seq;        // query the reference results belong to
    SearchReferenceInfo ref_info;  // published under results_lock
    u32   ref_searching;         // published under results_lock
    volatile u32 ref_results_version;
    char* ref_previews;          // SEARCH_REFERENCE_PREVIEW bytes per result
    volatile u32* ref_preview_ready;
    volatile u32  ref_generation;
    u32*  ref_runs;              // first result of each file, plus an end marker
    u32   ref_run_count;
    volatile u32 ref_next_run;
    u32   ref_phase;             // 0 = scan, 1 = previews (set before workers wake)
    u32   ref_group_begin[SEARCH_MAX_THREADS + 1];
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
// Like search_index_begin, but deletes the cache file first and scans every
// source file again (File > Rebuild Symbol Index); the cache is rewritten.
void search_index_rebuild(SearchIndex* index, Tree* tree, Solution* sol, String cache_path);
// Asks indexing to stop soon; does not wait. Progress made so far is still
// written to the cache.
void search_index_cancel(SearchIndex* index);
// Waits until the index threads are idle.
void search_index_wait(SearchIndex* index);
void search_index_clear(SearchIndex* index);

#define SEARCH_HEADER_DROPPED (INVALID_INDEX - 1)

// Chooses the include directories whose headers the solution's #include
// lines bring in (External Dependencies) instead of finding them
// (system_headers_default_dirs); no directories turns them off. Takes
// effect at the next search_index_begin, which lists them again. Not while
// indexing runs.
void search_set_include_dirs(SearchIndex* index, const String* dirs, u32 count);
// Whether file `f` is a system header the solution includes, not one of its files.
inline b32 search_file_external(const SearchIndex* index, u32 f) {
    return f < index->file_count && index->file_header[f] != INVALID_INDEX;
}
void search_progress(SearchIndex* index, SearchProgress* out);

// Live updates (see the top of this file). Each returns 0 when nothing was
// posted: no such source file in the index, the index is being replaced,
// the text is too large, or (search_live_text) every text slot is taken,
// in which case the poster tries again later. Never blocks on the scan.
// The text of an open document of `path` (copied).
b32  search_live_text(SearchIndex* index, String path, String text);
// `path` changed on disk: it is read again when its size or time changed.
b32  search_live_disk(SearchIndex* index, String path);
// The document of `path` was closed: the file's symbols come from the disk again.
b32  search_live_close(SearchIndex* index, String path);
// Something changed that was not reported file by file (the change
// notifications overflowed): every source file is checked against the disk.
void search_live_check_all(SearchIndex* index);
// Bumped whenever posted texts were dropped: post the open documents again.
inline u32 search_live_generation(SearchIndex* index) { return index->live_generation; }
// Bumped whenever the index's file list was replaced or cleared (not when
// live updates start the index over with the same files).
inline u32 search_files_generation(SearchIndex* index) { return index->files_generation; }
// Blocks until the live updates posted so far are scanned (tests and tools).
void search_live_wait(SearchIndex* index);

// Posts a query; the search thread picks it up immediately.
void search_query(SearchIndex* index, SearchMode mode, String text);
// Searches UTF-8 text contents on a dedicated startup-created worker pool. Current-file
// queries target one indexed file; all-file queries scan every indexed text
// file. Results are literal, ASCII-case-insensitive matches: code first, then
// ordinary text, then solution/project metadata, in stable file/line order
// within each tier when complete. Partial results may be replaced by earlier
// matches in the same tier as workers finish; lower tiers never crowd out code.
void search_find_query(SearchIndex* index, SearchMode mode, u32 file, String text);
// Finds every occurrence of the identifier `name` (exact and case sensitive;
// "@name" equals "name") in the indexed source files. Answered on the search
// thread; results improve while indexing runs. Read them with
// search_reference_results. Other queries neither replace nor hide them.
void search_references_query(SearchIndex* index, String name);
// Copies the newest results of the last reference query: keys
// (file << 32) | reference_pos, in solution file order then source order.
// Returns their count; *version changes whenever they change and *searching
// is set while they may still improve.
u32  search_reference_results(SearchIndex* index, u64* out, u32 capacity, u32* version, b32* searching,
                              SearchReferenceInfo* info);
// Copies the source line excerpt of reference result `result` of the result
// set `generation`. Returns 0 while it is not loaded (or the set is gone).
b32  search_reference_preview(SearchIndex* index, u32 generation, u32 result, char* out, u32 capacity);
inline u32 search_reference_file(u64 key) { return (u32)(key >> 32); }
inline u32 search_reference_line(u64 key) { return reference_line((u32)key); }
inline u32 search_reference_column(u64 key) { return reference_column((u32)key); }

// Copies the newest results. Returns their count; *version changes whenever
// they change, *searching is set while they may still improve.
u32  search_results(SearchIndex* index, SearchResult* out, u32 capacity, u32* version, b32* searching);
// Blocks until the current queries of both slots have been fully answered
// (tests and tools).
void search_wait_results(SearchIndex* index);

String search_file_path(SearchIndex* index, u32 file);
String search_file_name(SearchIndex* index, u32 file);
String search_file_project(SearchIndex* index, u32 file);
String search_symbol_name(SearchIndex* index, u32 symbol);
b32    search_symbol_alive(SearchIndex* index, u32 symbol);
// The live symbol that declares `name` most strongly (a type, then a
// function, macro, enumerator, namespace, variable or property), or
// INVALID_INDEX. Lock-free: safe to call while indexing; names appear as
// their files are published.
u32    search_declared_name(SearchIndex* index, const char* name, u32 len);
// The index file of a path of the indexed solution, or INVALID_INDEX.
u32    search_file_index(SearchIndex* index, String path);
// Threads other than the index's own (completion) read the arrays between
// these. search_read_begin returns 0 while the index is being replaced or
// cleared (the arrays are rewritten then); readers keep each read short,
// because replacing the index waits for them to leave. SearchIndex::version
// changes when a replacement retired what they read before.
b32    search_read_begin(SearchIndex* index);
void   search_read_end(SearchIndex* index);

// Toggle Header/Source: the file that pairs with the C/C++ file at `path`
// (tree_counterpart_kind), a source file's header or a header's source file
// of the same name, ignoring case. The one in `path`'s folder wins, then the
// one whose folder shares the most of it and is the fewest folders away
// (Public/Foo.h and Private/Foo.cpp), then the more usual extension, then
// solution order. Only the files of that name are looked at, whatever the
// solution's size. INVALID_INDEX when none, or until the indexing run has
// entered the file names (moments after search_index_begin). Lock-free, but
// not while search_index_begin replaces the files.
u32    search_find_counterpart(SearchIndex* index, String path);

// Fuzzy match score of `candidate` for a lower-case query, or -1.
s32 search_score(const char* query, u32 query_len, const char* candidate, u32 candidate_len);
u32 search_char_mask(const char* text, u32 len);
