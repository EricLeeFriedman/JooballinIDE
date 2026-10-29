// render_d3d11.h - the Direct3D 11 backend for draw lists (Windows only).
//
// One device draws every surface: window swap chains (the main window and,
// later, floating panels) and offscreen targets used by tests. All quads of a
// draw list go to the GPU in one dynamic instance buffer and are drawn with
// one instanced call per clip batch; the glyph atlas is a single R8 texture
// updated from the atlas's dirty rectangle, next to an RGBA texture for the
// atlas's image page.
//
// The renderer and its surface table live in an arena; GPU objects are
// created at startup (or when a surface is created) and never while drawing.
// When no hardware device is available, or when asked to, the renderer uses
// WARP (the Windows software rasterizer) so the app still runs over remote
// desktop and on machines without a GPU.
#pragma once

#include "render/draw.h"

#define RENDER_MAX_SURFACES 32
#define RENDER_MAX_LISTS 8

enum RenderResult {
    RENDER_OK = 0,
    RENDER_OCCLUDED,     // the window is not visible; stop drawing until it changes
    RENDER_DEVICE_LOST,  // call renderer_recover, then draw again
    RENDER_FAILED,
};

struct RendererInfo {
    b32  software;        // WARP or another software adapter
    u32  feature_level;   // e.g. 0xb000 for 11_0
    u32  vendor_id;
    char adapter[128];    // UTF-8 adapter description
};

struct Renderer;
struct RenderSurface;

// Returns null when no Direct3D 11 device (hardware or WARP) can be created.
// `max_quads` bounds the quads drawn per draw call; atlas_width/height and
// image_width/height must match the GlyphAtlas passed to renderer_draw (image
// sizes 0 for an atlas without an image page).
Renderer* renderer_create(Arena* arena, b32 force_software, u32 max_quads, u32 atlas_width, u32 atlas_height,
                          u32 image_width, u32 image_height);
void      renderer_destroy(Renderer* renderer);
const RendererInfo* renderer_info(const Renderer* renderer);

// `window` is an HWND. Returns null when the surface table is full or the
// swap chain cannot be created.
RenderSurface* renderer_create_window_surface(Renderer* renderer, void* window, u32 width, u32 height);
RenderSurface* renderer_create_offscreen_surface(Renderer* renderer, u32 width, u32 height);
void renderer_destroy_surface(Renderer* renderer, RenderSurface* surface);
RenderResult renderer_resize_surface(Renderer* renderer, RenderSurface* surface, u32 width, u32 height);
// Frame latency waitable object (a HANDLE) of a window surface, or null. Wait
// on it before building a frame to render with the freshest input.
void* renderer_surface_waitable(const RenderSurface* surface);
u32   renderer_surface_width(const RenderSurface* surface);
u32   renderer_surface_height(const RenderSurface* surface);

// Uploads the atlas's dirty rectangle (and clears it), draws the list over
// `clear_color` and, for window surfaces, presents (waiting for vertical
// blank when `vsync` is set).
RenderResult renderer_draw(Renderer* renderer, RenderSurface* surface, const DrawList* list,
                           GlyphAtlas* atlas, u32 clear_color, b32 vsync);
// Draws several lists in order (for example the UI's base, popup and overlay
// layers), as if they were one list. At most RENDER_MAX_LISTS lists and
// max_quads quads in total are drawn.
RenderResult renderer_draw_lists(Renderer* renderer, RenderSurface* surface, const DrawList* const* lists,
                                 u32 list_count, GlyphAtlas* atlas, u32 clear_color, b32 vsync);
// Copies an offscreen surface into `pixels` (width * height RGBA8 values).
b32 renderer_read_pixels(Renderer* renderer, RenderSurface* surface, u32* pixels);
// Recreates the device and every surface after RENDER_DEVICE_LOST. The whole
// atlas is uploaded again on the next draw.
b32 renderer_recover(Renderer* renderer);
