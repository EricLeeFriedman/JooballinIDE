// render_d3d11.cpp - Direct3D 11 implementation of the draw list renderer.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>

#include "render/render_d3d11.h"

// Shader bytecode compiled from shaders/ui.hlsl by fxc at build time.
#include "ui_vs.h"
#include "ui_ps.h"

#define RENDER_RELEASE(object)        \
    do {                              \
        if (object) {                 \
            (object)->Release();      \
            (object) = 0;             \
        }                             \
    } while (0)

struct RenderSurface {
    b32 used;
    b32 offscreen;
    HWND window;
    u32 width;
    u32 height;
    IDXGISwapChain1* swap_chain;
    UINT swap_flags;
    HANDLE waitable;
    ID3D11Texture2D* texture;   // offscreen target
    ID3D11Texture2D* staging;   // offscreen read back
    ID3D11RenderTargetView* target;
};

struct RenderConstants {
    f32 viewport[4];
    f32 text[4];
};

struct Renderer {
    b32 force_software;
    u32 max_quads;
    u32 atlas_width;
    u32 atlas_height;
    u32 image_width;      // 0 when the atlas has no image page
    u32 image_height;
    b32 atlas_full_upload;
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    IDXGIFactory2* factory;
    ID3D11VertexShader* vertex_shader;
    ID3D11PixelShader* pixel_shader;
    ID3D11InputLayout* layout;
    ID3D11Buffer* instances;
    ID3D11Buffer* constants;
    ID3D11BlendState* blend;
    ID3D11RasterizerState* raster;
    ID3D11Texture2D* atlas;
    ID3D11ShaderResourceView* atlas_view;
    ID3D11Texture2D* images;
    ID3D11ShaderResourceView* images_view;
    RendererInfo info;
    RenderSurface surfaces[RENDER_MAX_SURFACES];
};

static b32 render_device_lost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// ---------------------------------------------------------------------------
// Device.

static void renderer_release_device(Renderer* r) {
    if (r->context) {
        r->context->ClearState();
        r->context->Flush();
    }
    RENDER_RELEASE(r->images_view);
    RENDER_RELEASE(r->images);
    RENDER_RELEASE(r->atlas_view);
    RENDER_RELEASE(r->atlas);
    RENDER_RELEASE(r->raster);
    RENDER_RELEASE(r->blend);
    RENDER_RELEASE(r->constants);
    RENDER_RELEASE(r->instances);
    RENDER_RELEASE(r->layout);
    RENDER_RELEASE(r->pixel_shader);
    RENDER_RELEASE(r->vertex_shader);
    RENDER_RELEASE(r->factory);
    RENDER_RELEASE(r->context);
    RENDER_RELEASE(r->device);
}

static HRESULT render_create_device(D3D_DRIVER_TYPE type, ID3D11Device** device, ID3D11DeviceContext** context,
                                    D3D_FEATURE_LEVEL* level) {
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED;
    HRESULT hr = E_FAIL;
#if !defined(NDEBUG)
    // The debug layer is only present with the Graphics Tools feature.
    hr = D3D11CreateDevice(0, type, 0, flags | D3D11_CREATE_DEVICE_DEBUG, levels, ARRAY_COUNT(levels),
                           D3D11_SDK_VERSION, device, level, context);
#endif
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(0, type, 0, flags, levels, ARRAY_COUNT(levels), D3D11_SDK_VERSION, device, level,
                               context);
    }
    return hr;
}

