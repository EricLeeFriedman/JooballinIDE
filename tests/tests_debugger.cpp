// tests_debugger.cpp - tests of the raddbg debugger connection.
#include "tests.h"

int fake_raddbg(int argc, char** argv) {
    if (argc < 4 || strcmp(argv[2], "--auto_run") != 0) return 4;
    int code = fake_program(argc - 3, argv + 3);
    if (code != 0) return code;
    for (u32 i = 0; i < 300; ++i) platform_sleep_ms(100);
    return 0;
}

// raddbg's text commands, and the framing its later builds put around them.
static void test_debugger_packets(void) {
    char text[DEBUGGER_TEXT_CAPACITY];
    u32 size = debugger_location_text(text, sizeof(text), STR("find_code_location"),
                                      STR("C:\\Game Dir\\Source\\Main.cpp"), 42, 7);
    CHECK(str_make(text, size) == STR("find_code_location C:\\Game Dir\\Source\\Main.cpp:42:7"));
    // Breakpoints take a line without a column; lines are 1-based.
    size = debugger_location_text(text, sizeof(text), STR("toggle_breakpoint"), STR("/src/a.c"), 9, 0);
    CHECK(str_make(text, size) == STR("toggle_breakpoint /src/a.c:9"));
    size = debugger_location_text(text, sizeof(text), STR("find_code_location"), STR("/src/a.c"), 0, 1);
    CHECK(str_make(text, size) == STR("find_code_location /src/a.c:1:1"));
    // raddbg splits commands at ';' and words at spaces: such paths are not sent.
    String verb = STR("find_code_location");
    CHECK(debugger_location_text(text, sizeof(text), verb, STR("C:\\a;b\\c.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR("C:\\a  b\\c.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR("C:\\a\nb.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR(" C:\\a.cpp"), 1, 1) == 0);
    CHECK(debugger_location_text(text, sizeof(text), verb, STR(""), 1, 1) == 0);
    CHECK(debugger_location_text(text, 24, verb, STR("C:\\a.cpp"), 1, 1) == 0);   // does not fit

    char packet[DEBUGGER_PACKET_CAPACITY];
    String command = STR("find_code_location C:\\a.cpp:3:1");
    size = debugger_packet(packet, sizeof(packet), command);
    CHECK(size == DEBUGGER_IPC_HEADER + command.len);
    static const u8 header[] = { 0x00, 0x63, 0x72, 0x72 };   // 0x72726300, little endian
    CHECK(memcmp(packet, header, 4) == 0);
    u64 length = 0;
    CHECK(debugger_packet_header(packet, size, &length) && length == command.len);
    CHECK(str_make(packet + DEBUGGER_IPC_HEADER, size - DEBUGGER_IPC_HEADER) == command);
    CHECK(debugger_packet(packet, 20, command) == 0);
    CHECK(!debugger_packet_header("find_code_location C:", 21, &length));   // bare text is not framed
    CHECK(!debugger_packet_header(packet, 11, &length));

    // raddbg's own sender: `debugger --ipc <text>`, the text one argument.
    char line[512], expected[512];
    u32 n = 0, e = 0;
    CHECK(debugger_ipc_command_line(line, &n, sizeof(line), STR("raddbg"), STR("toggle_breakpoint C:\\a b\\c.cpp:4")));
    strcpy(expected, "raddbg");
    e = (u32)strlen(expected);
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("--ipc")));
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("toggle_breakpoint C:\\a b\\c.cpp:4")));
    CHECK(str_make(line, n) == str_make(expected, e));
    CHECK(!debugger_ipc_command_line(line, &n, 16, STR("raddbg"), STR("toggle_breakpoint C:\\a.cpp:4")));

    // The debugger's command line: the prefix as given, --auto_run, the
    // program (quoted as the platform quotes) and its arguments as given.
    n = 0;
    CHECK(debugger_command_line(line, &n, sizeof(line), STR("\"C:\\Tools\\raddbg.exe\""), STR("C:\\Game Dir\\Game.exe"),
                                STR("-log \"a b\"")));
    strcpy(expected, "\"C:\\Tools\\raddbg.exe\"");
    e = (u32)strlen(expected);
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("--auto_run")));
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("C:\\Game Dir\\Game.exe")));
    CHECK(str_starts_with(str_make(line, n), str_make(expected, e)) &&
          str_make(line + e, n - e) == STR(" -log \"a b\""));
    n = 0;
    CHECK(debugger_command_line(line, &n, sizeof(line), STR("raddbg"), STR("Game.exe"), STR("")));
    strcpy(expected, "raddbg");
    e = (u32)strlen(expected);
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("--auto_run")));
    CHECK(platform_append_argument(expected, &e, sizeof(expected), STR("Game.exe")));
    CHECK(str_make(line, n) == str_make(expected, e));   // no arguments, nothing after the program
    CHECK(!debugger_command_line(line, &n, 24, STR("raddbg"), STR("Game.exe"), STR("arguments")));
}

