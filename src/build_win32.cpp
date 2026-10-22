#include "build.h"
#include "platform.h"
#include <windows.h>
#include <stdio.h>

enum { BUILD_COMMAND_CAPACITY = 8192, BUILD_LOG_CAPACITY = 65536, BUILD_CAPTURE_CAPACITY = 65536 };

struct BuildExecutor {
    volatile LONG lock;
    HANDLE input, output, shell, job, wake, thread, ready;
    volatile LONG stop;
    b32 pending, busy, success, run, cpp, dotnet_tool;
    u32 version, polled, log_size, serial;
    char msbuild[2048], dotnet[2048], project[2048], directory[2048];
    char configuration[256], platform[256], nonce[96];
    char log[BUILD_LOG_CAPACITY], capture[BUILD_CAPTURE_CAPACITY];
    char command[BUILD_COMMAND_CAPACITY], line[BUILD_COMMAND_CAPACITY];
    char read_buffer[4096];
};

struct Command { char* data; u32 capacity, used; b32 failed; };
// UI callers try once. Only the worker spins for the bounded snapshot copy;
// unlike contended OS locks this cannot lazily allocate a wait resource.
static b32 try_lock(BuildExecutor* e) { return InterlockedCompareExchange(&e->lock, 1, 0) == 0; }
static void lock_worker(BuildExecutor* e) { while (!try_lock(e)) cpu_relax(); }
static void unlock(BuildExecutor* e) { InterlockedExchange(&e->lock, 0); }

static void append(Command* c, String text) {
    if (c->failed || text.len >= c->capacity - c->used) { c->failed = 1; return; }
    memcpy(c->data + c->used, text.data, text.len);
    c->used += text.len;
    c->data[c->used] = 0;
}
static void append_cstr(Command* c, const char* text) { append(c, str_cstr(text)); }
static void append_number(Command* c, u32 value) {
    char digits[10];
    u32 count = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (count) append(c, str_make(digits + --count, 1));
}
static void quoted(Command* c, const char* text) {
    append(c, STR("\""));
    append_cstr(c, text);
    append(c, STR("\""));
}

static b32 copy_value(char* dst, u32 capacity, String value) {
    if (value.len >= capacity || !build_command_value_safe(value)) return 0;
    memcpy(dst, value.data, value.len);
    dst[value.len] = 0;
    return 1;
}

static void publish(BuildExecutor* e, const char* text, u32 size) {
    lock_worker(e);
    if (size >= BUILD_LOG_CAPACITY) {
        text += size - (BUILD_LOG_CAPACITY - 1);
        size = BUILD_LOG_CAPACITY - 1;
        e->log_size = 0;
    }
    if (e->log_size + size >= BUILD_LOG_CAPACITY) {
        u32 remove = e->log_size + size - (BUILD_LOG_CAPACITY - 1);
        memmove(e->log, e->log + remove, e->log_size - remove);
        e->log_size -= remove;
    }
    memcpy(e->log + e->log_size, text, size);
    e->log_size += size;
    e->log[e->log_size] = 0;
    ++e->version;
    unlock(e);
}

static void message(BuildExecutor* e, const char* text) {
    publish(e, text, (u32)strlen(text));
}

static b32 write_shell(BuildExecutor* e, const char* text, u32 length) {
    while (length && !InterlockedCompareExchange(&e->stop, 0, 0)) {
        DWORD written = 0;
        if (!WriteFile(e->input, text, length, &written, 0) || !written) return 0;
        text += written;
        length -= written;
    }
    return length == 0;
}

