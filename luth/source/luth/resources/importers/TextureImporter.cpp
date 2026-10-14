#include "luthpch.h"
#include "TextureImporter.h"
#include "luth/resources/AssetSerializer.h"
#include "luth/resources/Image.h"
#include "luth/resources/MetaFile.h"
#include "luth/resources/importers/TextureCompressor.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace Luth
{
    // Rewrite RGBA8 bytes in place so material.slang's fixed swizzles read canonical channels. Runs on a
    // worker fiber (no Vulkan); mips are generated later on GPU upload from these canonical bytes, so the
    // per-texel affine ops here commute with the downstream box-downsample (correct at every mip).
    static void ApplyRoleTransform(TextureRole role, std::vector<u8>& px)
    {
        switch (role)
        {
            case TextureRole::NormalDX:
                // DirectX normals store -Y; flip green so the decode's *2-1 yields the +Y the BRDF wants.
                for (size_t i = 1; i < px.size(); i += 4)
                    px[i] = static_cast<u8>(255u - px[i]);
                break;
            case TextureRole::GlossToRoughness:
                // The roughness channel (G, glTF metalRough convention) holds perceptual gloss; invert it
                // so the decode's .g reads roughness. Metallic (.b) and the rest are left intact.
                for (size_t i = 1; i < px.size(); i += 4)
                    px[i] = static_cast<u8>(255u - px[i]);
                break;
            default:
                break; // Color / NormalGL / LinearData are already canonical
        }
    }

    // .meta "compression" string -> target format. "none" keeps RGBA8; "auto" resolves per role.
    static TextureFormat ResolveCompression(const std::string& mode, TextureRole role, bool& outNone)
    {
        outNone = (mode == "none");
        if (outNone)        return TextureFormat::RGBA8;
        if (mode == "bc1")  return TextureFormat::BC1_Unorm;
        if (mode == "bc4")  return TextureFormat::BC4_Unorm;
        if (mode == "bc5")  return TextureFormat::BC5_Unorm;
        if (mode == "bc7")  return TextureFormat::BC7_Unorm;
        return TextureCompressor::AutoFormatForRole(role); // "auto" / unknown
    }

    struct NameToken { std::string text; bool afterSeparator = false; };

    // A file stem split into lowercase name tokens: at separators, at lower-to-upper case changes, at letter/digit
    // changes, and before the last capital of an upper-case run ("face1AO" -> face 1 ao, "RockNormalDX" -> rock
    // normal dx). Trailing resolution or index tokens (4k, 01) are dropped.
    static std::vector<NameToken> NameTokens(const std::string& stem)
    {
        std::vector<NameToken> out;
        NameToken cur;
        bool sep = true;
        auto flush = [&] { if (!cur.text.empty()) { out.push_back(cur); cur = {}; } };
        for (size_t i = 0; i < stem.size(); ++i)
        {
            const unsigned char c = (unsigned char)stem[i];
            if (!std::isalnum(c)) { flush(); sep = true; continue; }
            if (!cur.text.empty())
            {
                const unsigned char p = (unsigned char)stem[i - 1];
                const bool nextLower = i + 1 < stem.size() && std::islower((unsigned char)stem[i + 1]);
                if ((std::islower(p) && std::isupper(c)) || (std::isdigit(p) != 0) != (std::isdigit(c) != 0)
                    || (std::isupper(p) && std::isupper(c) && nextLower))
                    flush();
            }
            if (cur.text.empty()) { cur.afterSeparator = sep || out.empty(); sep = false; }
            cur.text.push_back((char)std::tolower(c));
        }
        flush();
        auto noise = [](const std::string& t) {
            return std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); }) || t == "k";
        };
        while (out.size() > 1 && noise(out.back().text)) out.pop_back();
        return out;
    }

    TextureRole TextureImporter::InferRoleFromName(const fs::path& source)
    {
        const std::vector<NameToken> toks = NameTokens(source.stem().string());
        if (toks.size() < 2) return TextureRole::Color;
        const NameToken& last = toks.back();
        const std::string& prev = toks[toks.size() - 2].text;
        auto in = [](const std::string& t, std::initializer_list<const char*> set) {
            for (const char* s : set) if (t == s) return true;
            return false;
        };
        static const std::initializer_list<const char*> kNormal = { "n", "nrm", "norm", "normal", "normals", "nml", "ddna" };
        static const std::initializer_list<const char*> kData = { "r", "rough", "roughness", "rgh", "m", "metal", "metallic",
            "metalness", "met", "ao", "occlusion", "occ", "orm", "arm", "rma", "mra", "mr", "metalrough", "metalroughness",
            "metallicroughness", "occlusionroughnessmetallic", "mask", "h", "height", "disp", "displacement", "bump",
            "opacity", "alpha", "thickness", "cavity" };
        // A suffix glued on by case or digits ("RustyMetal", "face1AO") is weaker evidence than one after a separator:
        // only the unambiguous long forms count there, so an albedo named after its subject stays Color.
        static const std::initializer_list<const char*> kGluedData = { "roughness", "metallic", "metalness", "ao",
            "occlusion", "orm", "displacement", "opacity", "metalrough", "metallicroughness" };

        if (in(last.text, { "dx", "directx" }) && in(prev, kNormal)) return TextureRole::NormalDX;
        if (in(last.text, { "normaldx", "nrmdx" }))                  return TextureRole::NormalDX;
        if (in(last.text, { "gl", "opengl" }) && in(prev, kNormal))  return TextureRole::NormalGL;
        if (last.afterSeparator)
        {
            if (in(last.text, kNormal) || last.text == "normalgl") return TextureRole::NormalGL;
            if (in(last.text, { "gloss", "glossiness" }))          return TextureRole::GlossToRoughness;
            if (in(last.text, kData))                              return TextureRole::LinearData;
        }
        else
        {
            if (in(last.text, { "normal", "normals", "nrm", "ddna" })) return TextureRole::NormalGL;
            if (last.text == "glossiness")                             return TextureRole::GlossToRoughness;
            if (in(last.text, kGluedData))                             return TextureRole::LinearData;
        }
        // CamelCase splits joined names ("MetalRough", "AmbientOcclusion").
        if (in(prev + last.text, { "metalrough", "metalroughness", "metallicroughness", "roughnessmetallic",
                                   "ambientocclusion" }))
            return TextureRole::LinearData;
        return TextureRole::Color;
    }

    static bool HasSubOpaqueAlpha(const std::vector<u8>& rgba)
    {
        for (size_t i = 3; i < rgba.size(); i += 4)
            if (rgba[i] < 255) return true;
        return false;
    }

    bool TextureImporter::Import(const std::filesystem::path& source, const std::filesystem::path& destination)
    {
        LH_PROFILE_FUNCTION();

        // Read import settings from .meta file. The transfer function follows the role (Color = sRGB); the
        // legacy compression_format/srgb keys are ignored.
        TextureSettings settings;
        std::string compMode = "auto";
        int compQuality = 1;
        fs::path metaPath = source.string() + ".meta";
        MetaFile meta(UUID{});
        if (meta.Load(metaPath))
        {
            auto& ts = meta.GetTypeSettings();
            if (ts.contains("generate_mipmaps")) settings.GenerateMipmaps = ts["generate_mipmaps"].get<bool>();
            if (ts.contains("wrap_mode"))        settings.WrapMode = (TextureWrapMode)ts["wrap_mode"].get<int>();
            if (ts.contains("wrap_mode_v") && ts["wrap_mode_v"].get<int>() != (int)settings.WrapMode)
            {
                settings.SeparateWrapV = true;
                settings.WrapModeV = (TextureWrapMode)ts["wrap_mode_v"].get<int>();
            }
            if (ts.contains("filter_min"))       settings.MinFilter = (TextureFilterMode)ts["filter_min"].get<int>();
            if (ts.contains("filter_mag"))       settings.MagFilter = (TextureFilterMode)ts["filter_mag"].get<int>();
            if (ts.contains("role"))             settings.Role = (TextureRole)ts["role"].get<int>();
            else
            {
                // Persist the inference so the inspector shows it; role_inferred lets a model import or a data
                // slot binding still replace it with the role the slot implies.
                settings.Role = TextureImporter::InferRoleFromName(source);
                ts["role"] = (int)settings.Role;
                ts["role_inferred"] = true;
                meta.Save(metaPath);
            }
            if (ts.contains("compression"))         compMode = ts["compression"].get<std::string>();
            if (ts.contains("compression_quality")) compQuality = ts["compression_quality"].get<int>();
        }

        Image::LoadResult8 img = Image::Load(source);
        if (!img.valid) {
            LH_LOG(Assets, error, "TextureImporter: Failed to load image {0}", source.string());
            return false;
        }

        // Canonicalize channels before compress/serialize so the artifact matches the shader swizzles;
        // the affine role ops commute with the box-downsample, so the mip chain stays correct.
        ApplyRoleTransform(settings.Role, img.pixels);

        TextureAssetData texData;
        texData.Width    = img.width;
        texData.Height   = img.height;
        texData.Settings = settings;

        bool none = false;
        TextureFormat fmt = ResolveCompression(compMode, settings.Role, none);
        if (none)
        {
            // Runtime blit-generates mips from GenerateMipmaps; on an _SRGB image the blit filters in linear.
            texData.Format    = (settings.Role == TextureRole::Color) ? TextureFormat::RGBA8_Srgb : TextureFormat::RGBA8;
            texData.MipLevels = 1;
            texData.Pixels    = std::move(img.pixels);
        }
        else
        {
            if (fmt == TextureFormat::BC1_Unorm && HasSubOpaqueAlpha(img.pixels))
                LH_LOG(Assets, warn, "TextureImporter: BC1 override drops alpha on {0}", source.string());

            CompressionQuality q = (CompressionQuality)std::clamp(compQuality, 0, 2);
            CompressedTexture ct = TextureCompressor::Compress(img.pixels.data(), img.width, img.height,
                                                               fmt, settings.Role, q, settings.GenerateMipmaps);
            texData.Format    = ct.format;
            texData.MipLevels = ct.mipLevels;
            texData.Pixels    = std::move(ct.data);
        }

        return AssetSerializer::SerializeTexture(destination, texData);
    }
}