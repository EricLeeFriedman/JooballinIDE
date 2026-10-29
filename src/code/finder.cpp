// finder.cpp - search queries, result polling and result text.
#include "code/finder.h"

#include <stdio.h>

b32 finder_init(Finder* finder, Arena* arena) {
    memset(finder, 0, sizeof(*finder));
    finder->results = ARENA_PUSH_ARRAY(arena, SearchResult, SEARCH_MAX_RESULTS);
    finder->refs = ARENA_PUSH_ARRAY(arena, u64, SEARCH_MAX_REFERENCES);
    if (!finder->results || !finder->refs) return 0;
    finder->selected = INVALID_INDEX;
    finder->fresh = 1;
    return 1;
}

void finder_reset(Finder* finder) {
    finder->count = 0;
    finder->selected = INVALID_INDEX;
    finder->fresh = 1;
    finder->searching = 0;
    memset(&finder->ref_info, 0, sizeof(finder->ref_info));
}

static b32 finder_text_mode(u32 mode) {
    return mode == SEARCH_FIND_CURRENT || mode == SEARCH_FIND_ALL;
}

void finder_query(Finder* finder, SearchIndex* index, u32 mode, String text, b32 loaded) {
    finder->mode = mode;
    finder->fresh = 1;
    if (!index->initialized) {
        finder_reset(finder);
        return;
    }
    if (mode == SEARCH_REFERENCES) {
        String name = loaded ? str_trim(text) : str_make("", 0);
        u32 copy = MIN(name.len, (u32)SEARCH_MAX_QUERY);
        if (copy) memcpy(finder->query, name.data, copy);
        finder->query[copy] = 0;
        finder_reset(finder);
        finder->searching = copy != 0;
        search_references_query(index, str_make(finder->query, copy));
    } else if (finder_text_mode(mode)) {
        if (!loaded) text = str_make("", 0);
        u32 copy = MIN(text.len, (u32)SEARCH_MAX_QUERY);
        while (copy && copy < text.len && ((u8)text.data[copy] & 0xC0) == 0x80) --copy;
        if (copy) memcpy(finder->query, text.data, copy);
        finder->query[copy] = 0;
        finder_reset(finder);
        finder->searching = copy != 0;
        search_find_query(index, (SearchMode)mode, INVALID_INDEX, str_make(finder->query, copy));
    } else {
        u32 copy = MIN(text.len, (u32)SEARCH_MAX_QUERY);
        if (copy) memcpy(finder->query, text.data, copy);
        finder->query[copy] = 0;
        search_query(index, (SearchMode)mode, text);
    }
}

b32 finder_poll(Finder* finder, SearchIndex* index) {
    if (!index->initialized) return 0;
    if (atomic_load_u32(&index->results_version) == finder->version && !finder->searching) return 0;
    b32 references = finder->mode == SEARCH_REFERENCES;
    // Remember what is selected to find it again among the new results.
    u32 item = INVALID_INDEX, line = 0, column = 0;
    u64 key = ~(u64)0;
    if (finder->selected < finder->count) {
        if (references) {
            key = finder->refs[finder->selected];
        } else {
            item = finder->results[finder->selected].item;
            line = finder->results[finder->selected].line;
            column = finder->results[finder->selected].column;
        }
    }
    u32 version = 0;
    b32 searching = 0;
    u32 count = references ? search_reference_results(index, finder->refs, SEARCH_MAX_REFERENCES, &version,
                                                      &searching, &finder->ref_info)
                           : search_results(index, finder->results, SEARCH_MAX_RESULTS, &version, &searching);
    b32 changed = searching != finder->searching;
    finder->searching = searching;
    if (version == finder->version) return changed;
    finder->version = version;
    finder->count = count;
    if (finder->fresh) {
        finder->selected = count ? 0 : INVALID_INDEX;
        if (count) finder->fresh = 0;
        return 1;
    }
    finder->selected = INVALID_INDEX;
    for (u32 i = 0; i < count; ++i) {
        b32 same = references ? finder->refs[i] == key
                              : finder->results[i].item == item && finder->results[i].line == line &&
                                    finder->results[i].column == column;
        if (same) {
            finder->selected = i;
            break;
        }
    }
    return 1;
}