// Delayed expansion reads status after execution on the same shell input line.
// User values cannot contain '!'. A per-startup/per-command marker frames output;
// only a complete marker line with a valid numeric status is accepted.
static b32 execute(BuildExecutor* e, const char* command, b32 capture, s32* exit_code) {
    char marker[128];
    Command token = { marker, sizeof(marker), 0, 0 };
    append_cstr(&token, e->nonce);
    append(&token, STR("_"));
    append_number(&token, ++e->serial);
    append(&token, STR(":"));
    u32 marker_len = token.used;
    Command line = { e->line, sizeof(e->line), 0, 0 };
    append_cstr(&line, command);
    append(&line, STR(" <nul & echo. & echo "));
    append_cstr(&line, marker);
    append(&line, STR("!errorlevel!\r\n"));
    if (token.failed || line.failed || !write_shell(e, e->line, line.used)) return 0;
    u32 used = 0;
    b32 overflow = 0;
    e->capture[0] = 0;
    for (;;) {
        if (InterlockedCompareExchange(&e->stop, 0, 0)) return 0;
        DWORD available = 0;
        if (!PeekNamedPipe(e->output, 0, 0, 0, &available, 0)) return 0;
        if (!available) {
            if (WaitForSingleObject(e->shell, 0) != WAIT_TIMEOUT) return 0;
            WaitForSingleObject(e->wake, 10);
            continue;
        }
        DWORD read = 0;
        if (!ReadFile(e->output, e->read_buffer, MIN(available, (DWORD)sizeof(e->read_buffer)), &read, 0) || !read) return 0;
        publish(e, e->read_buffer, read);
        for (DWORD i = 0; i < read; ++i) {
            char c = e->read_buffer[i];
            if (used + 1 < BUILD_CAPTURE_CAPACITY) e->capture[used++] = c;
            else overflow = 1;
            if (c != '\n') continue;
            u32 start = used >= 2 ? used - 2 : 0;
            while (start && e->capture[start - 1] != '\n') --start;
            if (!overflow && used - start > marker_len &&
                memcmp(e->capture + start, marker, marker_len) == 0) {
                u32 at = start + marker_len;
                b32 negative = e->capture[at] == '-';
                if (negative) ++at;
                u64 number = 0;
                u32 digits = 0;
                while (at < used && e->capture[at] >= '0' && e->capture[at] <= '9') {
                    number = number * 10 + (u32)(e->capture[at++] - '0');
                    if (++digits > 10 || number > 0xFFFFFFFFull) break;
                }
                while (at < used && (e->capture[at] == '\r' || e->capture[at] == '\n')) ++at;
                if (digits && digits <= 10 && number <= 0xFFFFFFFFull && at == used) {
                    *exit_code = negative ? (s32)(0u - (u32)number) : (s32)(u32)number;
                    e->capture[start] = 0;
                    return 1;
                }
            }
            if (!capture) used = 0;
            // Build output may be arbitrarily long; keep draining it. Property
            // queries are bounded; on overflow discard the result, not the pipe.
            if (overflow) {
                used = 0;
                overflow = 0;
                if (capture) capture = 0;
                e->capture[0] = 0;
            }
        }
    }
}

static b32 hex_quad(const char** cursor, u32* out) {
    u32 value = 0;
    for (u32 i = 0; i < 4; ++i) {
        char h = **cursor;
        if (!h) return 0;
        ++*cursor;
        u32 d = h >= '0' && h <= '9' ? (u32)(h - '0') :
            h >= 'a' && h <= 'f' ? (u32)(h - 'a' + 10) :
            h >= 'A' && h <= 'F' ? (u32)(h - 'A' + 10) : 16;
        if (d == 16) return 0;
        value = value * 16 + d;
    }
    *out = value;
    return 1;
}

static b32 json_string(const char** cursor, char* out, u32 capacity) {
    const char* p = *cursor;
    if (*p++ != '"') return 0;
    u32 used = 0;
    while (*p && *p != '"') {
        u32 c = (u8)*p++;
        if (c == '\\') {
            c = (u8)*p++;
            if (c == 'u') {
                u32 value = 0;
                if (!hex_quad(&p, &value) || !value) return 0;
                if (value >= 0xD800 && value <= 0xDBFF) {
                    if (*p != '\\' || p[1] != 'u') return 0;
                    p += 2;
                    u32 low = 0;
                    if (!hex_quad(&p, &low) || low < 0xDC00 || low > 0xDFFF) return 0;
                    value = 0x10000 + ((value - 0xD800) << 10) + low - 0xDC00;
                } else if (value >= 0xDC00 && value <= 0xDFFF) return 0;
                if (value >= 128) {
                    u32 bytes = value < 0x800 ? 2 : value < 0x10000 ? 3 : 4;
                    if (bytes >= capacity - used) return 0;
                    if (bytes == 2) out[used++] = (char)(0xC0 | (value >> 6));
                    else if (bytes == 3) {
                        out[used++] = (char)(0xE0 | (value >> 12));
                        out[used++] = (char)(0x80 | ((value >> 6) & 0x3F));
                    } else {
                        out[used++] = (char)(0xF0 | (value >> 18));
                        out[used++] = (char)(0x80 | ((value >> 12) & 0x3F));
                        out[used++] = (char)(0x80 | ((value >> 6) & 0x3F));
                    }
                    out[used++] = (char)(0x80 | (value & 0x3F));
                    continue;
                }
                c = value;
            } else if (c != '\\' && c != '/' && c != '"') return 0;
        }
        if (c < 32 || used + 1 >= capacity) return 0;
        out[used++] = (char)c;
    }
    if (*p++ != '"') return 0;
    out[used] = 0;
    *cursor = p;
    return 1;
}

