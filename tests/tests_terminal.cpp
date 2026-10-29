// tests_terminal.cpp - tests of the terminal screen and the shell runner.
#include "tests.h"

// ---------------------------------------------------------------------------
// The terminal.

// The text of screen row `row` (trailing spaces dropped).
static String test_row(const TerminalScreen* s, u32 row, char* buffer, u32 capacity) {
    u32 n = terminal_line_text(s, terminal_scrollback_count(s) + row, 0, s->columns, buffer, capacity);
    while (n && buffer[n - 1] == ' ') --n;
    return str_make(buffer, n);
}

static void test_feed(TerminalScreen* s, const char* text) {
    terminal_screen_feed(s, text, (u32)strlen(text));
}

static b32 test_screen_valid(const TerminalScreen* s) {
    return s->columns >= 1 && s->columns <= s->max_columns && s->rows >= 1 && s->rows <= s->max_rows &&
           s->cursor.x < s->columns && s->cursor.y < s->rows && s->line_count >= s->rows &&
           s->line_count <= s->line_capacity && s->line_first < s->line_capacity && s->scroll_top <= s->scroll_bottom &&
           s->scroll_bottom < s->rows && s->answer_length <= TERMINAL_ANSWER_CAPACITY;
}

static void test_terminal_screen_text(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 5));
    CHECK(s.columns == 20 && s.rows == 5 && terminal_scrollback_count(&s) == 0);
    char line[256];
    // Text, carriage returns and line feeds.
    test_feed(&s, "hello\r\nworld");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "hello");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "world");
    CHECK(s.cursor.x == 5 && s.cursor.y == 1);
    // Backspace and tabs.
    test_feed(&s, "\b\bLD\r\n\tx");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "worLD");
    CHECK(s.cursor.x == 9 && s.cursor.y == 2);
    // Lines wrap at the right edge; the wrapped line says so.
    test_feed(&s, "\r\n0123456789abcdefghijKL");
    u8 flags = 0;
    CHECK_STR(test_row(&s, 3, line, sizeof(line)), "0123456789abcdefghij");
    CHECK(terminal_line(&s, 3, &flags) && (flags & TERMINAL_LINE_WRAPPED));
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "KL");
    // The screen scrolls; lines leaving the top go to the scrollback.
    test_feed(&s, "\r\nnext");
    CHECK(terminal_scrollback_count(&s) == 1 && s.lines_pushed == 1);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "worLD");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "next");
    u32 n = terminal_line_text(&s, 0, 0, 5, line, sizeof(line));
    CHECK(str_make(line, n) == STR("hello"));
    // The scrollback keeps its newest lines: the oldest go when it is full.
    for (u32 i = 0; i < 30; ++i) test_feed(&s, "\r\nmore");
    CHECK(terminal_scrollback_count(&s) == 8 + 10 - 5 && s.lines_dropped > 0 && test_screen_valid(&s));
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "more");
    // Without autowrap the last column is overwritten.
    terminal_screen_reset(&s);
    test_feed(&s, "\x1b[?7l0123456789abcdefghijKL");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "0123456789abcdefghiL");
    CHECK(s.cursor.y == 0 && terminal_scrollback_count(&s) == 0);
    // Titles and other strings are skipped, with either terminator.
    terminal_screen_reset(&s);
    test_feed(&s, "\x1b]0;a title\x07one\x1b]2;another\x1b\\two\x1bP1$r\x1b\\");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "onetwo");
}

