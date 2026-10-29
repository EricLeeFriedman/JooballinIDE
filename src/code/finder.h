// finder.h - Open Any File, Go To Symbol, Find in Files and Find All
// References over the search index, independent of how they are shown.
//
// A Finder posts the query of its mode to the search thread and copies the
// newest results whenever they change (finder_poll), keeping the selected
// result selected while results stream in. It describes results as text
// cells (three columns per mode) and resolves a result to the place it
// stands for: a tree node, a line and the matched text on it. Result
// buffers are carved from an arena once.
#pragma once

#include "code/search.h"

#define FINDER_COLUMNS 3

// Where a result leads.
struct FinderTarget {
    u32 node;        // tree node of the file
    u32 line;        // 1-based, or 0 for the file itself
    u32 column;      // 0-based UTF-16 column of the match
    u32 length;      // UTF-16 length of the match (0: select nothing)
};

struct Finder {
    u32           mode;         // SearchMode (not SEARCH_FIND_CURRENT)
    char          query[SEARCH_MAX_QUERY + 1];   // posted text (reference and text modes)
    SearchResult* results;      // SEARCH_MAX_RESULTS
    u64*          refs;         // SEARCH_MAX_REFERENCES
    u32           count;
    u32           version;
    b32           searching;
    b32           fresh;        // select the first result when results arrive
    u32           selected;     // INVALID_INDEX for none
    SearchReferenceInfo ref_info;
};

b32  finder_init(Finder* finder, Arena* arena);
// Clears the results (for example when the solution changes).
void finder_reset(Finder* finder);
// Posts `text` as the query of `mode`. With `loaded` 0 (no solution) text and
// reference queries are posted empty.
void finder_query(Finder* finder, SearchIndex* index, u32 mode, String text, b32 loaded);
// Copies the newest results; returns 1 when they changed. The selected
// result stays selected when it is still there; the first result is
// selected after a new query.
b32  finder_poll(Finder* finder, SearchIndex* index);
// The status line: how many results, how far indexing is.
u32  finder_status(Finder* finder, SearchIndex* index, b32 loaded, b32 loading, char* out, u32 capacity);
// Column headers and the text of one cell (UTF-8, in `buffer` or in the index).
String finder_column_title(u32 mode, u32 column);
String finder_cell(Finder* finder, SearchIndex* index, u32 row, u32 column, char* buffer, u32 capacity);
// The place result `row` stands for; 0 when it is gone.
b32  finder_target(Finder* finder, SearchIndex* index, u32 row, FinderTarget* out);
// The UI's title and prompt for a mode.
const char* finder_title(u32 mode);
const char* finder_placeholder(u32 mode);