static void json_space(const char** p) {
    while (**p == ' ' || **p == '\r' || **p == '\n' || **p == '\t') ++*p;
}

static b32 property(const char* json, const char* name, char* out, u32 capacity) {
    const char* p = json;
    char key[128], value[2048];
    json_space(&p);
    if (*p++ != '{') return 0;
    json_space(&p);
    if (!json_string(&p, key, sizeof(key)) || strcmp(key, "Properties")) return 0;
    json_space(&p);
    if (*p++ != ':') return 0;
    json_space(&p);
    if (*p++ != '{') return 0;
    json_space(&p);
    b32 found = 0;
    while (*p && *p != '}') {
        if (!json_string(&p, key, sizeof(key))) return 0;
        json_space(&p);
        if (*p++ != ':') return 0;
        json_space(&p);
        if (!json_string(&p, value, sizeof(value))) return 0;
        if (strcmp(key, name) == 0) {
            u32 length = (u32)strlen(value);
            if (found || length >= capacity) return 0;
            memcpy(out, value, (u64)length + 1);
            found = 1;
        }
        json_space(&p);
        if (*p == '}') break;
        if (*p++ != ',') return 0;
        json_space(&p);
        if (*p == '}') return 0;
    }
    if (*p++ != '}') return 0;
    json_space(&p);
    if (*p++ != '}') return 0;
    json_space(&p);
    return found && !*p;
}

static void tool_command(BuildExecutor* e, Command* c) {
    const char* tool = e->dotnet_tool ? e->dotnet : e->msbuild;
    quoted(c, tool);
    if (e->dotnet_tool) append(c, STR(" msbuild"));
    append(c, STR(" "));
    quoted(c, e->project);
    append(c, STR(" -nologo \"-property:Configuration="));
    append_cstr(c, e->configuration);
    append(c, STR("\" \"-property:Platform="));
    append_cstr(c, e->platform);
    append(c, STR("\""));
}