static void test_terminal_screen_editing(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 10, 5));
    char line[256];
    for (u32 i = 0; i < 5; ++i) {
        char text[32];
        snprintf(text, sizeof(text), "%sline%u", i ? "\r\n" : "", i);
        test_feed(&s, text);
    }
    // Cursor positions are 1-based and clamped to the screen.
    test_feed(&s, "\x1b[2;3H");
    CHECK(s.cursor.x == 2 && s.cursor.y == 1);
    test_feed(&s, "\x1b[999;999H");
    CHECK(s.cursor.x == 9 && s.cursor.y == 4);
    test_feed(&s, "\x1b[H\x1b[2B\x1b[3C");
    CHECK(s.cursor.x == 3 && s.cursor.y == 2);
    test_feed(&s, "\x1b[9A\x1b[99D");
    CHECK(s.cursor.x == 0 && s.cursor.y == 0);
    test_feed(&s, "\x1b[5G\x1b[3d");
    CHECK(s.cursor.x == 4 && s.cursor.y == 2);
    // Erasing in the line: to the end, to the start, characters.
    test_feed(&s, "\x1b[3;3H\x1b[K");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "li");
    test_feed(&s, "\x1b[2;3H\x1b[1K");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "   e1");
    test_feed(&s, "\x1b[4;1H\x1b[2X");
    CHECK_STR(test_row(&s, 3, line, sizeof(line)), "  ne3");
    // Deleting and inserting characters.
    test_feed(&s, "\x1b[5;1H\x1b[2P");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "ne4");
    test_feed(&s, "\x1b[2@XY");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "XYne4");
    // Inserting and deleting lines.
    test_feed(&s, "\x1b[1;1H\x1b[L");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "line0");
    test_feed(&s, "\x1b[M");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "line0");
    CHECK(terminal_scrollback_count(&s) == 0);
    // Erasing the display below the cursor, then all of it.
    test_feed(&s, "\x1b[3;1H\x1b[J");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "   e1");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "");
    test_feed(&s, "\x1b[2J");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
    // A scroll region scrolls only its rows and keeps nothing.
    terminal_screen_reset(&s);
    test_feed(&s, "top\r\na\r\nb\r\nc\r\nbottom\x1b[2;4r\x1b[4;1H\nd");
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "top");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "b");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "c");
    CHECK_STR(test_row(&s, 3, line, sizeof(line)), "d");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "bottom");
    CHECK(terminal_scrollback_count(&s) == 0);
    // Reverse index at the top of the region scrolls it down.
    test_feed(&s, "\x1b[2;1H\x1bM");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "b");
    CHECK_STR(test_row(&s, 4, line, sizeof(line)), "bottom");
    // Saving and restoring the cursor.
    test_feed(&s, "\x1b[r\x1b[3;4H\x1b" "7\x1b[H\x1b" "8");
    CHECK(s.cursor.x == 3 && s.cursor.y == 2);
    test_feed(&s, "\x1b[5;2H\x1b[s\x1b[H\x1b[u");
    CHECK(s.cursor.x == 1 && s.cursor.y == 4);
    // Erasing the scrollback.
    for (u32 i = 0; i < 7; ++i) test_feed(&s, "\r\nx");
    CHECK(terminal_scrollback_count(&s) > 0);
    test_feed(&s, "\x1b[3J");
    CHECK(terminal_scrollback_count(&s) == 0 && test_screen_valid(&s));
}

