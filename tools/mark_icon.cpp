// mark_icon.cpp - build tool that writes the IDE's icon file: the app mark
// (ui_render_mark, the title bar's "J" square) at the sizes Windows asks an
// exe for. The build embeds it as the exe's icon resource, which Explorer,
// the Start menu shortcut and a taskbar button started from that shortcut
// show; the running window sets the same mark (win32_window_set_mark_icons).
//
// usage: jooballin_mark_icon OUTPUT.ico [FONT.ttf ...]
//
// The first font that loads draws the initial; without any, the UI fonts the
// IDE uses are tried in the Windows font directory (%SystemRoot%\Fonts).
#include <stdio.h>
#include <stdlib.h>

#include "base/arena.h"
#include "base/platform.h"
#include "render/font.h"
#include "render/ico.h"
#include "ui/ui.h"

static u8 g_memory[MB(32)];
static u8 g_scratch_memory[KB(64)];
static Ui g_ui;

static b32 load_font(Arena* arena, Arena* scratch, const char* path, Font* font) {
    ArenaMark mark = arena_mark(arena);
    String contents = str_make("", 0);
    if (platform_read_file(arena, scratch, str_cstr(path), &contents) &&
        font_init(font, contents.data, contents.len, 0)) {
        return 1;
    }
    arena_restore(mark);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: jooballin_mark_icon OUTPUT.ico [FONT.ttf ...]\n");
        return 2;
    }
    Arena arena;
    arena_init(&arena, g_memory, sizeof(g_memory), "mark icon");
    Arena scratch;
    arena_init(&scratch, g_scratch_memory, sizeof(g_scratch_memory), "mark icon scratch");
    Font font;
    memset(&font, 0, sizeof(font));
    b32 loaded = 0;
    for (int i = 2; i < argc && !loaded; ++i) loaded = load_font(&arena, &scratch, argv[i], &font);
    if (!loaded && argc == 2) {
        // The IDE's own choice of UI font (win32_main.cpp).
        static const char* const names[] = { "segoeui.ttf", "tahoma.ttf", "arial.ttf" };
        const char* root = getenv("SystemRoot");
        if (!root || !root[0]) root = "C:\\Windows";
        for (u32 i = 0; i < ARRAY_COUNT(names) && !loaded; ++i) {
            char path[1024];
            snprintf(path, sizeof(path), "%s\\Fonts\\%s", root, names[i]);
            loaded = load_font(&arena, &scratch, path, &font);
        }
    }
    if (!loaded) {
        fprintf(stderr, "jooballin_mark_icon: no usable TrueType font was found.\n");
        return 1;
    }

    // The colors of the title bar's mark (the same in both themes).
    ui_set_theme(&g_ui, 0);
    // Small icons at 100-250% scale, large icons, the jumbo view.
    static const u32 sizes[] = { 16, 20, 24, 32, 40, 48, 64, 256 };
    IcoImage images[ARRAY_COUNT(sizes)];
    memset(images, 0, sizeof(images));
    for (u32 i = 0; i < ARRAY_COUNT(sizes); ++i) {
        u32* pixels = ARENA_PUSH_ARRAY(&arena, u32, (u64)sizes[i] * sizes[i]);
        if (!pixels || !ui_render_mark(&font, sizes[i], g_ui.colors.accent, g_ui.colors.accent_text, pixels, &arena)) {
            fprintf(stderr, "jooballin_mark_icon: the %u pixel mark could not be drawn.\n", sizes[i]);
            return 1;
        }
        images[i].size = sizes[i];
        images[i].pixels = pixels;
    }
    String file = str_make("", 0);
    if (!ico_encode(images, ARRAY_COUNT(images), &arena, &file)) {
        fprintf(stderr, "jooballin_mark_icon: the icon file could not be made.\n");
        return 1;
    }

    // Written whole or not at all, so a failed run never leaves a damaged
    // icon behind for the resource compiler.
    char temp[4096];
    snprintf(temp, sizeof(temp), "%s.tmp", argv[1]);
    FILE* out = fopen(temp, "wb");
    b32 ok = out != 0;
    if (out) {
        ok = fwrite(file.data, 1, file.len, out) == file.len;
        ok = fclose(out) == 0 && ok;
    }
    remove(argv[1]);
    ok = ok && rename(temp, argv[1]) == 0;
    if (!ok) {
        remove(temp);
        fprintf(stderr, "jooballin_mark_icon: %s could not be written.\n", argv[1]);
        return 1;
    }
    return 0;
}
