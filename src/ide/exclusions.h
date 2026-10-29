// exclusions.h - the folders to suggest for an antivirus exclusion.
//
// Real-time antivirus scanning (Microsoft Defender on Windows) scans every
// file when a process opens it, which can dominate a first-time index of a
// large solution. The IDE offers to exclude the folders that hold the
// solution's source files: the solution's own directory and, for files
// outside it, the deepest folder they share on each volume (an engine
// installed elsewhere, for example). Folders are only merged into a shared
// parent at least two levels below the volume root, so scattered files give
// several narrow folders rather than one broad one.
//
// A folder that is, or contains, a protected folder (the user profile,
// Windows, Program Files, Downloads, ...) is never suggested, nor is a
// volume root. Paths compare ASCII case-insensitively and '/' equals '\\'.
// Roots are slices of the strings passed in, which must outlive them.
#pragma once

#include "base/base.h"

#define EXCLUSION_MAX_ROOTS 8

struct ExclusionRoots {
    String        roots[EXCLUSION_MAX_ROOTS];
    u32           count;
    const String* protected_dirs;
    u32           protected_count;
};

void exclusion_roots_begin(ExclusionRoots* r, String solution_dir, const String* protected_dirs, u32 protected_count);
void exclusion_roots_add_file(ExclusionRoots* r, String file_path);
// Drops protected roots and roots inside other roots, keeping the order (the
// solution directory first).
void exclusion_roots_finish(ExclusionRoots* r);

// Whether `path` is `dir` or inside it.
b32 exclusion_path_contains(String dir, String path);

// What a finished index run measured (platform_cpu_usage differences).
struct ExclusionEvidence {
    u32 files_parsed;        // source files read this run
    u64 process_ms;          // CPU time of the IDE meanwhile
    u64 antimalware_ms;      // CPU time of the antivirus service meanwhile
    b32 antimalware_running;
};

#define EXCLUSION_MIN_FILES        2000u
#define EXCLUSION_MIN_SCANNER_MS   3000u

// Whether to offer the exclusion unprompted: a large run during which the
// scanner spent seconds of CPU and at least half as much as the IDE did.
b32 exclusion_worth_offering(const ExclusionEvidence* e);