static void test_terminal_screen_colors_and_text(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 5));
    // SGR: 16 colors, attributes, reset.
    test_feed(&s, "\x1b[31;1mR\x1b[0mD\x1b[4;7;94;42mU\x1b[22;24;27;39;49mN");
    const TerminalCell* row = terminal_row(&s, 0);
    CHECK((row[0].ch & TERMINAL_CODE_POINT_MASK) == 'R' && row[0].fg == 1 + 1 && (row[0].ch & TERMINAL_BOLD));
    CHECK(row[1].fg == TERMINAL_COLOR_DEFAULT && !(row[1].ch & TERMINAL_ATTRIBUTE_MASK));
    CHECK(row[2].fg == 1 + 12 && row[2].bg == 1 + 2 && (row[2].ch & TERMINAL_UNDERLINE) && (row[2].ch & TERMINAL_INVERSE));
    CHECK(row[3].fg == TERMINAL_COLOR_DEFAULT && row[3].bg == TERMINAL_COLOR_DEFAULT && !(row[3].ch & TERMINAL_ATTRIBUTE_MASK));
    // 256 colors and 24-bit colors (with ';' or ':').
    test_feed(&s, "\x1b[38;5;200mA\x1b[48;2;255;0;128mB\x1b[38:2:10:20:30mC\x1b[m");
    CHECK(row[4].fg == 1 + 200);
    u32 palette[16];
    for (u32 i = 0; i < 16; ++i) palette[i] = i;
    u32 rgba = terminal_color_rgba(row[5].bg, palette);
    CHECK((rgba & 0xFF) == 255 && ((rgba >> 8) & 0xFF) == 0 && ((rgba >> 16) & 0xFF) >= 120 && ((rgba >> 16) & 0xFF) <= 135);
    CHECK((row[6].fg & TERMINAL_COLOR_RGB) != 0);
    CHECK(terminal_color_rgba(1 + 3, palette) == 3 && terminal_color_rgba(1 + 16, palette) == DRAW_RGBA(0, 0, 0, 255));
    CHECK(terminal_color_rgba(1 + 231, palette) == DRAW_RGBA(255, 255, 255, 255));
    CHECK(terminal_color_rgba(1 + 232, palette) == DRAW_RGBA(8, 8, 8, 255));
    // Erasing fills with the current background.
    test_feed(&s, "\r\n\x1b[44m\x1b[K\x1b[m");
    CHECK(terminal_row(&s, 1)[10].bg == 1 + 4);
    // UTF-8, also split between feeds; invalid bytes show U+FFFD.
    terminal_screen_reset(&s);
    test_feed(&s, "caf\xC3");
    test_feed(&s, "\xA9 \xFF!");
    char line[256];
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "caf\xC3\xA9 \xEF\xBF\xBD!");
    // Overlong forms and surrogates are invalid too.
    test_feed(&s, "\r\n\xC0\xAF\xE0\x80\xAF\xED\xA0\x80.");
    String bad = test_row(&s, 1, line, sizeof(line));
    CHECK(bad.len > 0 && bad.data[bad.len - 1] == '.' && str_find(bad, STR("/"), 0) == INVALID_INDEX);
    // Wide characters take two cells; combining marks none.
    terminal_screen_reset(&s);
    test_feed(&s, "a\xE4\xB8\xAD" "b" "e\xCC\x81");
    row = terminal_row(&s, 0);
    CHECK((row[1].ch & TERMINAL_WIDE) && (row[2].ch & TERMINAL_WIDE_TAIL) && (row[3].ch & TERMINAL_CODE_POINT_MASK) == 'b');
    CHECK(s.cursor.x == 5);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "a\xE4\xB8\xAD" "be");
    CHECK(terminal_char_width('a') == 1 && terminal_char_width(0x4E2D) == 2 && terminal_char_width(0x301) == 0 &&
          terminal_char_width(0x1F600) == 2 && terminal_char_width(0xE9) == 1);
    // Overwriting half of a wide character clears the other half.
    test_feed(&s, "\x1b[1;3Hx");
    CHECK((terminal_row(&s, 0)[1].ch & TERMINAL_CODE_POINT_MASK) == 0 && (terminal_row(&s, 0)[2].ch & TERMINAL_CODE_POINT_MASK) == 'x');
    // A wide character that does not fit the line wraps whole.
    test_feed(&s, "\x1b[1;20H\xE4\xB8\xAD");
    CHECK((terminal_row(&s, 1)[0].ch & TERMINAL_WIDE) && s.cursor.y == 1 && s.cursor.x == 2);
}

static void test_terminal_screen_modes(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 5));
    char line[256];
    // The alternate screen: cleared, without scrollback, and the main
    // screen and its cursor come back.
    test_feed(&s, "main\r\nscreen");
    test_feed(&s, "\x1b[?1049h");
    CHECK(s.alternate && terminal_scrollback_count(&s) == 0);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
    test_feed(&s, "\x1b[Halt\r\n\r\n\r\n\r\n\r\n\r\n");
    CHECK(terminal_scrollback_count(&s) == 0);
    test_feed(&s, "\x1b[?1049l");
    CHECK(!s.alternate && s.cursor.x == 6 && s.cursor.y == 1);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "main");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "screen");
    // Private modes.
    test_feed(&s, "\x1b[?25l\x1b[?1h\x1b[?2004h");
    CHECK((s.modes & TERMINAL_MODE_HIDE_CURSOR) && (s.modes & TERMINAL_MODE_CURSOR_KEYS) &&
          (s.modes & TERMINAL_MODE_BRACKETED_PASTE));
    test_feed(&s, "\x1b[?25h\x1b[?1l\x1b[?2004l");
    CHECK(!(s.modes & (TERMINAL_MODE_HIDE_CURSOR | TERMINAL_MODE_CURSOR_KEYS | TERMINAL_MODE_BRACKETED_PASTE)));
    // Queries are answered for the program.
    test_feed(&s, "\x1b[2;3H\x1b[6n\x1b[5n\x1b[c");
    CHECK(str_make(s.answer, s.answer_length) == STR("\x1b[2;3R\x1b[0n\x1b[?1;2c"));
    s.answer_length = 0;
    // Answers that do not fit are dropped, not overflowed.
    for (u32 i = 0; i < 100; ++i) test_feed(&s, "\x1b[6n");
    CHECK(s.answer_length <= TERMINAL_ANSWER_CAPACITY && s.answer_length > 0);
    s.answer_length = 0;
    // A full reset.
    test_feed(&s, "\x1b" "c");
    CHECK(s.cursor.x == 0 && s.cursor.y == 0 && s.modes == 0);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "");
}

