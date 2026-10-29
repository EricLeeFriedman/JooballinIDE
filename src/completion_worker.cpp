// completion_worker.cpp - The completion worker: the background thread the editor posts requests to.
//
// Part of completion.cpp, which includes it: it is not compiled on its own.
// It sees everything completion.cpp and the parts included before it define.

// The completion worker

#define CPW_FRESH 4u                    // the middle buffer was not taken yet
#define CPW_BUDGET (256u * 1024u)       // index symbols per slice
#define CPW_PUBLISH_MS 16.0
#define CPW_IDLE_MS 20u                 // the scan caught up with an index still growing

static void cpw_lock(volatile u32* lock) {
    while (atomic_cas_u32(lock, 0, 1) != 0) cpu_relax();
}

static void cpw_unlock(volatile u32* lock) {
    atomic_store_u32(lock, 0);
}

// Swaps `mine` in as the newest buffer; returns the one that comes back.
static u32 cpw_swap_in(volatile u32* middle, u32 mine) {
    u32 old;
    do {
        old = atomic_load_u32(middle);
    } while (atomic_cas_u32(middle, old, mine | CPW_FRESH) != old);
    return old & 3u;
}

// Swaps the newest buffer out for `mine` when there is a fresh one.
static b32 cpw_swap_out(volatile u32* middle, u32* mine) {
    u32 old = atomic_load_u32(middle);
    if (!(old & CPW_FRESH)) return 0;
    do {
        old = atomic_load_u32(middle);
    } while (atomic_cas_u32(middle, old, *mine) != old);
    *mine = old & 3u;
    return 1;
}

// Whether assemblies the spec names are still to be read.
static b32 cpw_dotnet_pending(CompletionWorker* w) {
    return atomic_load_u32(&w->dotnet_wanted) && atomic_load_u32(&w->spec_seq) != atomic_load_u32(&w->spec_done);
}

// The list may still improve: the index is being scanned, or a C# list's
// namespaces and types are still coming in.
static b32 cpw_searching(CompletionWorker* w) {
    return w->scanning ||
           (w->session.active && w->session.source.language == SOURCE_CSHARP && cpw_dotnet_pending(w));
}

static void cpw_publish(CompletionWorker* w) {
    memcpy(&w->results[w->result_back], w->current, sizeof(CompletionResult));
    w->result_back = cpw_swap_in(&w->result_middle, w->result_back);
    w->published_ticks = platform_ticks();
}

// What a using directive's list leaves out: the namespaces of references
// that did not fit, of assemblies too large to read, and namespaces over
// the set's capacity. (Files that are not .NET assemblies have none.)
static u32 cpw_note_append(CompletionResult* out, u32 n, String text) {
    u32 room = (u32)sizeof(out->note) - n;
    u32 take = MIN(text.len, room);
    memcpy(out->note + n, text.data, take);
    return n + take;
}

// "2 assemblies too large to read".
static u32 cpw_note_too_large(CompletionResult* out, u32 n, u32 large) {
    char digits[10];
    u32 d = sizeof(digits);
    for (u32 v = large; v || d == sizeof(digits); v /= 10) digits[--d] = (char)('0' + v % 10);
    n = cpw_note_append(out, n, str_make(digits + d, (u32)sizeof(digits) - d));
    return cpw_note_append(out, n, large == 1 ? STR(" assembly too large to read") : STR(" assemblies too large to read"));
}

static void cpw_fill_note(CompletionWorker* w, CompletionResult* out) {
    out->note_len = 0;
    u32 large = w->assemblies_too_large;
    if (!w->session.using_namespace) {
        // Full is not fatal: a C# list says when assembly types were dropped
        // or an assembly could not be read at all.
        if (!w->session.active || w->session.source.language != SOURCE_CSHARP) return;
        // Types and enum values the editor cannot color are missing too.
        b32 dropped = w->types.truncated || w->colors_truncated;
        if (!dropped && !large) return;
        u32 n = cpw_note_append(out, 0, STR("Some .NET types and members are missing: "));
        if (large) n = cpw_note_too_large(out, n, large);
        if (large && dropped) n = cpw_note_append(out, n, STR("; "));
        if (dropped) n = cpw_note_append(out, n, STR("more than fit"));
        out->note_len = n;
        return;
    }
    b32 references = w->spec_truncated || w->assemblies.truncated;
    b32 names = w->namespaces.truncated;
    if (!references && !large && !names) return;
    u32 n = cpw_note_append(out, 0, STR("Some namespaces are missing:"));
    String sep = STR(" ");
    if (references) {
        n = cpw_note_append(out, cpw_note_append(out, n, sep), STR("more references than fit"));
        sep = STR("; ");
    }
    if (large) {
        n = cpw_note_too_large(out, cpw_note_append(out, n, sep), large);
        sep = STR("; ");
    }
    if (names) n = cpw_note_append(out, cpw_note_append(out, n, sep), STR("more namespaces than fit"));
    out->note_len = n;
}

