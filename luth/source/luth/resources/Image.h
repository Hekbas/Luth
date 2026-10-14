#pragma once

#include "luth/core/types/LuthTypes.h"

#include <filesystem>
#include <vector>

namespace Luth::Image
{
    namespace fs = std::filesystem;

    // Centralized image decode / encode / flip / resize helpers, wrapping stb_image and
    // stb_image_write. invariant: every Image::Load* path returns top-left origin (Vulkan +
    // ImGui native). The one site in the engine that touches stb's global flip flag is Init,
    // and it pins the flag to 0 at App boot; callers needing bottom-left origin (legacy OpenGL
    // or IBL convention) call FlipVertical after the load.

    // 8-bit-per-channel decoded image. RGBA8, top-left origin.
    struct LoadResult8
    {
        std::vector<u8> pixels;
        u32  width  = 0;
        u32  height = 0;
        bool valid  = false;
    };

    // 32-bit-float decoded image (HDR). RGBA32F, top-left origin.
    struct LoadResultF
    {
        std::vector<f32> pixels;
        u32  width  = 0;
        u32  height = 0;
        bool valid  = false;
    };

    // invariant: this is the ONLY site in the engine that touches stb's global
    // flip flag. Init() sets it to 0 once at App boot; every Image::Load* path
    // returns top-left origin (Vulkan + ImGui native). Callers needing
    // bottom-left (legacy OpenGL / IBL convention) call FlipVertical* after.
    void Init();

    // 8-bit RGBA loaders. Always 4 channels, always top-left origin.
    LoadResult8 Load(const fs::path& path);
    LoadResult8 LoadFromMemory(const void* data, size_t size);

    // HDR loader (.hdr RGBE via stb, .pfm exact). Always 4 channels (RGBA32F), always top-left origin.
    LoadResultF LoadHDR(const fs::path& path);

    // Post-decode in-place vertical flip. Cheap row-swap memcpy.
    void FlipVertical(u8*  pixels, u32 width, u32 height, u32 channels);
    void FlipVerticalF32(f32* pixels, u32 width, u32 height, u32 channels);

    // PNG encode (in-memory) for ThumbnailGenerator's IO write path.
    std::vector<u8> EncodePngToMemory(const u8* pixels, u32 w, u32 h, u32 channels);

    // PNG encode straight to disk, for import-time texture bakes (TextureBaker). Returns false on failure.
    bool SavePng(const fs::path& path, const u8* pixels, u32 w, u32 h, u32 channels);
    // Radiance .hdr (RGBE). Lossy in the mantissa but exact enough for relMSE, viewable in standard
    // tools, and it needs no new dependency. Pixels are LINEAR float, top-left origin.
    bool SaveHDR(const fs::path& path, const f32* pixels, u32 w, u32 h, u32 channels);

    // Resize wrapper for ThumbnailGenerator's downscale.
    bool Resize(const u8* src, u32 srcW, u32 srcH,
                u8* dst, u32 dstW, u32 dstH, u32 channels);
    // RGBA8 resize that filters sRGB-encoded RGB in linear light (alpha stays linear): colour mips.
    bool ResizeSrgb(const u8* src, u32 srcW, u32 srcH, u8* dst, u32 dstW, u32 dstH);

    // Exact sRGB transfer functions on 0..1 values (IEC 61966-2-1 piecewise curve).
    f32 SrgbToLinear(f32 v);
    f32 LinearToSrgb(f32 v);
}
