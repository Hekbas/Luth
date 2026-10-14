#include "luthpch.h"
#include "luth/resources/Image.h"
#include "luth/core/diagnostics/Log.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb/stb_image_resize.h>

#include <cstring>

namespace Luth::Image
{
    void Init()
    {
        // Set ONCE at engine boot. No other site is allowed to call stbi_set_flip_vertically_on_load;
        // engine-wide convention is top-left origin. Bottom-left consumers post-process via
        // FlipVertical* after Load*.
        stbi_set_flip_vertically_on_load(0);
    }

    LoadResult8 Load(const fs::path& path)
    {
        LH_PROFILE_FUNCTION();
        LoadResult8 out;
        int w = 0, h = 0, c = 0;
        stbi_uc* data = stbi_load(path.string().c_str(), &w, &h, &c, 4);
        if (!data) return out;
        out.pixels.assign(data, data + static_cast<size_t>(w) * h * 4);
        stbi_image_free(data);
        out.width  = static_cast<u32>(w);
        out.height = static_cast<u32>(h);
        out.valid  = true;
        return out;
    }

    LoadResult8 LoadFromMemory(const void* data, size_t size)
    {
        LH_PROFILE_FUNCTION();
        LoadResult8 out;
        if (!data || size == 0) return out;
        int w = 0, h = 0, c = 0;
        stbi_uc* pixels = stbi_load_from_memory(
            static_cast<const stbi_uc*>(data),
            static_cast<int>(size), &w, &h, &c, 4);
        if (!pixels) return out;
        out.pixels.assign(pixels, pixels + static_cast<size_t>(w) * h * 4);
        stbi_image_free(pixels);
        out.width  = static_cast<u32>(w);
        out.height = static_cast<u32>(h);
        out.valid  = true;
        return out;
    }

    // Portable float map (PF = RGB, Pf = grey; negative scale = little endian; rows bottom to top). Exact float
    // round trip, unlike RGBE: stbi_write_hdr truncates the mantissa and stbi_loadf does not re-centre, which
    // read every .hdr reference ~0.3-0.6 % low.
    static LoadResultF LoadPFM(const fs::path& path)
    {
        LoadResultF out;
        std::ifstream f(path, std::ios::binary);
        std::string magic;
        int w = 0, h = 0;
        double scale = 0.0;
        if (!(f >> magic >> w >> h >> scale) || (magic != "PF" && magic != "Pf") || w <= 0 || h <= 0 || scale >= 0.0)
            return out;   // big-endian PFM is not written by anything in the engine
        f.get();          // the single whitespace byte that ends the header
        const u32 ch = magic == "PF" ? 3u : 1u;
        std::vector<f32> row(static_cast<size_t>(w) * ch);
        out.pixels.resize(static_cast<size_t>(w) * h * 4);
        for (int y = h; y-- > 0;)
        {
            if (!f.read(reinterpret_cast<char*>(row.data()), static_cast<std::streamsize>(row.size() * sizeof(f32))))
                return LoadResultF{};
            for (int x = 0; x < w; ++x)
            {
                f32* px = &out.pixels[(static_cast<size_t>(y) * w + x) * 4];
                for (u32 c = 0; c < 3; ++c) px[c] = row[static_cast<size_t>(x) * ch + (ch == 3 ? c : 0)];
                px[3] = 1.0f;
            }
        }
        out.width  = static_cast<u32>(w);
        out.height = static_cast<u32>(h);
        out.valid  = true;
        return out;
    }

    LoadResultF LoadHDR(const fs::path& path)
    {
        LH_PROFILE_FUNCTION();
        if (path.extension() == ".pfm") return LoadPFM(path);
        LoadResultF out;
        int w = 0, h = 0, c = 0;
        f32* data = stbi_loadf(path.string().c_str(), &w, &h, &c, 4);
        if (!data) return out;
        const size_t total = static_cast<size_t>(w) * h * 4;
        out.pixels.assign(data, data + total);
        stbi_image_free(data);
        out.width  = static_cast<u32>(w);
        out.height = static_cast<u32>(h);
        out.valid  = true;
        return out;
    }