static b32 renderer_create_device(Renderer* r) {
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_10_0;
    HRESULT hr = E_FAIL;
    b32 warp = 0;
    if (!r->force_software) hr = render_create_device(D3D_DRIVER_TYPE_HARDWARE, &r->device, &r->context, &level);
    if (FAILED(hr)) {
        hr = render_create_device(D3D_DRIVER_TYPE_WARP, &r->device, &r->context, &level);
        warp = 1;
    }
    if (FAILED(hr)) return 0;

    IDXGIDevice* dxgi_device = 0;
    IDXGIAdapter* adapter = 0;
    hr = r->device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_device);
    if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&r->factory);
    memset(&r->info, 0, sizeof(r->info));
    if (SUCCEEDED(hr)) {
        DXGI_ADAPTER_DESC desc;
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, r->info.adapter, (int)sizeof(r->info.adapter) - 1,
                                0, 0);
            r->info.vendor_id = desc.VendorId;
            // The Microsoft Basic Render Driver is software too.
            if (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c) warp = 1;
        }
    }
    RENDER_RELEASE(adapter);
    RENDER_RELEASE(dxgi_device);
    if (FAILED(hr)) return 0;
    r->info.software = warp;
    r->info.feature_level = (u32)level;

    D3D11_INPUT_ELEMENT_DESC elements[4];
    memset(elements, 0, sizeof(elements));
    elements[0].SemanticName = "RECT";
    elements[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    elements[0].AlignedByteOffset = 0;
    elements[1].SemanticName = "UV";
    elements[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    elements[1].AlignedByteOffset = 16;
    elements[2].SemanticName = "COLOR";
    elements[2].Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    elements[2].AlignedByteOffset = 32;
    elements[3].SemanticName = "PAGE";
    elements[3].Format = DXGI_FORMAT_R32_UINT;
    elements[3].AlignedByteOffset = 36;
    for (u32 i = 0; i < ARRAY_COUNT(elements); ++i) {
        elements[i].InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
        elements[i].InstanceDataStepRate = 1;
    }
    hr = r->device->CreateVertexShader(g_ui_vs, sizeof(g_ui_vs), 0, &r->vertex_shader);
    if (SUCCEEDED(hr)) hr = r->device->CreatePixelShader(g_ui_ps, sizeof(g_ui_ps), 0, &r->pixel_shader);
    if (SUCCEEDED(hr)) {
        hr = r->device->CreateInputLayout(elements, ARRAY_COUNT(elements), g_ui_vs, sizeof(g_ui_vs), &r->layout);
    }

    D3D11_BUFFER_DESC buffer;
    memset(&buffer, 0, sizeof(buffer));
    buffer.ByteWidth = r->max_quads * (UINT)sizeof(DrawQuad);
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (SUCCEEDED(hr)) hr = r->device->CreateBuffer(&buffer, 0, &r->instances);
    memset(&buffer, 0, sizeof(buffer));
    buffer.ByteWidth = sizeof(RenderConstants);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(hr)) hr = r->device->CreateBuffer(&buffer, 0, &r->constants);

    D3D11_BLEND_DESC blend;
    memset(&blend, 0, sizeof(blend));
    blend.RenderTarget[0].BlendEnable = TRUE;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (SUCCEEDED(hr)) hr = r->device->CreateBlendState(&blend, &r->blend);

    D3D11_RASTERIZER_DESC raster;
    memset(&raster, 0, sizeof(raster));
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    raster.ScissorEnable = TRUE;
    if (SUCCEEDED(hr)) hr = r->device->CreateRasterizerState(&raster, &r->raster);

    D3D11_TEXTURE2D_DESC texture;
    memset(&texture, 0, sizeof(texture));
    texture.Width = r->atlas_width;
    texture.Height = r->atlas_height;
    texture.MipLevels = 1;
    texture.ArraySize = 1;
    texture.Format = DXGI_FORMAT_R8_UNORM;
    texture.SampleDesc.Count = 1;
    texture.Usage = D3D11_USAGE_DEFAULT;
    texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(hr)) hr = r->device->CreateTexture2D(&texture, 0, &r->atlas);
    if (SUCCEEDED(hr)) hr = r->device->CreateShaderResourceView(r->atlas, 0, &r->atlas_view);
    // Without an image page a 1 x 1 texture keeps the slot bound.
    texture.Width = MAX(r->image_width, 1u);
    texture.Height = MAX(r->image_height, 1u);
    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (SUCCEEDED(hr)) hr = r->device->CreateTexture2D(&texture, 0, &r->images);
    if (SUCCEEDED(hr)) hr = r->device->CreateShaderResourceView(r->images, 0, &r->images_view);
    if (FAILED(hr)) {
        renderer_release_device(r);
        return 0;
    }
    r->atlas_full_upload = 1;
    return 1;
}

