// Vulkan GS renderer: GS local memory lives in a GPU buffer and primitives are
// rasterized by a compute shader (shaders/gs_raster.comp), one workgroup per 8x8
// tile. It consumes the same command stream as the drawing workers (gs_worker.cpp):
// the CPU bins each segment between hazard barriers into tiles, in command order,
// so every pixel sees its primitives in order. Whole-primitive commands (that read
// pages they write) read their texture/CLUT/copy source from a snapshot taken
// first. gs_sync() runs the queued work and copies GS memory back to Gs::vram for
// everything that reads it on the CPU (display, screenshots, savestates).
//
// MGO_GS_GPU=1 draws on the GPU; MGO_GS_GPU=2 draws with both and reports at every
// sync how many pixels differ (the GPU's float math isn't bit-identical).
// Vulkan is loaded at run time (vulkan-1.dll): without a driver the software
// renderer is used.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>

#include "gs.h"

struct GsGpu;

GsGpu* gs_gpu_create(Gs& gs, std::string& info);   // nullptr (and the reason in info) if unavailable
void gs_gpu_free(GsGpu* g);
void gs_gpu_push(GsGpu& g, const Gs::GsCmd& c);     // next command (kind 5 = barrier)
void gs_gpu_quiet(GsGpu& g);                        // don't count primitives (the software renderer does)
void gs_gpu_flush(GsGpu& g, uint32_t* vram_out);    // run everything queued; GS memory -> vram_out (4 MB) if not null
void gs_gpu_flush_pages(GsGpu& g, uint32_t* vram_out, uint32_t first_page, uint32_t pages);   // same, only those 8 KB pages
void gs_gpu_upload(GsGpu& g, const uint32_t* vram); // GS memory replaced on the CPU (state load)

struct GsGpuStats {
    uint64_t segments = 0, prims = 0, tiles = 0, flushes = 0, submits = 0, gpu_ns = 0, presents = 0;
    uint64_t snap_segments = 0, excl_prims = 0, excl_self = 0, split_raw = 0, split_war = 0;   // whole-primitive commands
    uint64_t fence_wait_ns = 0;   // time the CPU waited for submits to finish (GPU behind)
    bool tex_cache = false;       // decoded-texture cache (MGO_TEX_CACHE): textured primitives served from it,
    uint64_t tc_hits = 0, tc_direct = 0, tc_decodes = 0, tc_texels = 0;   // sampled directly, decodes, texels decoded
};
GsGpuStats gs_gpu_stats(const GsGpu& g);
void gs_gpu_seg_report(const GsGpu& g);   // MGO_GPU_SEGTIME=1: GPU time by kind of segment
extern std::atomic<uint64_t> g_seg_vblank;   // (the VBlank count, for MGO_GPU_SEGLOG lines)
void gs_gpu_take_counts(GsGpu& g, Gs& gs);   // primitives / transfers counted on the worker -> gs (after a drain)

// Shows the displayed frame (disp: fbp, fbw, psm, dbx, dby, width, height) in the
// window from GS memory on the GPU, after everything queued. False: not possible
// (no surface support): draw it with the CPU instead.
// overlay (optional): ow x oh pixels, premultiplied 0xAARRGGBB, blended over the window's
// image at (ox, oy).
bool gs_gpu_present(GsGpu& g, void* hwnd, const uint32_t disp[7], int cw, int ch, const uint32_t* overlay = nullptr, int ow = 0, int oh = 0,
                    int ox = 0, int oy = 0);
// The window's frame queue: the displayed frame into snapshot slot 0-2 (at a VBlank), and a
// slot shown later (the overlay as gs_gpu_present's). False: not possible (use GDI).
bool gs_gpu_snapshot(GsGpu& g, void* hwnd, const uint32_t disp[7], int slot);
uint32_t gs_gpu_scale(const GsGpu& g);                               // resolution scale (MGO_SCALE)
void gs_gpu_read_plane(GsGpu& g, uint32_t plane, uint32_t* out);    // one plane of GS memory (4 MB) back
bool gs_gpu_show(GsGpu& g, void* hwnd, int cw, int ch, int slot, const uint32_t* overlay, int ow, int oh, int ox, int oy);