// The list of the session into the result.
static void cpw_fill_list(CompletionWorker* w, u32 seq) {
    CompletionSession* s = &w->session;
    CompletionResult* out = w->current;
    out->list_seq = seq;
    out->active = s->active;
    out->resolved = s->resolved;
    out->access = s->access;
    out->word_start = s->context.word_start;
    out->caret = s->context.caret;
    out->prefix_len = s->prefix_len;
    memcpy(out->prefix, s->prefix, sizeof(out->prefix));
    out->count = s->count;
    for (u32 i = 0; i < s->count; ++i) out->items[i] = *completion_item(s, i);
    out->searching = cpw_searching(w);
    cpw_fill_note(w, out);
}

static CompletionSource cpw_source(CompletionWorker* w, const CompletionRequest* r) {
    CompletionSource src;
    src.text = r->text;
    src.length = r->length;
    src.caret = r->caret;
    src.language = (SourceLanguage)r->language;
    src.file = r->file;
    src.files = &w->files;
    src.namespaces = &w->namespaces;
    src.types = &w->types;
    return src;
}

static SearchIndex* cpw_enter(CompletionWorker* w, b32 wanted) {
    w->reading = wanted && w->index && search_read_begin(w->index);
    return w->reading ? w->index : 0;
}

static void cpw_leave(CompletionWorker* w) {
    if (w->reading) search_read_end(w->index);
    w->reading = 0;
}

static void cpw_text(CompletionWorker* w, const CompletionRequest* r) {
    CompletionResult* out = w->current;
    CompletionSource src = cpw_source(w, r);
    // The .NET assemblies are read once C# is edited.
    if (r->language == SOURCE_CSHARP) atomic_store_u32(&w->dotnet_wanted, 1);
    SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
    if (r->flags & COMPLETION_REQUEST_LIST) {
        if (r->refine_base && r->refine_base == w->analyzed) completion_refine(&w->session, x, &src);
        else completion_begin(&w->session, x, &src);
        w->analyzed = r->seq;
        w->scanning = !completion_step(&w->session, CPW_BUDGET);
        cpw_fill_list(w, r->seq);
    } else {
        // The session's text is gone with the request it came with.
        w->analyzed = 0;
        w->scanning = 0;
        out->list_seq = 0;
        out->count = 0;
        out->active = 0;
        out->searching = 0;
    }
    out->signature_seq = 0;
    if ((r->flags & COMPLETION_REQUEST_SIGNATURE) && completion_signature(x, &src, &w->scratch, &out->signature)) {
        out->signature_seq = r->seq;
    }
    cpw_leave(w);
    out->described = 0;
    out->description_len = 0;
}

static void cpw_side(CompletionWorker* w) {
    cpw_lock(&w->side_lock);
    u32 describe = w->describe_seq;
    CompletionItem item = w->describe_item;
    u32 overload_seq = w->overload_seq;
    u32 overload = w->overload;
    w->describe_seq = 0;
    w->overload_seq = 0;
    cpw_unlock(&w->side_lock);
    CompletionResult* out = w->current;
    const CompletionRequest* r = &w->requests[w->request_front];
    CompletionSource src = cpw_source(w, r);
    if (describe) {
        w->seen = MAX(w->seen, describe);
        out->described = describe;
        out->description_len = 0;
        out->description[0] = 0;
        if (out->list_seq && w->analyzed == out->list_seq) {
            // Index symbols are described only while the index may be read.
            SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
            SearchIndex* listed = w->session.index;
            w->session.index = x;
            out->description_len = completion_declaration(&w->session, &item, &src, out->description,
                                                          sizeof(out->description));
            w->session.index = listed;
            cpw_leave(w);
        }
    }
    if (overload_seq) {
        w->seen = MAX(w->seen, overload_seq);
        if (out->signature_seq && out->signature.overloads) {
            SearchIndex* x = cpw_enter(w, (r->flags & COMPLETION_REQUEST_INDEX) != 0);
            if (x) {
                s32 delta = (s32)(overload % out->signature.overloads) - (s32)out->signature.overload;
                completion_signature_select(x, &src, &out->signature, delta);
            }
            cpw_leave(w);
        }
    }
}