u32 finder_status(Finder* finder, SearchIndex* index, b32 loaded, b32 loading, char* out, u32 capacity) {
    if (capacity == 0) return 0;
    int n = 0;
    if (!loaded) {
        n = snprintf(out, capacity, "%s", loading ? "Loading solution..." : "No solution is open.");
    } else {
        SearchProgress progress;
        search_progress(index, &progress);
        const char* so_far = finder->searching ? " so far" : "";
        const char* truncated = progress.truncated ? " | TRUNCATED: index capacity exhausted" : "";
        char indexing[96];
        indexing[0] = 0;
        if (progress.state == SEARCH_STATE_INDEXING) {
            snprintf(indexing, sizeof(indexing), " | indexing %u of %u source files", progress.files_done,
                     progress.source_files);
        }
        if (finder->mode == SEARCH_REFERENCES) {
            const SearchReferenceInfo* info = &finder->ref_info;
            char missing[96];
            if (progress.files_without_references) {
                // Say plainly that results can be missing, and where.
                snprintf(missing, sizeof(missing), " | INCOMPLETE: %u source file%s did not fit the index",
                         progress.files_without_references, progress.files_without_references == 1 ? "" : "s");
                truncated = missing;
            }
            if (!finder->query[0]) {
                n = snprintf(out, capacity, "Type an identifier%s", indexing);
            } else if (info->total > finder->count) {
                n = snprintf(out, capacity, "%u references in %u+ files%s (first %u shown) | scan %.2f ms%s%s",
                             info->total, info->files, so_far, finder->count, info->scan_ms, indexing, truncated);
            } else {
                n = snprintf(out, capacity, "%u reference%s in %u file%s%s | scan %.2f ms | %u identifiers indexed%s%s",
                             finder->count, finder->count == 1 ? "" : "s", info->files, info->files == 1 ? "" : "s",
                             so_far, info->scan_ms, progress.references, indexing, truncated);
            }
        } else {
            char matches[64];
            if (finder->count == SEARCH_MAX_RESULTS && finder_text_mode(finder->mode)) {
                snprintf(matches, sizeof(matches), "at least %u matches", finder->count);
            } else if (finder->count == SEARCH_MAX_RESULTS) {
                snprintf(matches, sizeof(matches), "best %u matches", finder->count);
            } else {
                snprintf(matches, sizeof(matches), "%u match%s", finder->count, finder->count == 1 ? "" : "es");
            }
            if (finder_text_mode(finder->mode)) {
                n = snprintf(out, capacity, "%s%s | all files | %u files indexed%s", matches, so_far, progress.files,
                             indexing);
            } else if (progress.state == SEARCH_STATE_INDEXING) {
                n = snprintf(out, capacity, "%s%s%s | %u files, %u symbols", matches, so_far, indexing,
                             progress.files, progress.symbols);
            } else {
                n = snprintf(out, capacity, "%s%s | %u files, %u symbols indexed%s", matches, so_far, progress.files,
                             progress.symbols, truncated);
            }
        }
    }
    if (n < 0) n = 0;
    if ((u32)n >= capacity) n = (int)capacity - 1;
    return (u32)n;
}

String finder_column_title(u32 mode, u32 column) {
    b32 located = mode == SEARCH_FIND_ALL || mode == SEARCH_REFERENCES;
    if (column == 0) return mode == SEARCH_SYMBOLS ? STR("Symbol") : STR("File");
    if (column == 1) return located ? STR("Location") : mode == SEARCH_FILES ? STR("Project") : STR("Kind");
    return located ? STR("Source") : mode == SEARCH_FILES ? STR("Folder") : STR("Location");
}

static String finder_print(char* buffer, u32 capacity, int n) {
    if (n < 0) n = 0;
    if ((u32)n >= capacity) n = capacity ? (int)capacity - 1 : 0;
    return str_make(buffer, (u32)n);
}

// The kind of the symbol named `name` that `file` declares on `line`
// ("A::B" declares "B"), or null when the reference there is a use.
static const char* finder_declaration_kind(SearchIndex* x, u32 file, u32 line, String want) {
    u64 range = atomic_load_u64(&x->file_symbols[file]);
    u32 first = (u32)(range >> 32);
    u32 count = (u32)range;
    for (u32 s = first; s < first + count; ++s) {
        if (x->symbol_line[s] != line) continue;
        String name = search_symbol_name(x, s);
        if (name.len < want.len || memcmp(name.data + name.len - want.len, want.data, want.len) != 0) continue;
        char before = name.len > want.len ? name.data[name.len - want.len - 1] : ':';
        if (before == ':' || before == '.') return symbol_kind_name(x->symbol_kind[s]);
    }
    return 0;
}