Renderer* renderer_create(Arena* arena, b32 force_software, u32 max_quads, u32 atlas_width, u32 atlas_height,
                          u32 image_width, u32 image_height) {
    if (max_quads == 0 || atlas_width == 0 || atlas_height == 0) return 0;
    if ((image_width == 0) != (image_height == 0)) return 0;
    ArenaMark mark = arena_mark(arena);
    Renderer* r = ARENA_PUSH_STRUCT(arena, Renderer);
    if (!r) return 0;
    r->force_software = force_software;
    r->max_quads = max_quads;
    r->atlas_width = atlas_width;
    r->atlas_height = atlas_height;
    r->image_width = image_width;
    r->image_height = image_height;
    if (!renderer_create_device(r)) {
        arena_restore(mark);
        return 0;
    }
    return r;
}

const RendererInfo* renderer_info(const Renderer* renderer) {
    return &renderer->info;
}

// ---------------------------------------------------------------------------
// Surfaces.

static void surface_release(RenderSurface* s) {
    RENDER_RELEASE(s->target);
    RENDER_RELEASE(s->staging);
    RENDER_RELEASE(s->texture);
    if (s->waitable) {
        CloseHandle(s->waitable);
        s->waitable = 0;
    }
    RENDER_RELEASE(s->swap_chain);
}

static HRESULT surface_create_target(Renderer* r, RenderSurface* s) {
    if (s->offscreen) return r->device->CreateRenderTargetView(s->texture, 0, &s->target);
    ID3D11Texture2D* back_buffer = 0;
    HRESULT hr = s->swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back_buffer);
    if (SUCCEEDED(hr)) hr = r->device->CreateRenderTargetView(back_buffer, 0, &s->target);
    RENDER_RELEASE(back_buffer);
    return hr;
}

static HRESULT surface_create(Renderer* r, RenderSurface* s) {
    HRESULT hr = E_FAIL;
    if (s->offscreen) {
        D3D11_TEXTURE2D_DESC desc;
        memset(&desc, 0, sizeof(desc));
        desc.Width = s->width;
        desc.Height = s->height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = r->device->CreateTexture2D(&desc, 0, &s->texture);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(hr)) hr = r->device->CreateTexture2D(&desc, 0, &s->staging);
    } else {
        // Flip model with a frame latency waitable where available, falling
        // back to older presentation models on older Windows versions.
        struct Attempt {
            DXGI_SWAP_EFFECT effect;
            UINT buffers;
            UINT flags;
        };
        const Attempt attempts[] = {
            { DXGI_SWAP_EFFECT_FLIP_DISCARD, 2, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT },
            { DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 2, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT },
            { DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 2, 0 },
            { DXGI_SWAP_EFFECT_DISCARD, 1, 0 },
        };
        for (u32 i = 0; i < ARRAY_COUNT(attempts) && FAILED(hr); ++i) {
            DXGI_SWAP_CHAIN_DESC1 desc;
            memset(&desc, 0, sizeof(desc));
            desc.Width = s->width;
            desc.Height = s->height;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = attempts[i].buffers;
            desc.Scaling = DXGI_SCALING_STRETCH;
            desc.SwapEffect = attempts[i].effect;
            desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            desc.Flags = attempts[i].flags;
            hr = r->factory->CreateSwapChainForHwnd(r->device, s->window, &desc, 0, 0, &s->swap_chain);
            if (SUCCEEDED(hr)) s->swap_flags = attempts[i].flags;
        }
        if (SUCCEEDED(hr)) {
            r->factory->MakeWindowAssociation(s->window, DXGI_MWA_NO_ALT_ENTER);
            if (s->swap_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
                IDXGISwapChain2* swap_chain2 = 0;
                if (SUCCEEDED(s->swap_chain->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&swap_chain2))) {
                    swap_chain2->SetMaximumFrameLatency(1);
                    s->waitable = swap_chain2->GetFrameLatencyWaitableObject();
                    RENDER_RELEASE(swap_chain2);
                }
            }
        }
    }
    if (SUCCEEDED(hr)) hr = surface_create_target(r, s);
    if (FAILED(hr)) surface_release(s);
    return hr;
}