// More of the index for the list. Returns 1 when something was scanned.
static b32 cpw_scan(CompletionWorker* w) {
    if (!w->session.index || !search_read_begin(w->index)) {
        // The index is being replaced: the list stays as it is.
        w->scanning = 0;
        w->current->searching = 0;
        return 0;
    }
    u32 before = w->session.scan_next;
    u32 version = w->session.version;
    b32 done = completion_step(&w->session, CPW_BUDGET);
    b32 moved = w->session.scan_next != before;
    search_read_end(w->index);
    w->scanning = !done;
    if (w->session.version != version || done) cpw_fill_list(w, w->current->list_seq);
    w->current->searching = w->scanning;
    return moved || done;
}

// The namespaces changed: a using directive's list is gathered again (its
// index part is scanned again) and published, at most every
// CPW_PUBLISH_MS while assemblies are still being read.
static void cpw_namespaces_changed(CompletionWorker* w) {
    CompletionSession* s = &w->session;
    CompletionResult* out = w->current;
    if (!s->active || !w->analyzed || out->list_seq != w->analyzed) return;
    if (s->using_namespace) {
        cpl_reset(s);
        cpl_gather(s);
        cpl_sort(s);
        w->scanning = !s->scan_done;
    } else if (s->source.language == SOURCE_CSHARP) {
        // Other C# lists gain the new types and members (the rest of the
        // list stays: the next keystroke gathers it anew).
        cpl_add_dotnet_items(s);
        cpl_sort(s);
    } else {
        return;
    }
    cpw_fill_list(w, out->list_seq);
    if (!cpw_dotnet_pending(w) || platform_ticks_to_ms(platform_ticks() - w->published_ticks) >= CPW_PUBLISH_MS) {
        cpw_publish(w);
    }
}

// Hands the editor what it colors: built whole from the namespaces and
// types into the back buffer, then swapped in as the newest.
static void cpw_publish_colors(CompletionWorker* w) {
    DotnetColors* c = &w->colors[w->colors_back];
    dotnet_colors_build(c, &w->namespaces, &w->types, w->colors_scratch);
    w->colors_truncated = c->truncated;
    w->colors_back = cpw_swap_in(&w->colors_middle, w->colors_back);
    w->colors_stale = 0;
    atomic_store_u32(&w->colors_published, w->colors_published + 1);
    if (w->notify) w->notify(w->notify_user);
}

// Reads an assembly's namespaces: its headers, its CLI header, then only
// its metadata (not the code and resources around it).
static b32 cpw_read_assembly(CompletionWorker* w, String path, b32* too_large) {
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    PlatformFileInfo info;
    memset(&info, 0, sizeof(info));
    if (!platform_file_open_read(&w->dotnet_scratch, path, &file, &info)) return 0;
    u32 head_size = (u32)MIN(info.size, (u64)DOTNET_HEAD_BYTES);
    char* head = (char*)arena_push(&w->dotnet_file, head_size + DOTNET_CLI_BYTES, 8);
    char* cli = head ? head + head_size : 0;
    u32 cli_at = 0, metadata_at = 0, metadata_size = 0;
    String h = str_make(head, head_size);
    b32 ok = head && platform_file_read(&file, head, head_size) && dotnet_assembly_cli(h, info.size, &cli_at) &&
             platform_file_read_at(&file, cli_at, cli, DOTNET_CLI_BYTES) &&
             dotnet_assembly_metadata(h, str_make(cli, DOTNET_CLI_BYTES), info.size, &metadata_at, &metadata_size);
    *too_large = ok && metadata_size > DOTNET_METADATA_BYTES;
    ok = ok && !*too_large;
    char* metadata = ok ? (char*)arena_push(&w->dotnet_file, metadata_size, 8) : 0;
    ok = metadata && platform_file_read_at(&file, metadata_at, metadata, metadata_size) &&
         dotnet_read_metadata(str_make(metadata, metadata_size), &w->namespaces, &w->types);
    platform_file_close(&file);
    return ok;
}