static b32 process_request(BuildExecutor* e) {
    Command c = { e->command, sizeof(e->command), 0, 0 };
    append(&c, STR("cd /d "));
    quoted(&c, e->directory);
    append(&c, STR(" && "));
    tool_command(e, &c);
    append(&c, STR(" -restore -verbosity:minimal -target:Build"));
    if (c.failed) return 0;
    s32 code = -1;
    if (!execute(e, e->command, 0, &code)) { message(e, "\r\nBuild shell unavailable.\r\n"); return 0; }
    if (code != 0) { message(e, "\r\nBuild failed (exit code shown above).\r\n"); return 0; }
    if (!e->run) { message(e, "\r\nBuild succeeded.\r\n"); return 1; }
    c.used = 0;
    tool_command(e, &c);
    append(&c, STR(" -getProperty:TargetPath,OutputType,ConfigurationType,NMakeOutput"));
    if (c.failed || !execute(e, e->command, 1, &code) || code) {
        message(e, "\r\nRun requires MSBuild 17.8+ evaluated output properties.\r\n"); return 0;
    }
    char path[2048], output_type[128], configuration_type[128];
    if (!property(e->capture, "TargetPath", path, sizeof(path)) ||
        !property(e->capture, "OutputType", output_type, sizeof(output_type)) ||
        !property(e->capture, "ConfigurationType", configuration_type, sizeof(configuration_type))) {
        message(e, "\r\nRun refused: invalid evaluated output properties.\r\n"); return 0;
    }
    b32 makefile = e->cpp && str_eq_nocase(str_cstr(configuration_type), STR("Makefile"));
    if (makefile && !property(e->capture, "NMakeOutput", path, sizeof(path))) {
        message(e, "\r\nRun refused: no evaluated NMakeOutput.\r\n"); return 0;
    }
    if (!build_command_value_safe(str_cstr(path)) || !path_is_absolute(str_cstr(path))) {
        message(e, "\r\nRun refused: no safe absolute evaluated TargetPath.\r\n"); return 0;
    }
    b32 executable = e->cpp ? (makefile || str_eq_nocase(str_cstr(configuration_type), STR("Application"))) :
        (str_eq_nocase(str_cstr(output_type), STR("Exe")) || str_eq_nocase(str_cstr(output_type), STR("WinExe")));
    b32 dll = !e->cpp && str_ends_with_nocase(str_cstr(path), STR(".dll"));
    if (!executable || (!dll && !str_ends_with_nocase(str_cstr(path), STR(".exe"))) || (dll && !e->dotnet[0])) {
        message(e, "\r\nRun refused: evaluated output is not a supported executable.\r\n"); return 0;
    }
    String dir = path_directory(str_cstr(path));
    c.used = 0;
    append(&c, STR("cd /d \""));
    append(&c, dir);
    // Interactive cmd otherwise returns immediately for GUI-subsystem programs.
    append(&c, STR("\" && start \"\" /wait /b "));
    if (dll) { quoted(&c, e->dotnet); append(&c, STR(" ")); }
    quoted(&c, path);
    if (c.failed || !execute(e, e->command, 0, &code)) return 0;
    message(e, code ? "\r\nProgram failed (exit code shown above).\r\n" : "\r\nProgram exited successfully.\r\n");
    return code == 0;
}

static DWORD WINAPI worker(void* data) {
    BuildExecutor* e = (BuildExecutor*)data;
    SetEvent(e->ready);
    for (;;) {
        WaitForSingleObject(e->wake, INFINITE);
        if (InterlockedCompareExchange(&e->stop, 0, 0)) break;
        lock_worker(e);
        b32 pending = e->pending;
        e->pending = 0;
        unlock(e);
        if (!pending) continue;
        b32 success = process_request(e);
        lock_worker(e);
        e->busy = 0;
        e->success = success;
        ++e->version;
        unlock(e);
    }
    return 0;
}

static b32 tool_path(const wchar_t* name, char* out, u32 capacity) {
    wchar_t path[2048];
    DWORD n = SearchPathW(0, name, 0, ARRAY_COUNT(path), path, 0);
    if (!n || n >= ARRAY_COUNT(path)) return 0;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, out, (int)capacity, 0, 0);
    return bytes > 0 && path_is_absolute(str_cstr(out)) && build_command_value_safe(str_cstr(out));
}

struct ToolScan { Arena* scratch; char* output; u32 capacity; String root; u32 depth; };
static void scan_vs(void* data, String name, b32 directory) {
    ToolScan* scan = (ToolScan*)data;
    if (!directory || scan->output[0] || scan->depth >= 2) return;
    ArenaMark mark = arena_mark(scan->scratch);
    String dir = path_join_normalize(scan->scratch, scan->root, name, '\\');
    String candidate = path_join_normalize(scan->scratch, dir, STR("MSBuild\\Current\\Bin\\MSBuild.exe"), '\\');
    if (candidate.len && platform_file_exists(scan->scratch, candidate))
        copy_value(scan->output, scan->capacity, candidate);
    if (!scan->output[0] && dir.len) {
        ToolScan child = { scan->scratch, scan->output, scan->capacity, dir, scan->depth + 1 };
        platform_list_directory(scan->scratch, dir, scan_vs, &child);
    }
    arena_restore(mark);
}