static RenderSurface* renderer_new_surface(Renderer* r, HWND window, b32 offscreen, u32 width, u32 height) {
    if (!r->device) return 0;
    for (u32 i = 0; i < RENDER_MAX_SURFACES; ++i) {
        RenderSurface* s = &r->surfaces[i];
        if (s->used) continue;
        memset(s, 0, sizeof(*s));
        s->window = window;
        s->offscreen = offscreen;
        s->width = MAX(width, 1u);
        s->height = MAX(height, 1u);
        if (FAILED(surface_create(r, s))) {
            memset(s, 0, sizeof(*s));
            return 0;
        }
        s->used = 1;
        return s;
    }
    return 0;
}

RenderSurface* renderer_create_window_surface(Renderer* renderer, void* window, u32 width, u32 height) {
    if (!window) return 0;
    return renderer_new_surface(renderer, (HWND)window, 0, width, height);
}

RenderSurface* renderer_create_offscreen_surface(Renderer* renderer, u32 width, u32 height) {
    if (width == 0 || height == 0 || width > 16384 || height > 16384) return 0;
    return renderer_new_surface(renderer, 0, 1, width, height);
}

void renderer_destroy_surface(Renderer* renderer, RenderSurface* surface) {
    if (!surface || !surface->used) return;
    if (renderer->context) renderer->context->OMSetRenderTargets(0, 0, 0);
    surface_release(surface);
    memset(surface, 0, sizeof(*surface));
}

RenderResult renderer_resize_surface(Renderer* renderer, RenderSurface* surface, u32 width, u32 height) {
    width = MAX(width, 1u);
    height = MAX(height, 1u);
    if (!renderer->device) return RENDER_DEVICE_LOST;
    if (width == surface->width && height == surface->height) return RENDER_OK;
    renderer->context->OMSetRenderTargets(0, 0, 0);
    RENDER_RELEASE(surface->target);
    HRESULT hr;
    surface->width = width;
    surface->height = height;
    if (surface->offscreen) {
        surface_release(surface);
        hr = surface_create(renderer, surface);
    } else {
        hr = surface->swap_chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, surface->swap_flags);
        if (SUCCEEDED(hr)) hr = surface_create_target(renderer, surface);
    }
    if (render_device_lost(hr)) return RENDER_DEVICE_LOST;
    return SUCCEEDED(hr) ? RENDER_OK : RENDER_FAILED;
}

void* renderer_surface_waitable(const RenderSurface* surface) {
    return surface ? (void*)surface->waitable : 0;
}

u32 renderer_surface_width(const RenderSurface* surface) {
    return surface->width;
}

u32 renderer_surface_height(const RenderSurface* surface) {
    return surface->height;
}

// ---------------------------------------------------------------------------
// Drawing.