// raddbg is looked for next to the IDE, then on PATH.
static void test_debugger_find(void) {
    char root[160], a[200], b[200], exe_a[260], exe_b[260];
    snprintf(root, sizeof(root), "jooballin debugger test %llu", (unsigned long long)platform_ticks());
    snprintf(a, sizeof(a), "%s/ide", root);
    snprintf(b, sizeof(b), "%s/tools dir", root);
    CHECK(test_make_directory(root) && test_make_directory(a) && test_make_directory(b));
    String name = debugger_executable_name();
    snprintf(exe_a, sizeof(exe_a), "%s/%.*s", a, (int)name.len, name.data);
    snprintf(exe_b, sizeof(exe_b), "%s/%.*s", b, (int)name.len, name.data);
    static u8 block[KB(64)], scratch_block[KB(64)];
    Arena arena, scratch;
    arena_init(&arena, block, sizeof(block), "find");
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    String abs_a = platform_absolute_path(&arena, &scratch, str_cstr(a));
    String abs_b = platform_absolute_path(&arena, &scratch, str_cstr(b));
#if defined(_WIN32)
    const char* sep = ";";
#else
    const char* sep = ":";
#endif
    // A PATH with an empty entry, a missing directory and a quoted one.
    char path_list[1200];
    snprintf(path_list, sizeof(path_list), "%s%snowhere%s\"%.*s\"", sep, sep, sep, (int)abs_b.len, abs_b.data);
    String found = str_make("", 0);
    CHECK(!debugger_find(&arena, &scratch, abs_a, str_cstr(path_list), &found));
    CHECK(test_write_file(exe_b, "x"));
    CHECK(debugger_find(&arena, &scratch, abs_a, str_cstr(path_list), &found));
    CHECK(str_starts_with(found, abs_b) && str_ends_with_nocase(found, name));
    // Next to the IDE wins over PATH.
    CHECK(test_write_file(exe_a, "x"));
    CHECK(debugger_find(&arena, &scratch, abs_a, str_cstr(path_list), &found));
    CHECK(str_starts_with(found, abs_a) && str_ends_with_nocase(found, name));
    CHECK(remove(exe_a) == 0 && remove(exe_b) == 0);
    test_remove_directory(a);
    test_remove_directory(b);
    test_remove_directory(root);
}

// Takes one command from a connection like a raddbg would: v0.9.29
// (`framed` 0) runs the bare text and answers "done"; later builds
// (`framed` 1) run only a framed packet and answer framed, dropping bare
// text. Returns 1 with the command run (empty when it was dropped). The
// connection stays open: raddbg never closes it.
static b32 test_raddbg_serve(PlatformSocket* c, b32 framed, char* text, u32 capacity, u32* length) {
    *length = 0;
    char data[DEBUGGER_PACKET_CAPACITY];
    u32 got = 0;
    for (u32 i = 0; i < 100 && got < sizeof(data); ++i) {
        b32 closed = 0;
        u32 n = platform_socket_receive(c, data + got, (u32)sizeof(data) - got, 50, &closed);
        got += n;
        u64 size = 0;
        if (debugger_packet_header(data, got, &size) && got >= DEBUGGER_IPC_HEADER + size) break;
        if (closed) return 0;
        if (got && n == 0) break;
    }
    if (!got) return 0;
    u64 size = 0;
    b32 is_framed = debugger_packet_header(data, got, &size);
    String command = str_make("", 0);
    if (is_framed && framed) command = str_make(data + DEBUGGER_IPC_HEADER, (u32)MIN(size, (u64)got - DEBUGGER_IPC_HEADER));
    if (!is_framed && !framed) command = str_make(data, got);
    *length = MIN(command.len, capacity - 1);
    memcpy(text, command.data, *length);
    text[*length] = 0;
    if (framed) {
        char reply[DEBUGGER_PACKET_CAPACITY];
        u32 n = debugger_packet(reply, sizeof(reply), str_make("", 0));
        platform_socket_send(c, reply, n);
    } else {
        platform_socket_send(c, "done", 4);
    }
    return 1;
}

