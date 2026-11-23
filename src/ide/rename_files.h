// rename_files.h - Rename's edits to files that are not open.
//
// The UI edits open documents itself (they stay unsaved and can be undone);
// every other file that references the old name is rewritten on disk here,
// on a thread of its own, so the UI thread never waits on file I/O. The UI
// builds a job (renamer_begin, renamer_add for each file, renamer_submit)
// and polls renamer_report; `notify` runs on the renamer's thread whenever
// the report changes, so the UI can wake up.
//
// Each file is read whole, scanned for references (rename_text) and, when it
// has any, written to a temporary file next to it that then replaces it, so
// a failure never leaves half a file. A UTF-8 byte order mark is kept. A
// file that is not UTF-8 text, is larger than RENAMER_FILE_BYTES, has more
// references than RENAMER_MAX_REFERENCES or cannot be read or written is
// left as it is and counted as failed (the report names the first one). A
// file with no reference left (it changed since it was indexed) is counted
// as unchanged.
//
// There is one job at a time: renamer_begin refuses while one runs. All
// memory is carved from an arena at start-up.
#pragma once

#include "base/platform.h"
#include "code/rename.h"

#define RENAMER_MAX_FILES      16384
#define RENAMER_PATH_BYTES     MB(1)     // all paths of a job, NUL terminated
#define RENAMER_PATH_CAPACITY  4096      // one path
#define RENAMER_FILE_BYTES     MB(2)     // largest file rewritten
#define RENAMER_MAX_REFERENCES 65536     // references in one file
#define RENAMER_STAGE_BYTES    KB(64)    // the renamed text is written in pieces this size

enum RenamerFailure {
    RENAMER_FAILED_NONE = 0,
    RENAMER_FAILED_READ,       // missing or unreadable
    RENAMER_FAILED_TEXT,       // not UTF-8 text
    RENAMER_FAILED_TOO_LARGE,  // the file, or the renamed text, is too large
    RENAMER_FAILED_TOO_MANY,   // more than RENAMER_MAX_REFERENCES references
    RENAMER_FAILED_WRITE,      // the renamed text could not be written
    RENAMER_FAILED_JOB_FULL,   // the job had no room for its path
};

struct RenamerReport {
    u32  job;              // the newest job submitted (0: none yet)
    b32  running;          // it is still being written
    u32  files;            // files in it
    u32  files_done;       // files handled so far
    u32  files_renamed;    // files rewritten
    u32  references;       // references renamed in them
    u32  files_unchanged;  // files with no reference left
    u32  files_failed;
    u32  failure;          // RenamerFailure of the first failed file
    char failed_path[RENAMER_PATH_CAPACITY];  // ... and its path
    char from[RENAME_MAX_NAME + 1];
    char to[RENAME_MAX_NAME + 1];
};

struct Renamer {
    PlatformThread    thread;
    PlatformSemaphore wake;
    volatile u32      quit;
    volatile u32      lock;
    volatile u32      running;   // a submitted job is the thread's until it ends
    b32               started;
    void            (*notify)(void* user);
    void*             user;
    // The job: the UI's while it is built, the thread's while it runs.
    char* paths;
    u32*  path_starts;
    u32   path_count;
    u32   paths_used;
    b32   building;
    u32   overflow;              // paths that did not fit the job
    char  from[RENAME_MAX_NAME + 1];
    char  to[RENAME_MAX_NAME + 1];
    u32   job;
    // Under `lock`.
    RenamerReport report;
    // The thread's.
    char* text;                  // RENAMER_FILE_BYTES
    char* stage;                 // RENAMER_STAGE_BYTES, the renamed text on its way out
    u32*  offsets;               // RENAMER_MAX_REFERENCES
    u8    scratch_block[KB(64)];
    Arena scratch;
};

u64  renamer_memory_required(void);
// Carves the buffers from `arena` and starts the thread (at start-up).
b32  renamer_init(Renamer* r, Arena* arena, void (*notify)(void* user), void* user);
void renamer_shutdown(Renamer* r);
// Starts building a job that renames `from` to `to`. Returns 0 while a job
// is running, when not started, or when a name is not usable.
b32  renamer_begin(Renamer* r, String from, String to);
// Adds a file to the job being built. Returns 0 (the job is still submitted
// without it, and the report counts it as failed) when it does not fit.
b32  renamer_add(Renamer* r, String path);
// Hands the job to the thread; a job without files ends at once.
void renamer_submit(Renamer* r);
// Copies the report.
void renamer_report(Renamer* r, RenamerReport* out);
// Renames the references in one file now, on the calling thread (the
// renamer's job, and tests). Returns RENAMER_FAILED_NONE or the failure;
// *renamed is 0 when the file had no reference.
u32  renamer_rename_file(Renamer* r, String path, String from, String to, u32* references, b32* renamed);