void build_executor_shutdown(BuildExecutor* e) {
    if (!e) return;
    InterlockedExchange(&e->stop, 1);
    if (e->job) TerminateJobObject(e->job, 1);
    if (e->shell) TerminateProcess(e->shell, 1);
    if (e->wake) SetEvent(e->wake);
    if (e->thread) { WaitForSingleObject(e->thread, INFINITE); CloseHandle(e->thread); e->thread = 0; }
    HANDLE* handles[] = { &e->input, &e->output, &e->shell, &e->job, &e->wake, &e->ready };
    for (u32 i = 0; i < ARRAY_COUNT(handles); ++i) {
        if (*handles[i]) CloseHandle(*handles[i]);
        *handles[i] = 0;
    }
}

BuildExecutor* build_executor_init(Arena* permanent) {
    if (!permanent) return 0;
    ArenaMark mark = arena_mark(permanent);
    BuildExecutor* e = ARENA_PUSH_STRUCT(permanent, BuildExecutor);
    if (!e) return 0;
    tool_path(L"MSBuild.exe", e->msbuild, sizeof(e->msbuild));
    tool_path(L"dotnet.exe", e->dotnet, sizeof(e->dotnet));
    // Discovery is startup-only; NT directory enumeration uses arena scratch.
    ArenaMark scratch_mark = arena_mark(permanent);
    void* scratch_memory = e->msbuild[0] ? 0 : arena_push(permanent, KB(256), 16);
    if (!e->msbuild[0] && !scratch_memory) { arena_restore(mark); return 0; }
    if (scratch_memory) {
        Arena scratch;
        arena_init(&scratch, scratch_memory, KB(256), "build tool discovery");
        const wchar_t* variables[] = { L"ProgramFiles", L"ProgramFiles(x86)" };
        for (u32 i = 0; i < ARRAY_COUNT(variables) && !e->msbuild[0]; ++i) {
            wchar_t wide[2048];
            char root[2048];
            DWORD length = GetEnvironmentVariableW(variables[i], wide, ARRAY_COUNT(wide));
            if (!length || length >= ARRAY_COUNT(wide) ||
                !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, root, sizeof(root), 0, 0)) continue;
            String dir = path_join_normalize(&scratch, str_cstr(root), STR("Microsoft Visual Studio"), '\\');
            ToolScan scan = { &scratch, e->msbuild, sizeof(e->msbuild), dir, 0 };
            platform_list_directory(&scratch, dir, scan_vs, &scan);
        }
    }
    arena_restore(scratch_mark);
    wchar_t shell_path[2048], shell_command[2200];
    UINT system_len = GetSystemDirectoryW(shell_path, ARRAY_COUNT(shell_path));
    const wchar_t shell_suffix[] = L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (!system_len || system_len + ARRAY_COUNT(shell_suffix) > ARRAY_COUNT(shell_path)) goto fail;
    memcpy(shell_path + system_len, shell_suffix, sizeof(shell_suffix));
    // cmd's redirected-input decoder does not reliably honor chcp on Windows.
    // The startup broker decodes UTF-8 explicitly and passes a Unicode command
    // line to cmd. All process creation after startup stays outside the IDE.
    if (swprintf(shell_command, ARRAY_COUNT(shell_command),
        L"\"%ls\" -NoLogo -NoProfile -NonInteractive -Command \""
        L"[Console]::InputEncoding = New-Object Text.UTF8Encoding($false); "
        L"[Console]::OutputEncoding = New-Object Text.UTF8Encoding($false); "
        L"$env:ERRORLEVEL = $null; "
        L"while (($line = [Console]::ReadLine()) -ne $null) { "
        L"& $env:ComSpec /D /Q /E:ON /V:ON /S /C $line }\"", shell_path) < 0) goto fail;
    {
        SECURITY_ATTRIBUTES security = { sizeof(security), 0, TRUE };
        HANDLE child_input = 0, child_output = 0;
        if (!CreatePipe(&child_input, &e->input, &security, BUILD_COMMAND_CAPACITY * 2)) goto fail;
        if (!CreatePipe(&e->output, &child_output, &security, 65536)) { CloseHandle(child_input); goto fail; }
        if (!SetHandleInformation(e->input, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(e->output, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(child_input); CloseHandle(child_output); goto fail;
        }
        e->job = CreateJobObjectW(0, 0);
        e->wake = CreateEventW(0, FALSE, FALSE, 0);
        e->ready = CreateEventW(0, TRUE, FALSE, 0);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!e->job || !e->wake || !e->ready ||
            !SetInformationJobObject(e->job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            CloseHandle(child_input); CloseHandle(child_output); goto fail;
        }
        STARTUPINFOW startup = {};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        startup.hStdInput = child_input;
        startup.hStdOutput = child_output;
        startup.hStdError = child_output;
        PROCESS_INFORMATION process = {};
        b32 created = CreateProcessW(shell_path, shell_command, 0, 0, TRUE,
            CREATE_NEW_CONSOLE | CREATE_SUSPENDED, 0, 0, &startup, &process);
        CloseHandle(child_input);
        CloseHandle(child_output);
        if (!created) goto fail;
        e->shell = process.hProcess;
        if (!AssignProcessToJobObject(e->job, e->shell)) {
            TerminateProcess(e->shell, 1); CloseHandle(process.hThread); goto fail;
        }
        ResumeThread(process.hThread);
        CloseHandle(process.hThread);
    }
    {
        LARGE_INTEGER ticks;
        QueryPerformanceCounter(&ticks);
        snprintf(e->nonce, sizeof(e->nonce), "__JOOBALLIN_%08lx_%016llx_%llx",
            (unsigned long)GetCurrentProcessId(), (unsigned long long)ticks.QuadPart,
            (unsigned long long)(uintptr_t)e);
        // Commit the bounded worker stack at startup as well; allowing its
        // guard page to grow on the first build would allocate at runtime.
        e->thread = CreateThread(0, (SIZE_T)KB(256), worker, e, 0, 0);
        if (!e->thread) goto fail;
        WaitForSingleObject(e->ready, INFINITE);
        CloseHandle(e->ready);
        e->ready = 0;
    }
    if (e->msbuild[0]) message(e, "MSBuild discovered at startup.\r\n");
    else if (e->dotnet[0]) message(e, ".NET SDK driver discovered; native C++ builds require MSBuild.\r\n");
    else message(e, "No MSBuild or dotnet found at startup. Install build tools and restart the IDE.\r\n");
    return e;
fail:
    build_executor_shutdown(e);
    arena_restore(mark);
    return 0;
}

b32 build_executor_submit(BuildExecutor* e, const Solution* sol, const BuildTarget* target, b32 run) {
    if (!e || !sol || !target || target->project >= sol->project_count ||
        InterlockedCompareExchange(&e->stop, 0, 0) || !try_lock(e)) return 0;
    b32 accepted = 0;
    const Project* p = sol->projects + target->project;
    b32 cpp = p->kind == PROJECT_KIND_CPP;
    b32 managed = p->kind == PROJECT_KIND_CSHARP || p->kind == PROJECT_KIND_VB || p->kind == PROJECT_KIND_FSHARP;
    String platform = managed && str_eq_nocase(target->platform, STR("Any CPU"))
                          ? STR("AnyCPU") : target->platform;
    if (!e->busy && (p->flags & PROJECT_FLAG_LOADED) && p->kind != PROJECT_KIND_SHARED &&
        (e->msbuild[0] || (managed && e->dotnet[0])) &&
        copy_value(e->project, sizeof(e->project), p->abs_path) &&
        copy_value(e->directory, sizeof(e->directory), p->dir) &&
        copy_value(e->configuration, sizeof(e->configuration), target->configuration) &&
        copy_value(e->platform, sizeof(e->platform), platform)) {
        e->cpp = cpp;
        e->dotnet_tool = !e->msbuild[0];
        e->run = run;
        e->busy = 1;
        e->success = 0;
        e->pending = 1;
        e->log_size = 0;
        e->log[0] = 0;
        ++e->version;
        accepted = 1;
    }
    unlock(e);
    if (accepted) SetEvent(e->wake);
    return accepted;
}

b32 build_executor_poll(BuildExecutor* e, char* out, u32 capacity, b32* busy, b32* success) {
    if (!e || !try_lock(e)) return 0;
    if (busy) *busy = e->busy;
    if (success) *success = e->success;
    b32 changed = e->version != e->polled;
    if (changed && out && capacity) {
        u32 size = MIN(e->log_size, capacity - 1);
        memcpy(out, e->log + e->log_size - size, size);
        out[size] = 0;
    }
    e->polled = e->version;
    unlock(e);
    return changed;
}