// raddbg runs nothing sent after a connection to it closed, so a session
// must not open another one: none is waiting.
static b32 test_raddbg_no_new_connection(PlatformSocket* listener) {
    PlatformSocket extra;
    if (!platform_socket_accept(listener, &extra, 100)) return 1;
    platform_socket_close(&extra);
    return 0;
}

// Waits for the sync to close the session's connection.
static b32 test_raddbg_hung_up(PlatformSocket* c) {
    for (u32 i = 0; i < 100; ++i) {
        char data[64];
        b32 closed = 0;
        platform_socket_receive(c, data, sizeof(data), 50, &closed);
        if (closed) return 1;
    }
    return 0;
}

static void test_sync_wait(DebuggerSync* sync) {
    for (u32 i = 0; i < 500; ++i) {
        if (atomic_load_u32(&sync->delivered) == atomic_load_u32(&sync->posted) &&
            atomic_load_u32(&sync->toggles_delivered) == atomic_load_u32(&sync->toggles_posted)) {
            return;
        }
        platform_sleep_ms(10);
    }
    CHECK(!"sync delivered");
}

// Stands in for `raddbg --ipc`: `--fake-raddbg-sender LOG --ipc TEXT...`
// appends the text to LOG.
int fake_raddbg_sender(int argc, char** argv) {
    if (argc < 5 || strcmp(argv[3], "--ipc") != 0) return 4;
    FILE* f = fopen(argv[2], "ab");
    if (!f) return 3;
    for (int i = 4; i < argc; ++i) fprintf(f, i > 4 ? " %s" : "%s", argv[i]);
    fputc('\n', f);
    fclose(f);
    return 0;
}