String finder_cell(Finder* finder, SearchIndex* x, u32 row, u32 column, char* buffer, u32 capacity) {
    String none = str_make("", 0);
    if (row >= finder->count || capacity == 0) return none;
    if (finder->mode == SEARCH_REFERENCES) {
        u64 key = finder->refs[row];
        u32 file = search_reference_file(key);
        if (file >= x->file_count) return none;
        if (column == 0) {
            String name = search_file_name(x, file);
            const char* kind = finder_declaration_kind(x, file, search_reference_line(key), str_cstr(finder->query));
            return finder_print(buffer, capacity, snprintf(buffer, capacity, "%.*s%s%s", (int)name.len, name.data,
                                                           kind ? "  -  " : "", kind ? kind : ""));
        }
        if (column == 1) {
            String path = search_file_path(x, file);
            return finder_print(buffer, capacity, snprintf(buffer, capacity, "%.*s:%u:%u", (int)path.len, path.data,
                                                           search_reference_line(key), search_reference_column(key) + 1));
        }
        if (!search_reference_preview(x, finder->ref_info.generation, row, buffer, capacity)) return none;
        return str_trim(str_cstr(buffer));
    }
    SearchResult* result = &finder->results[row];
    u32 item = result->item;
    if (finder->mode == SEARCH_FILES) {
        if (item >= x->file_count) return none;
        if (column == 0) return search_file_name(x, item);
        if (column == 1) return search_file_project(x, item);
        return path_directory(search_file_path(x, item));
    }
    if (finder_text_mode(finder->mode)) {
        if (item >= x->file_count) return none;
        if (column == 0) return search_file_name(x, item);
        if (column == 1) {
            String path = search_file_path(x, item);
            return finder_print(buffer, capacity, snprintf(buffer, capacity, "%.*s:%u:%u", (int)path.len, path.data,
                                                           result->line, result->column + 1));
        }
        return str_trim(str_cstr(result->preview));
    }
    if (item >= atomic_load_u32(&x->symbol_count)) return none;
    if (column == 0) {
        String name = search_symbol_name(x, item);
        u32 parent = x->symbol_parent[item];
        String outer = parent < item ? search_symbol_name(x, parent) : str_make("", 0);
        if (x->symbol_kind[item] == SYMBOL_NAMESPACE) outer = str_make("", 0);
        const char* sep = outer.len ? "::" : "";
        return finder_print(buffer, capacity, snprintf(buffer, capacity, "%.*s%s%.*s", (int)outer.len, outer.data, sep,
                                                       (int)name.len, name.data));
    }
    if (column == 1) {
        u32 kind = x->symbol_kind[item];
        u32 parent = x->symbol_parent[item];
        u32 outer = parent < item ? (u32)x->symbol_kind[parent] : (u32)SYMBOL_KIND_COUNT;
        b32 member = outer == SYMBOL_CLASS || outer == SYMBOL_STRUCT || outer == SYMBOL_UNION || outer == SYMBOL_INTERFACE;
        if (member && kind == SYMBOL_VARIABLE) return STR("member variable");
        if (member && kind == SYMBOL_FUNCTION) return STR("member function");
        return str_cstr(symbol_kind_name(kind));
    }
    String file = search_file_name(x, x->symbol_file[item]);
    String project = search_file_project(x, x->symbol_file[item]);
    return finder_print(buffer, capacity, snprintf(buffer, capacity, "%.*s:%u%s%.*s", (int)file.len, file.data,
                                                   x->symbol_line[item], project.len ? "  -  " : "", (int)project.len,
                                                   project.data));
}

// UTF-16 length of UTF-8 text.
static u32 finder_utf16_length(String text) {
    u32 units = 0;
    for (u32 i = 0; i < text.len; ++i) {
        u8 c = (u8)text.data[i];
        if ((c & 0xC0) == 0x80) continue;
        units += c >= 0xF0 ? 2u : 1u;
    }
    return units;
}

b32 finder_target(Finder* finder, SearchIndex* x, u32 row, FinderTarget* out) {
    memset(out, 0, sizeof(*out));
    if (row >= finder->count) return 0;
    u32 file;
    if (finder->mode == SEARCH_REFERENCES) {
        u64 key = finder->refs[row];
        file = search_reference_file(key);
        out->line = search_reference_line(key);
        out->column = search_reference_column(key);
        // A saturated column is not exact: select nothing.
        if (out->column < REFERENCE_MAX_COLUMN) out->length = finder_utf16_length(str_cstr(finder->query));
    } else {
        SearchResult* result = &finder->results[row];
        file = result->item;
        if (finder->mode == SEARCH_SYMBOLS) {
            if (result->item >= atomic_load_u32(&x->symbol_count)) return 0;
            file = x->symbol_file[result->item];
            out->line = x->symbol_line[result->item];
        } else if (finder_text_mode(finder->mode)) {
            out->line = result->line;
            out->column = result->column;
            out->length = finder_utf16_length(str_cstr(finder->query));
        }
    }
    if (file >= x->file_count) return 0;
    out->node = x->file_node[file];
    return 1;
}

const char* finder_title(u32 mode) {
    switch (mode) {
    case SEARCH_FILES: return "Open Any File";
    case SEARCH_SYMBOLS: return "Go To Symbol";
    case SEARCH_REFERENCES: return "Find All References";
    default: return "Find in Files";
    }
}

const char* finder_placeholder(u32 mode) {
    switch (mode) {
    case SEARCH_FILES: return "Type a file name or part of a path";
    case SEARCH_SYMBOLS: return "Type a symbol name, or Type::member";
    case SEARCH_REFERENCES: return "Type an exact identifier";
    default: return "Type text to find in every solution file";
    }
}