static void test_terminal_screen_resize(void) {
    static u8 block[MB(1)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 40, 10, 8, 20, 6));
    char line[256];
    test_feed(&s, "one\r\ntwo\r\nthree\r\nfour");
    // Lower: lines below the cursor go first, then lines above it move into
    // the scrollback; the cursor stays on its line.
    terminal_screen_resize(&s, 20, 4);
    CHECK(s.rows == 4 && s.cursor.y == 3 && terminal_scrollback_count(&s) == 0);
    terminal_screen_resize(&s, 20, 2);
    CHECK(s.cursor.y == 1 && terminal_scrollback_count(&s) == 2 && s.lines_pushed == 2);
    CHECK_STR(test_row(&s, 0, line, sizeof(line)), "three");
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "four");
    // Higher: blank rows below.
    terminal_screen_resize(&s, 20, 5);
    CHECK(s.cursor.y == 1 && terminal_scrollback_count(&s) == 2);
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "four");
    CHECK_STR(test_row(&s, 2, line, sizeof(line)), "");
    // Narrower keeps the cells; the cursor stays on the screen.
    test_feed(&s, "\x1b[2;1H0123456789abcdefghij");
    terminal_screen_resize(&s, 8, 5);
    CHECK(s.columns == 8 && s.cursor.x == 7 && test_screen_valid(&s));
    terminal_screen_resize(&s, 20, 5);
    CHECK_STR(test_row(&s, 1, line, sizeof(line)), "0123456789abcdefghij");
    // Sizes are clamped to the capacity, and to at least one cell.
    terminal_screen_resize(&s, 1000, 1000);
    CHECK(s.columns == 40 && s.rows == 10 && test_screen_valid(&s));
    terminal_screen_resize(&s, 0, 0);
    CHECK(s.columns == 1 && s.rows == 1 && test_screen_valid(&s));
    // Resizing on the alternate screen keeps the main screen's cursor in range.
    terminal_screen_resize(&s, 20, 6);
    test_feed(&s, "\x1b[6;1Hbottom\x1b[?1049h");
    terminal_screen_resize(&s, 20, 3);
    test_feed(&s, "\x1b[?1049l");
    CHECK(!s.alternate && s.cursor.y < 3 && test_screen_valid(&s));
    CHECK_STR(test_row(&s, s.cursor.y, line, sizeof(line)), "bottom");
}