// The sync thread delivers the newest location and every breakpoint toggle
// in whatever way the running raddbg takes them.
static void test_debugger_sync(void) {
    PlatformSocket listener;
    u16 port = 0;
    if (!platform_socket_listen_local(&listener, 0, &port)) {
        CHECK(!"listen");
        return;
    }
    static DebuggerSync sync;
    if (!debugger_sync_init(&sync, port)) {
        CHECK(!"sync init");
        platform_socket_close(&listener);
        return;
    }
    char text[DEBUGGER_PACKET_CAPACITY];
    u32 length = 0;
    PlatformSocket c;
    // Nothing is sent before a debugger runs.
    CHECK(!debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 3, 1));
    CHECK(!debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 3));

    // raddbg v0.9.29 takes bare text, every command of the session over one
    // connection.
    debugger_sync_enable(&sync, 1, STR("raddbg"));
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 3, 1));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\a.cpp:3:1"));
    test_sync_wait(&sync);
    CHECK(sync.transport == DEBUGGER_TRANSPORT_TEXT);
    // The same location again is not sent; a toggle goes before a newer location.
    CHECK(!debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 3, 1));
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 12));
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\b.cpp"), 7));
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 90, 1));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\a.cpp:12"));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\b.cpp:7"));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\a.cpp:90:1"));
    test_sync_wait(&sync);
    CHECK(test_raddbg_no_new_connection(&listener));
    CHECK(atomic_load_u32(&sync.connections) == 1);
    // The connection ends with the session.
    debugger_sync_enable(&sync, 0, STR(""));
    CHECK(!debugger_sync_post(&sync, STR("C:\\src\\b.cpp"), 1, 1));
    CHECK(test_raddbg_hung_up(&c));
    platform_socket_close(&c);

    // A later raddbg drops bare text and answers framed: the session sends
    // framed packets from then on (on the same connection), and shows the
    // current location again.
    debugger_sync_enable(&sync, 1, STR("raddbg"));
    CHECK(sync.transport == DEBUGGER_TRANSPORT_UNKNOWN);
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\a.cpp"), 90, 1));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(length == 0);   // the bare text, dropped
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\a.cpp:90:1"));
    test_sync_wait(&sync);
    CHECK(sync.transport == DEBUGGER_TRANSPORT_FRAMED);
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 90));
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\a.cpp:90"));
    test_sync_wait(&sync);
    CHECK(test_raddbg_no_new_connection(&listener));
    CHECK(atomic_load_u32(&sync.connections) == 2);
    // A raddbg that closed the connection (it went away) gets a new one,
    // and the command is not lost.
    platform_socket_close(&c);
    CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\src\\a.cpp"), 91));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 1, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("toggle_breakpoint C:\\src\\a.cpp:91"));
    test_sync_wait(&sync);
    debugger_sync_enable(&sync, 0, STR(""));
    debugger_sync_shutdown(&sync);
    platform_socket_close(&c);
    platform_socket_close(&listener);

    // Without a debugger listening the location is retried, not lost...
    PlatformSocket probe;
    CHECK(platform_socket_listen_local(&probe, 0, &port));
    platform_socket_close(&probe);   // a free port nothing listens on
    CHECK(debugger_sync_init(&sync, port));
    sync.sender_after_ms = 60000;
    debugger_sync_enable(&sync, 1, STR("raddbg"));
    CHECK(debugger_sync_post(&sync, STR("C:\\src\\c.cpp"), 5, 2));
    for (u32 i = 0; i < 500 && atomic_load_u32(&sync.failures) == 0; ++i) platform_sleep_ms(10);
    CHECK(atomic_load_u32(&sync.failures) > 0 && atomic_load_u32(&sync.delivered) == 0);
    // ...until raddbg starts listening.
    CHECK(platform_socket_listen_local(&listener, port, 0));
    CHECK(platform_socket_accept(&listener, &c, 8000));
    CHECK(test_raddbg_serve(&c, 0, text, sizeof(text), &length));
    CHECK(str_make(text, length) == STR("find_code_location C:\\src\\c.cpp:5:2"));
    test_sync_wait(&sync);
    debugger_sync_enable(&sync, 0, STR(""));
    platform_socket_close(&c);
    platform_socket_close(&listener);

    // A raddbg without the port (v0.9.28 and older) gets the commands
    // through its own `raddbg --ipc`.
    if (g_self.len) {
        char log[128];
        snprintf(log, sizeof(log), "jooballin ipc log %llu.txt", (unsigned long long)platform_ticks());
        char prefix[1024];
        u32 n = 0;
        CHECK(platform_append_argument(prefix, &n, sizeof(prefix), g_self));
        CHECK(platform_append_argument(prefix, &n, sizeof(prefix), STR("--fake-raddbg-sender")));
        CHECK(platform_append_argument(prefix, &n, sizeof(prefix), str_cstr(log)));
        sync.sender_after_ms = 0;
        debugger_sync_enable(&sync, 1, str_make(prefix, n));
        CHECK(debugger_sync_toggle_breakpoint(&sync, STR("C:\\my src\\d.cpp"), 8));
        CHECK(debugger_sync_post(&sync, STR("C:\\my src\\d.cpp"), 8, 3));
        test_sync_wait(&sync);
        CHECK(sync.transport == DEBUGGER_TRANSPORT_SENDER);
        static u8 block[KB(16)], scratch_block[KB(16)];
        Arena arena, scratch;
        arena_init(&arena, block, sizeof(block), "log");
        arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
        String contents = str_make("", 0);
        CHECK(platform_read_file(&arena, &scratch, str_cstr(log), &contents));
        CHECK(contents == STR("toggle_breakpoint C:\\my src\\d.cpp:8\nfind_code_location C:\\my src\\d.cpp:8:3\n"));
        platform_delete_file(&scratch, str_cstr(log));
        debugger_sync_enable(&sync, 0, STR(""));
    }
    debugger_sync_shutdown(&sync);
}

void run_debugger_tests(void) {
    test_debugger_packets();
    test_debugger_find();
    test_debugger_sync();
}