// One piece of the .NET work: take a new spec and find its assemblies, or
// read the next assembly. Returns 0 when there was nothing to do.
static b32 cpw_dotnet_step(CompletionWorker* w) {
    if (!cpw_dotnet_pending(w)) return 0;
    u32 before = w->namespaces.count;
    u32 types_before = w->types.type_count + w->types.member_count;
    u32 seq = atomic_load_u32(&w->spec_seq);
    if (seq != w->spec_taken) {
        cpw_lock(&w->side_lock);
        seq = w->spec_seq;
        memcpy(w->spec, w->spec_posted, w->spec_posted_len);
        w->spec_len = w->spec_posted_len;
        w->spec_truncated = w->spec_posted_truncated;
        cpw_unlock(&w->side_lock);
        w->spec_taken = seq;
        if (!w->dotnet_rooted) {
            dotnet_default_roots(&w->dotnet_paths, &w->dotnet_scratch, &w->dotnet_roots);
            w->paths_base = arena_mark(&w->dotnet_paths);
            w->dotnet_rooted = 1;
        }
        // The same files keep the namespaces read from them.
        u64 previous = w->assemblies.hash;
        u32 previous_count = w->assemblies.count;
        arena_restore(w->paths_base);
        dotnet_resolve(&w->dotnet_paths, &w->dotnet_scratch, str_make(w->spec, w->spec_len), &w->dotnet_roots,
                       &w->assemblies);
        arena_reset(&w->dotnet_scratch);
        if (w->assemblies.hash != previous || w->assemblies.count != previous_count || !previous_count) {
            dotnet_namespaces_clear(&w->namespaces);
            dotnet_types_clear(&w->types);
            w->colors_stale = 1;
            w->assembly_next = 0;
            w->assemblies_read = 0;
            w->assemblies_skipped = 0;
            w->assemblies_too_large = 0;
        }
    } else if (w->assembly_next < w->assemblies.count) {
        String path = w->assemblies.paths[w->assembly_next++];
        b32 too_large = 0;
        b32 ok = cpw_read_assembly(w, path, &too_large);
        if (ok) ++w->assemblies_read;
        else ++w->assemblies_skipped;
        if (too_large) ++w->assemblies_too_large;
        arena_reset(&w->dotnet_file);
        arena_reset(&w->dotnet_scratch);
    }
    b32 finished = w->assembly_next >= w->assemblies.count && w->spec_taken == atomic_load_u32(&w->spec_seq);
    if (finished) atomic_store_u32(&w->spec_done, w->spec_taken);
    // The editor colors with all of them once they are read (not piece by
    // piece: a reload that reads them again does not flicker); a list
    // showing gets the new namespaces and types, and stops searching at
    // the end.
    b32 grew = w->namespaces.count != before || w->types.type_count + w->types.member_count != types_before;
    if (grew) w->colors_stale = 1;
    if (finished && w->colors_stale) cpw_publish_colors(w);
    if (grew || finished) cpw_namespaces_changed(w);
    if (finished) atomic_store_u32(&w->spec_published, w->spec_taken);
    return 1;
}