    void FlipVertical(u8* pixels, u32 width, u32 height, u32 channels)
    {
        if (!pixels || width == 0 || height < 2 || channels == 0) return;
        const size_t row = static_cast<size_t>(width) * channels;
        std::vector<u8> tmp(row);
        for (u32 y = 0; y < height / 2; ++y) {
            u8* a = pixels + static_cast<size_t>(y) * row;
            u8* b = pixels + static_cast<size_t>(height - 1 - y) * row;
            std::memcpy(tmp.data(), a, row);
            std::memcpy(a, b, row);
            std::memcpy(b, tmp.data(), row);
        }
    }

    void FlipVerticalF32(f32* pixels, u32 width, u32 height, u32 channels)
    {
        if (!pixels || width == 0 || height < 2 || channels == 0) return;
        const size_t row    = static_cast<size_t>(width) * channels;
        const size_t rowBytes = row * sizeof(f32);
        std::vector<f32> tmp(row);
        for (u32 y = 0; y < height / 2; ++y) {
            f32* a = pixels + static_cast<size_t>(y) * row;
            f32* b = pixels + static_cast<size_t>(height - 1 - y) * row;
            std::memcpy(tmp.data(), a, rowBytes);
            std::memcpy(a, b, rowBytes);
            std::memcpy(b, tmp.data(), rowBytes);
        }
    }

    std::vector<u8> EncodePngToMemory(const u8* pixels, u32 w, u32 h, u32 channels)
    {
        LH_PROFILE_FUNCTION();
        std::vector<u8> out;
        if (!pixels || w == 0 || h == 0 || channels == 0) return out;
        auto writer = [](void* userCtx, void* data, int sz) {
            auto* dst = static_cast<std::vector<u8>*>(userCtx);
            const u8* p = static_cast<const u8*>(data);
            dst->insert(dst->end(), p, p + static_cast<size_t>(sz));
        };
        const int rc = stbi_write_png_to_func(
            writer, &out,
            static_cast<int>(w), static_cast<int>(h),
            static_cast<int>(channels), pixels,
            static_cast<int>(w * channels));
        if (!rc) out.clear();
        return out;
    }

    bool SavePng(const fs::path& path, const u8* pixels, u32 w, u32 h, u32 channels)
    {
        LH_PROFILE_FUNCTION();
        if (!pixels || w == 0 || h == 0 || channels == 0) return false;
        return stbi_write_png(path.string().c_str(),
                              static_cast<int>(w), static_cast<int>(h),
                              static_cast<int>(channels), pixels,
                              static_cast<int>(w * channels)) != 0;
    }

    bool SaveHDR(const fs::path& path, const f32* pixels, u32 w, u32 h, u32 channels)
    {
        LH_PROFILE_FUNCTION();
        if (!pixels || w == 0 || h == 0 || channels == 0) return false;
        return stbi_write_hdr(path.string().c_str(),
                              static_cast<int>(w), static_cast<int>(h),
                              static_cast<int>(channels), pixels) != 0;
    }

    bool Resize(const u8* src, u32 srcW, u32 srcH,
                u8* dst, u32 dstW, u32 dstH, u32 channels)
    {
        LH_PROFILE_FUNCTION();
        if (!src || !dst || srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0)
            return false;
        const int rc = stbir_resize_uint8(
            src, static_cast<int>(srcW), static_cast<int>(srcH), 0,
            dst, static_cast<int>(dstW), static_cast<int>(dstH), 0,
            static_cast<int>(channels));
        return rc != 0;
    }

    bool ResizeSrgb(const u8* src, u32 srcW, u32 srcH, u8* dst, u32 dstW, u32 dstH)
    {
        LH_PROFILE_FUNCTION();
        if (!src || !dst || srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0)
            return false;
        const int rc = stbir_resize_uint8_srgb(
            src, static_cast<int>(srcW), static_cast<int>(srcH), 0,
            dst, static_cast<int>(dstW), static_cast<int>(dstH), 0, 4, 3, 0);
        return rc != 0;
    }

    f32 SrgbToLinear(f32 v)
    {
        return (v <= 0.04045f) ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    }

    f32 LinearToSrgb(f32 v)
    {
        return (v <= 0.0031308f) ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
    }
}