static void renderer_upload_atlas(Renderer* r, GlyphAtlas* atlas) {
    if (r->atlas_full_upload) {
        r->context->UpdateSubresource(r->atlas, 0, 0, atlas->pixels, atlas->width, 0);
        if (atlas->images) {
            r->context->UpdateSubresource(r->images, 0, 0, atlas->images, atlas->image_width * 4, 0);
        }
        r->atlas_full_upload = 0;
        glyph_atlas_clear_dirty(atlas);
        return;
    }
    if (atlas->dirty_x0 < atlas->dirty_x1 && atlas->dirty_y0 < atlas->dirty_y1) {
        D3D11_BOX box;
        box.left = atlas->dirty_x0;
        box.top = atlas->dirty_y0;
        box.front = 0;
        box.right = atlas->dirty_x1;
        box.bottom = atlas->dirty_y1;
        box.back = 1;
        const u8* source = atlas->pixels + (u64)atlas->dirty_y0 * atlas->width + atlas->dirty_x0;
        r->context->UpdateSubresource(r->atlas, 0, &box, source, atlas->width, 0);
    }
    if (atlas->images && atlas->image_dirty_x0 < atlas->image_dirty_x1 &&
        atlas->image_dirty_y0 < atlas->image_dirty_y1) {
        D3D11_BOX box;
        box.left = atlas->image_dirty_x0;
        box.top = atlas->image_dirty_y0;
        box.front = 0;
        box.right = atlas->image_dirty_x1;
        box.bottom = atlas->image_dirty_y1;
        box.back = 1;
        const u32* source = atlas->images + (u64)atlas->image_dirty_y0 * atlas->image_width + atlas->image_dirty_x0;
        r->context->UpdateSubresource(r->images, 0, &box, source, atlas->image_width * 4, 0);
    }
    glyph_atlas_clear_dirty(atlas);
}

RenderResult renderer_draw(Renderer* renderer, RenderSurface* surface, const DrawList* list,
                           GlyphAtlas* atlas, u32 clear_color, b32 vsync) {
    return renderer_draw_lists(renderer, surface, &list, 1, atlas, clear_color, vsync);
}

RenderResult renderer_draw_lists(Renderer* renderer, RenderSurface* surface, const DrawList* const* lists,
                                 u32 list_count, GlyphAtlas* atlas, u32 clear_color, b32 vsync) {
    Renderer* r = renderer;
    if (!r->device) return RENDER_DEVICE_LOST;
    if (!surface || !surface->used || !surface->target) return RENDER_FAILED;
    if (atlas->width != r->atlas_width || atlas->height != r->atlas_height) return RENDER_FAILED;
    if (atlas->images && (atlas->image_width != r->image_width || atlas->image_height != r->image_height)) {
        return RENDER_FAILED;
    }
    ID3D11DeviceContext* context = r->context;

    renderer_upload_atlas(r, atlas);
    // All lists go into the instance buffer back to back; each list's quads
    // start at bases[i]. Quads beyond the buffer's capacity are dropped.
    u32 bases[RENDER_MAX_LISTS];
    u32 counts[RENDER_MAX_LISTS];
    if (list_count > RENDER_MAX_LISTS) list_count = RENDER_MAX_LISTS;
    u32 quad_count = 0;
    for (u32 i = 0; i < list_count; ++i) {
        bases[i] = quad_count;
        counts[i] = MIN(lists[i]->quad_count, r->max_quads - quad_count);
        quad_count += counts[i];
    }
    if (quad_count > 0) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        HRESULT hr = context->Map(r->instances, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        if (FAILED(hr)) return render_device_lost(hr) ? RENDER_DEVICE_LOST : RENDER_FAILED;
        for (u32 i = 0; i < list_count; ++i) {
            if (counts[i]) {
                memcpy((DrawQuad*)mapped.pData + bases[i], lists[i]->quads, (size_t)counts[i] * sizeof(DrawQuad));
            }
        }
        context->Unmap(r->instances, 0);
    }
    RenderConstants constants;
    constants.viewport[0] = 2.0f / (f32)surface->width;
    constants.viewport[1] = 2.0f / (f32)surface->height;
    constants.viewport[2] = 0.0f;
    constants.viewport[3] = 0.0f;
    constants.text[0] = DRAW_TEXT_GAMMA_DARK;
    constants.text[1] = DRAW_TEXT_GAMMA_LIGHT;
    constants.text[2] = 0.0f;
    constants.text[3] = 0.0f;
    context->UpdateSubresource(r->constants, 0, 0, &constants, 0, 0);

    f32 clear[4] = {
        (f32)(clear_color & 0xFF) / 255.0f,
        (f32)((clear_color >> 8) & 0xFF) / 255.0f,
        (f32)((clear_color >> 16) & 0xFF) / 255.0f,
        (f32)((clear_color >> 24) & 0xFF) / 255.0f,
    };
    context->OMSetRenderTargets(1, &surface->target, 0);
    context->ClearRenderTargetView(surface->target, clear);
    D3D11_VIEWPORT viewport;
    viewport.TopLeftX = 0.0f;
    viewport.TopLeftY = 0.0f;
    viewport.Width = (f32)surface->width;
    viewport.Height = (f32)surface->height;
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);
    context->RSSetState(r->raster);
    context->OMSetBlendState(r->blend, 0, 0xFFFFFFFF);
    UINT stride = sizeof(DrawQuad);
    UINT offset = 0;
    context->IASetInputLayout(r->layout);
    context->IASetVertexBuffers(0, 1, &r->instances, &stride, &offset);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(r->vertex_shader, 0, 0);
    context->VSSetConstantBuffers(0, 1, &r->constants);
    context->PSSetShader(r->pixel_shader, 0, 0);
    context->PSSetConstantBuffers(0, 1, &r->constants);
    ID3D11ShaderResourceView* views[2] = { r->atlas_view, r->images_view };
    context->PSSetShaderResources(0, 2, views);
    for (u32 l = 0; l < list_count; ++l) {
        const DrawList* list = lists[l];
        for (u32 i = 0; i < list->batch_count; ++i) {
            const DrawBatch* batch = &list->batches[i];
            if (batch->first >= counts[l] || batch->count == 0) continue;
            u32 count = MIN(batch->count, counts[l] - batch->first);
            D3D11_RECT scissor;
            scissor.left = batch->clip.x0;
            scissor.top = batch->clip.y0;
            scissor.right = batch->clip.x1;
            scissor.bottom = batch->clip.y1;
            context->RSSetScissorRects(1, &scissor);
            context->DrawInstanced(4, count, 0, bases[l] + batch->first);
        }
    }

    HRESULT hr = S_OK;
    if (!surface->offscreen) hr = surface->swap_chain->Present(vsync ? 1 : 0, 0);
    if (hr == DXGI_STATUS_OCCLUDED) return RENDER_OCCLUDED;
    if (render_device_lost(hr)) return RENDER_DEVICE_LOST;
    if (FAILED(hr)) return RENDER_FAILED;
    if (FAILED(r->device->GetDeviceRemovedReason())) return RENDER_DEVICE_LOST;
    return RENDER_OK;
}