static void cpw_thread(void* data) {
    CompletionWorker* w = (CompletionWorker*)data;
    for (;;) {
        if (atomic_load_u32(&w->shutdown)) return;
        b32 changed = 0;
        if (cpw_swap_out(&w->request_middle, &w->request_front)) {
            const CompletionRequest* r = &w->requests[w->request_front];
            w->seen = MAX(w->seen, r->seq);
            w->current->seq = r->seq;
            cpw_text(w, r);
            changed = 1;
        }
        if (atomic_load_u32(&w->describe_seq) || atomic_load_u32(&w->overload_seq)) {
            cpw_side(w);
            w->current->seq = MAX(w->current->seq, w->seen);
            changed = 1;
        }
        if (changed) {
            cpw_publish(w);
            continue;
        }
        // .NET assemblies are read one at a time, between index slices.
        b32 worked = cpw_dotnet_step(w);
        if (w->scanning) {
            b32 moved = cpw_scan(w);
            if (!w->scanning || platform_ticks_to_ms(platform_ticks() - w->published_ticks) >= CPW_PUBLISH_MS) {
                cpw_publish(w);
            }
            if (!moved && !worked && w->scanning) platform_sleep_ms(CPW_IDLE_MS);
            continue;
        }
        atomic_store_u32(&w->answered, w->seen);
        if (worked || atomic_load_u32(&w->posted) != w->seen) continue;
        platform_semaphore_wait(&w->wake);
    }
}

#define CPW_DOTNET_PATHS KB(384)    // the assemblies' paths (and the roots)
#define CPW_DOTNET_SCRATCH KB(192)  // directory listings and path conversion
#define CPW_DOTNET_FILE (DOTNET_METADATA_BYTES + DOTNET_HEAD_BYTES + 256) // an assembly's headers and metadata

static u64 cpw_dotnet_memory_required(void) {
    return 2 * (DOTNET_SPEC_CAPACITY + 64) + dotnet_namespaces_memory_required() + dotnet_types_memory_required() +
           CPW_DOTNET_PATHS + CPW_DOTNET_SCRATCH + CPW_DOTNET_FILE + 3 * 64 +
           COMPLETION_BUFFERS * dotnet_colors_memory_required() + DOTNET_COLOR_SCRATCH + 64;
}

u64 completion_worker_memory_required(u32 text_capacity) {
    return COMPLETION_BUFFERS * ((u64)text_capacity + 64) + (COMPLETION_BUFFERS + 1) * (sizeof(CompletionResult) + 64) +
           completion_files_memory_required() + cpw_dotnet_memory_required() + 64;
}

static b32 cpw_dotnet_init(CompletionWorker* w, Arena* arena) {
    w->spec_posted = (char*)arena_push(arena, DOTNET_SPEC_CAPACITY, 64);
    w->spec = (char*)arena_push(arena, DOTNET_SPEC_CAPACITY, 64);
    void* paths = arena_push(arena, CPW_DOTNET_PATHS, 64);
    void* scratch = arena_push(arena, CPW_DOTNET_SCRATCH, 64);
    void* file = arena_push(arena, CPW_DOTNET_FILE, 64);
    if (!w->spec_posted || !w->spec || !paths || !scratch || !file) return 0;
    arena_init(&w->dotnet_paths, paths, CPW_DOTNET_PATHS, "completion .NET paths");
    arena_init(&w->dotnet_scratch, scratch, CPW_DOTNET_SCRATCH, "completion .NET scratch");
    arena_init(&w->dotnet_file, file, CPW_DOTNET_FILE, "completion .NET assembly");
    for (u32 i = 0; i < COMPLETION_BUFFERS; ++i) {
        if (!dotnet_colors_init(&w->colors[i], arena)) return 0;
    }
    w->colors_scratch = (u32*)arena_push(arena, DOTNET_COLOR_SCRATCH, 64);
    return w->colors_scratch && dotnet_namespaces_init(&w->namespaces, arena) && dotnet_types_init(&w->types, arena);
}

b32 completion_worker_init(CompletionWorker* w, Arena* arena, SearchIndex* index, u32 text_capacity,
                           void (*notify)(void* user), void* user) {
    memset(w, 0, sizeof(*w));
    w->index = index && index->initialized ? index : 0;
    w->notify = notify;
    w->notify_user = user;
    w->text_capacity = text_capacity;
    for (u32 i = 0; i < COMPLETION_BUFFERS; ++i) {
        w->requests[i].text = (char*)arena_push(arena, text_capacity, 64);
        if (!w->requests[i].text) return 0;
    }
    w->results = (CompletionResult*)arena_push_zero(arena, COMPLETION_BUFFERS * sizeof(CompletionResult), 64);
    w->current = (CompletionResult*)arena_push_zero(arena, sizeof(CompletionResult), 64);
    if (!w->results || !w->current || !completion_files_init(&w->files, arena) || !cpw_dotnet_init(w, arena)) {
        return 0;
    }
    w->request_back = 0;
    w->request_middle = 1;
    w->request_front = 2;
    w->result_back = 0;
    w->result_middle = 1;
    w->result_front = 2;
    w->colors_back = 0;
    w->colors_middle = 1;
    w->colors_front = 2;
    if (!platform_semaphore_init(&w->wake)) return 0;
    return platform_thread_start(&w->thread, cpw_thread, w);
}