// Random bytes, escape sequences and resizes: the screen stays valid and
// nothing is read or written out of bounds.
static void test_terminal_screen_survives_garbage(void) {
    static u8 block[MB(2)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal");
    TerminalScreen s;
    CHECK(terminal_screen_init(&s, &arena, 64, 16, 32, 30, 10));
    static const char* const pieces[] = {
        "\x1b[", "\x1b]", "\x1bP", "\x1b[?", "\x1b[>", ";", ":", "9999999999", "m", "H", "J", "K", "L", "M", "P",
        "@", "X", "r", "S", "T", "h", "l", "1049", "47", "1047", "25", "6", "7", "\x1b" "7", "\x1b" "8", "\x1b" "c",
        "\x1bM", "\x1b" "D", "\r", "\n", "\b", "\t", "\x07", "\x18", "\xE4\xB8\xAD", "\xC3", "\xF0\x9F\x98\x80",
        "\xFF", "text", "38;2;", "48;5;", "n", "c", "6n", "\x1b\\",
    };
    u32 seed = 12345;
    b32 valid = 1;
    char chunk[64];
    for (u32 i = 0; i < 200000 && valid; ++i) {
        seed = seed * 1103515245u + 12345u;
        u32 pick = (seed >> 8) % (ARRAY_COUNT(pieces) + 8);
        if (pick < ARRAY_COUNT(pieces)) {
            test_feed(&s, pieces[pick]);
        } else {
            u32 n = 1 + (seed >> 20) % sizeof(chunk);
            for (u32 k = 0; k < n; ++k) {
                seed = seed * 1103515245u + 12345u;
                chunk[k] = (char)(seed >> 16);
            }
            terminal_screen_feed(&s, chunk, n);
        }
        if (i % 997 == 0) terminal_screen_resize(&s, 1 + (seed >> 4) % 80, 1 + (seed >> 12) % 20);
        s.answer_length = 0;
        valid = test_screen_valid(&s);
    }
    CHECK(valid);
    // Every line can be read back.
    char line[64 * 4];
    u32 total = terminal_scrollback_count(&s) + s.rows;
    for (u32 i = 0; i < total; ++i) terminal_line_text(&s, i, 0, s.max_columns, line, sizeof(line));
    CHECK(!terminal_line(&s, total, 0));
}

static void test_terminal_shell_command(void) {
    static u8 scratch_block[KB(64)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    char dir[160], file[220];
    snprintf(dir, sizeof(dir), "jooballin terminal test %llu", (unsigned long long)platform_ticks());
    CHECK(platform_create_directory(&scratch, str_cstr(dir), 0));
    String absolute = platform_absolute_path(&scratch, &scratch, str_cstr(dir));
    char command[1024];
#if defined(_WIN32)
    snprintf(file, sizeof(file), "%s\\pwsh.exe", dir);
    CHECK(terminal_shell_command(&scratch, STR("C:\\nowhere"), STR("D:\\Windows\\"), command, sizeof(command)));
    CHECK(strcmp(command, "D:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe -NoLogo") == 0);
    char list[600];
    snprintf(list, sizeof(list), "C:\\nowhere;\"%.*s\";C:\\other", (int)absolute.len, absolute.data);
#else
    snprintf(file, sizeof(file), "%s/pwsh", dir);
    CHECK(terminal_shell_command(&scratch, STR("/nowhere"), STR(""), command, sizeof(command)));
    CHECK(strcmp(command, "/bin/sh") == 0 || strcmp(command, "'/bin/sh'") == 0);
    char list[600];
    snprintf(list, sizeof(list), "/nowhere:%.*s:/other", (int)absolute.len, absolute.data);
#endif
    // PowerShell 7 on PATH comes first (quoted, since the folder has spaces).
    FILE* f = fopen(file, "wb");
    CHECK(f != 0);
    if (f) fclose(f);
    CHECK(terminal_shell_command(&scratch, str_cstr(list), STR(""), command, sizeof(command)));
    CHECK((command[0] == '"' || command[0] == '\'') && str_find(str_cstr(command), STR("pwsh"), 0) != INVALID_INDEX &&
          str_find(str_cstr(command), STR("terminal test"), 0) != INVALID_INDEX &&
          str_find(str_cstr(command), STR("-NoLogo"), 0) != INVALID_INDEX);
    // A command line that does not fit is refused.
    CHECK(!terminal_shell_command(&scratch, str_cstr(list), STR(""), command, 8));
    remove(file);
#if defined(_WIN32)
    _rmdir(dir);
#else
    rmdir(dir);
#endif
}

// Stands in for the shell: says where it runs, then answers each line typed
// ("size" prints the terminal's size, "exit" ends it with code 7).
int fake_shell(void) {
    char dir[2048];
#if defined(_WIN32)
    if (!_getcwd(dir, sizeof(dir))) dir[0] = 0;
#else
    if (!getcwd(dir, sizeof(dir))) dir[0] = 0;
#endif
    printf("fake shell in %s\n", dir);
    fflush(stdout);
    char line[1024];
    while (fgets(line, sizeof(line), stdin)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (strcmp(line, "exit") == 0) return 7;
        if (strcmp(line, "size") == 0) {
#if defined(_WIN32)
            printf("size ?\n");
#else
            struct winsize size;
            memset(&size, 0, sizeof(size));
            ioctl(0, TIOCGWINSZ, &size);
            printf("size %ux%u\n", (unsigned)size.ws_col, (unsigned)size.ws_row);
#endif
        } else {
            printf("you typed: %s\n", line);
        }
        fflush(stdout);
    }
    return 1;
}

struct TestTerminal {
    TerminalRunner runner;
    TerminalScreen screen;
    u32 session;
    u32 restarts;
    char chunk[KB(16)];
};

// Whether `text` is on the screen or its scrollback. A line and the next are
// searched together, so text that wrapped (a long path) is found too.
static b32 test_terminal_shows(const TerminalScreen* s, const char* text) {
    char lines[2048];
    u32 total = terminal_scrollback_count(s) + s->rows;
    for (u32 i = 0; i < total; ++i) {
        u32 n = terminal_line_text(s, i, 0, s->columns, lines, sizeof(lines) / 2);
        if (i + 1 < total) n += terminal_line_text(s, i + 1, 0, s->columns, lines + n, sizeof(lines) / 2);
        if (str_find(str_make(lines, n), str_cstr(text), 0) != INVALID_INDEX) return 1;
    }
    return 0;
}

static void test_terminal_drain(TestTerminal* t) {
    for (;;) {
        b32 restarted = 0;
        u32 n = terminal_runner_read(&t->runner, t->chunk, sizeof(t->chunk), &t->session, &restarted);
        if (restarted) {
            terminal_screen_reset(&t->screen);
            ++t->restarts;
        }
        if (n == 0) break;
        terminal_screen_feed(&t->screen, t->chunk, n);
        if (t->screen.answer_length) terminal_runner_write(&t->runner, t->screen.answer, t->screen.answer_length);
        t->screen.answer_length = 0;
    }
}

// Drains output until `text` shows (or 15 seconds pass).
static b32 test_terminal_wait(TestTerminal* t, const char* text) {
    for (u32 i = 0; i < 3000; ++i) {
        test_terminal_drain(t);
        if (test_terminal_shows(&t->screen, text)) return 1;
        platform_sleep_ms(5);
    }
    return 0;
}

// Drains output until session number `restarts` shows (or 15 seconds pass).
static b32 test_terminal_wait_restart(TestTerminal* t, u32 restarts) {
    for (u32 i = 0; i < 3000; ++i) {
        test_terminal_drain(t);
        if (t->restarts >= restarts) return t->restarts == restarts;
        platform_sleep_ms(5);
    }
    return 0;
}

static b32 test_terminal_wait_state(TestTerminal* t, u32 state) {
    for (u32 i = 0; i < 3000; ++i) {
        test_terminal_drain(t);
        if (terminal_runner_state(&t->runner) == state) return 1;
        platform_sleep_ms(5);
    }
    return 0;
}

static volatile u32 g_terminal_notified;

static void test_terminal_notify(void* user) {
    (void)user;
    atomic_add_u32(&g_terminal_notified, 1);
}

// The shell runs on a real pseudo terminal (ConPTY on Windows): it starts in
// the folder asked for, gets what is typed, sees the size, and its end, a
// restart and a failed start all show.
static void test_terminal_runner(void) {
    static TestTerminal t;
    static u8 block[MB(4)];
    Arena arena;
    arena_init(&arena, block, sizeof(block), "terminal runner");
    if (!terminal_runner_init(&t.runner, &arena, test_terminal_notify, 0) ||
        !terminal_screen_init(&t.screen, &arena, 120, 40, 100, 80, 24)) {
        CHECK(!"terminal init");
        return;
    }
    CHECK(terminal_runner_state(&t.runner) == TERMINAL_IDLE);
    static u8 scratch_block[KB(64)];
    Arena scratch;
    arena_init(&scratch, scratch_block, sizeof(scratch_block), "scratch");
    char command[4096];
    u32 length = 0;
    command[0] = 0;
    CHECK(platform_append_argument(command, &length, sizeof(command), g_self));
    CHECK(platform_append_argument(command, &length, sizeof(command), STR("--fake-shell")));
    String data = data_path(&scratch, "Sample");
    CHECK(terminal_runner_start(&t.runner, str_cstr(command), data, 80, 24));
    CHECK(test_terminal_wait(&t, "fake shell in") && test_terminal_shows(&t.screen, "Sample"));
    CHECK(t.restarts == 1 && terminal_runner_state(&t.runner) == TERMINAL_RUNNING && g_terminal_notified > 0);
    // Typed input arrives as lines (the terminal echoes them).
    CHECK(terminal_runner_write(&t.runner, "hello\r", 6));
    CHECK(test_terminal_wait(&t, "you typed: hello"));
#if !defined(_WIN32)
    terminal_runner_resize(&t.runner, 100, 30);
    CHECK(terminal_runner_write(&t.runner, "size\r", 5));
    CHECK(test_terminal_wait(&t, "size 100x30"));
#endif
    // Input that does not fit what waits is refused whole.
    static char big[TERMINAL_INPUT_RING + 1];
    CHECK(!terminal_runner_write(&t.runner, big, sizeof(big)));
    // The shell's end shows with its exit code.
    CHECK(terminal_runner_write(&t.runner, "exit\r", 5));
    CHECK(test_terminal_wait_state(&t, TERMINAL_EXITED) && t.runner.exit_code == 7);
    // Starting again gives a new session on a clean screen, in the IDE's
    // folder when none is given.
    CHECK(terminal_runner_start(&t.runner, str_cstr(command), STR(""), 80, 24));
    CHECK(test_terminal_wait_restart(&t, 2) && !test_terminal_shows(&t.screen, "you typed"));
    CHECK(test_terminal_wait(&t, "fake shell in"));
    CHECK(test_terminal_wait_state(&t, TERMINAL_RUNNING));
    // Starting while one runs ends that one first.
    CHECK(terminal_runner_start(&t.runner, str_cstr(command), data, 80, 24));
    CHECK(test_terminal_wait_restart(&t, 3) && test_terminal_wait(&t, "fake shell in"));
    CHECK(test_terminal_wait_state(&t, TERMINAL_RUNNING));
    CHECK(terminal_runner_write(&t.runner, "again\r", 6));
    CHECK(test_terminal_wait(&t, "you typed: again"));
    CHECK(terminal_runner_write(&t.runner, "exit\r", 5));
    CHECK(test_terminal_wait_state(&t, TERMINAL_EXITED) && t.runner.exit_code == 7);
#if defined(_WIN32)
    // A program that cannot start says so.
    CHECK(terminal_runner_start(&t.runner, STR("C:\\definitely\\missing\\shell.exe"), STR(""), 80, 24));
    CHECK(test_terminal_wait_restart(&t, 4));
    CHECK(test_terminal_wait_state(&t, TERMINAL_FAILED) && test_terminal_wait(&t, "Unable to start"));
#else
    // The shell that runs the command line reports what is missing.
    CHECK(terminal_runner_start(&t.runner, STR("/definitely/missing/shell"), STR(""), 80, 24));
    CHECK(test_terminal_wait_restart(&t, 4));
    CHECK(test_terminal_wait_state(&t, TERMINAL_EXITED) && t.runner.exit_code == 127);
#endif
    // A command line too long for the runner is refused.
    static char long_command[TERMINAL_COMMAND_CAPACITY + 1];
    memset(long_command, 'x', TERMINAL_COMMAND_CAPACITY);
    CHECK(!terminal_runner_start(&t.runner, str_make(long_command, TERMINAL_COMMAND_CAPACITY), STR(""), 80, 24));
}

void run_terminal_tests(void) {
    test_terminal_screen_text();
    test_terminal_screen_editing();
    test_terminal_screen_colors_and_text();
    test_terminal_screen_modes();
    test_terminal_screen_resize();
    test_terminal_screen_survives_garbage();
    test_terminal_shell_command();
    test_terminal_runner();
}