b32 renderer_read_pixels(Renderer* renderer, RenderSurface* surface, u32* pixels) {
    if (!renderer->device || !surface || !surface->offscreen || !surface->staging) return 0;
    ID3D11DeviceContext* context = renderer->context;
    context->CopyResource(surface->staging, surface->texture);
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(context->Map(surface->staging, 0, D3D11_MAP_READ, 0, &mapped))) return 0;
    for (u32 y = 0; y < surface->height; ++y) {
        memcpy(pixels + (u64)y * surface->width, (const u8*)mapped.pData + (u64)y * mapped.RowPitch,
               (size_t)surface->width * sizeof(u32));
    }
    context->Unmap(surface->staging, 0);
    return 1;
}

b32 renderer_recover(Renderer* renderer) {
    for (u32 i = 0; i < RENDER_MAX_SURFACES; ++i) {
        if (renderer->surfaces[i].used) surface_release(&renderer->surfaces[i]);
    }
    renderer_release_device(renderer);
    if (!renderer_create_device(renderer)) return 0;
    b32 ok = 1;
    for (u32 i = 0; i < RENDER_MAX_SURFACES; ++i) {
        RenderSurface* s = &renderer->surfaces[i];
        if (s->used && FAILED(surface_create(renderer, s))) ok = 0;
    }
    return ok;
}

void renderer_destroy(Renderer* renderer) {
    if (!renderer) return;
    for (u32 i = 0; i < RENDER_MAX_SURFACES; ++i) {
        if (renderer->surfaces[i].used) renderer_destroy_surface(renderer, &renderer->surfaces[i]);
    }
    renderer_release_device(renderer);
}