void completion_worker_shutdown(CompletionWorker* w) {
    if (!w->thread.handle) return;
    atomic_store_u32(&w->shutdown, 1);
    platform_semaphore_signal(&w->wake, 1);
    platform_thread_join(&w->thread);
    platform_semaphore_destroy(&w->wake);
    w->thread.handle = 0;
}

CompletionRequest* completion_worker_request(CompletionWorker* w) {
    return &w->requests[w->request_back];
}

u32 completion_worker_post(CompletionWorker* w) {
    CompletionRequest* r = &w->requests[w->request_back];
    r->seq = ++w->next_seq;
    r->length = MIN(r->length, w->text_capacity);
    r->caret = MIN(r->caret, r->length);
    w->request_back = cpw_swap_in(&w->request_middle, w->request_back);
    atomic_store_u32(&w->posted, r->seq);
    platform_semaphore_signal(&w->wake, 1);
    return r->seq;
}

u32 completion_worker_describe(CompletionWorker* w, const CompletionItem* item) {
    u32 seq = ++w->next_seq;
    cpw_lock(&w->side_lock);
    w->describe_item = *item;
    w->describe_seq = seq;
    cpw_unlock(&w->side_lock);
    atomic_store_u32(&w->posted, seq);
    platform_semaphore_signal(&w->wake, 1);
    return seq;
}

void completion_worker_references(CompletionWorker* w, String spec, b32 truncated) {
    if (!w->spec_posted) return;
    // A spec too long for the buffer keeps its whole lines.
    if (spec.len >= DOTNET_SPEC_CAPACITY) {
        truncated = 1;
        spec.len = DOTNET_SPEC_CAPACITY - 1;
        while (spec.len && spec.data[spec.len - 1] != '\n') --spec.len;
    }
    cpw_lock(&w->side_lock);
    memcpy(w->spec_posted, spec.data, spec.len);
    w->spec_posted_len = spec.len;
    w->spec_posted_truncated = truncated;
    w->spec_seq = w->spec_seq + 1;
    cpw_unlock(&w->side_lock);
    platform_semaphore_signal(&w->wake, 1);
}

u32 completion_worker_overload(CompletionWorker* w, u32 overload) {
    u32 seq = ++w->next_seq;
    cpw_lock(&w->side_lock);
    w->overload = overload;
    w->overload_seq = seq;
    cpw_unlock(&w->side_lock);
    atomic_store_u32(&w->posted, seq);
    platform_semaphore_signal(&w->wake, 1);
    return seq;
}

const CompletionResult* completion_worker_take(CompletionWorker* w) {
    if (!cpw_swap_out(&w->result_middle, &w->result_front)) return 0;
    return &w->results[w->result_front];
}

void completion_worker_want_dotnet(CompletionWorker* w) {
    if (atomic_load_u32(&w->dotnet_wanted)) return;
    atomic_store_u32(&w->dotnet_wanted, 1);
    platform_semaphore_signal(&w->wake, 1);
}

const DotnetColors* completion_worker_colors(CompletionWorker* w) {
    if (!w->colors_scratch || !cpw_swap_out(&w->colors_middle, &w->colors_front)) return 0;
    return &w->colors[w->colors_front];
}

b32 completion_worker_busy(CompletionWorker* w) {
    return atomic_load_u32(&w->posted) != atomic_load_u32(&w->answered);
}

void completion_worker_wait(CompletionWorker* w) {
    while (completion_worker_busy(w) ||
           (atomic_load_u32(&w->dotnet_wanted) && atomic_load_u32(&w->spec_seq) != atomic_load_u32(&w->spec_published))) {
        platform_sleep_ms(1);
    }
}
