#include "luthpch.h"
#include "luth/resources/importers/TextureResolver.h"
#include "luth/resources/importers/ProjectTextureIndex.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/Image.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/MetaFile.h"

#include <algorithm>
#include <cctype>

namespace Luth
{
    static constexpr int k_MaxRecursionDepth = 3;

    static const char* k_ImageExts[] = {
        ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".tif", ".tiff", ".dds", ".hdr", ".exr", ".psd"
    };

    static std::string LowerAscii(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    // Counts how many directory components a path has (ignores the filename)
    static int DirectoryDepth(const fs::path& path)
    {
        int depth = 0;
        for (auto it = path.begin(); it != path.end(); ++it)
            ++depth;
        return depth - 1; // subtract the filename component
    }

    static bool IsUnder(const fs::path& file, const fs::path& root)
    {
        if (root.empty()) return false;
        std::error_code ec;
        const fs::path f = fs::weakly_canonical(file, ec), r = fs::weakly_canonical(root, ec);
        auto fi = f.begin();
        for (auto ri = r.begin(); ri != r.end(); ++ri)
        {
            if (ri->empty()) continue;   // trailing separator
            if (fi == f.end() || LowerAscii(fi->string()) != LowerAscii(ri->string())) return false;
            ++fi;
        }
        return true;
    }

    bool IsInsideProject(const fs::path& file, const fs::path& modelDir)
    {
        return IsUnder(file, modelDir) || (FileSystem::HasProject() && IsUnder(file, FileSystem::AssetsPath()))
            || IsUnder(file, FileSystem::EngineAssetsPath());
    }

    // Larger than any texture the engine can use: such a file is not one.
    static constexpr u64 k_MaxTextureBytes = 1ull << 30;

    static bool IsImageFile(const fs::path& p)
    {
        const std::string ext = LowerAscii(p.extension().string());
        if (ext == ".hdr" || ext == ".exr") return false;   // environments, not material maps
        return std::find_if(std::begin(k_ImageExts), std::end(k_ImageExts),
                            [&](const char* e) { return ext == e; }) != std::end(k_ImageExts);
    }

    // The name the copy gets: unchanged when the scan registers the format, else the same stem in one it does.
    static std::string ProjectName(const fs::path& file)
    {
        if (FileSystem::ClassifyFileType(file) == AssetType::Texture) return file.filename().string();
        return file.stem().string() + (LowerAscii(file.extension().string()) == ".jpeg" ? ".jpg" : ".png");
    }

    fs::path CopyIntoProject(const fs::path& file, const fs::path& destDir)
    {
        std::error_code ec;
        const u64 bytes = fs::file_size(file, ec);
        if (ec || !IsImageFile(file) || bytes > k_MaxTextureBytes) return {};
        const Image::LoadResult8 img = Image::Load(file);
        if (!img.valid)
        {
            LH_LOG(Assets, warn, "'{}' is not an image the engine can read; not copied into the project", file.string());
            return {};
        }

        // Staged under a name the scan ignores, so neither the watcher nor a crash sees a half-written texture.
        fs::create_directories(destDir, ec);
        const fs::path name = ProjectName(file);
        const bool convert = name.extension() == ".png" && LowerAscii(file.extension().string()) != ".png";
        const fs::path staged = destDir / (name.string() + ".tmp");
        if (convert ? !Image::SavePng(staged, img.pixels.data(), img.width, img.height, 4u)
                    : !fs::copy_file(file, staged, fs::copy_options::overwrite_existing, ec)) return {};

        fs::path dest = destDir / name;
        for (int n = 1; fs::exists(dest, ec); ++n)
        {
            if (FileSystem::SameContent(dest, staged)) { fs::remove(staged, ec); return dest; }
            dest = destDir / (name.stem().string() + "_" + std::to_string(n) + name.extension().string());
        }
        fs::rename(staged, dest, ec);
        if (!ec) return dest;
        fs::remove(staged, ec);
        return {};
    }

    // Size and FNV-1a of the bytes. A hash and not the path: the path is the author's, and differs on every machine.
    static std::string SourceHash(const fs::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in) return {};
        u64 hash = 14695981039346656037ull, size = 0;
        std::vector<char> buf(1 << 20);
        while (in.read(buf.data(), (std::streamsize)buf.size()), in.gcount() > 0)
        {
            const std::streamsize n = in.gcount();
            for (std::streamsize i = 0; i < n; ++i) { hash ^= (u8)buf[i]; hash *= 1099511628211ull; }
            size += (u64)n;
        }
        char text[48];
        std::snprintf(text, sizeof(text), "%llu-%016llx", (unsigned long long)size, (unsigned long long)hash);
        return text;
    }

    void TextureAdopter::Scan()
    {
        m_Scanned = true;
        std::error_code ec;
        std::vector<fs::path> metas;
        for (const auto& e : fs::directory_iterator(m_TextureDir, ec))
            if (e.path().extension() == ".meta") metas.push_back(e.path());
        std::sort(metas.begin(), metas.end());
        for (const fs::path& metaPath : metas)
        {
            MetaFile meta(UUID::Invalid());
            fs::path file = metaPath;
            file.replace_extension("");
            if (!meta.Load(metaPath) || !fs::is_regular_file(file, ec)) continue;
            const auto& ts = meta.GetTypeSettings();
            if (!ts.is_object()) continue;
            if (const std::string from = ts.value("adopted_from", std::string()); !from.empty()) m_BySource.try_emplace(from, file);
        }
    }

    fs::path TextureAdopter::Adopt(const fs::path& file)
    {
        if (!m_Scanned) Scan();
        const std::string source = SourceHash(file);
        if (source.empty()) return {};
        if (const auto it = m_BySource.find(source); it != m_BySource.end()) return it->second;

        // The same image may be here already, unrecorded: dropped in with the model, or another model's.
        fs::path found;
        if (m_Index)
            for (const fs::path& p : m_Index->FindAllByFilename(file.filename().string(), m_TextureDir.parent_path()))
                if (p != file && FileSystem::ClassifyFileType(p) == AssetType::Texture && FileSystem::SameContent(p, file))
                {
                    found = p;
                    break;
                }
        if (found.empty()) found = CopyIntoProject(file, m_TextureDir);
        if (found.empty()) return {};
        m_BySource.emplace(source, found);

        // Recorded on the model's own copies only, which may be edited later; another model's file stays its own.
        if (found.parent_path() == m_TextureDir)
        {
            const UUID id = AssetDatabase::GetOrCreateUUID(found, AssetType::Texture);
            const std::string metaPath = found.string() + ".meta";
            MetaFile meta(id);
            if (meta.Load(metaPath) && !meta.GetTypeSettings().contains("adopted_from"))
            {
                meta.GetTypeSettings()["adopted_from"] = source;
                meta.Save(metaPath);
            }
        }
        return found;
    }

    ResolveResult ResolveTexturePath(const fs::path& modelDir, const std::string& assimpPath,
                                     const ProjectTextureIndex* index)
    {
        if (assimpPath.empty())
            return {};

        fs::path assimp(assimpPath);
        std::string filename = assimp.filename().string();
        if (filename.empty())
            return {};

        // Strategy 1: direct path as Assimp reported it
        {
            fs::path candidate = modelDir / assimpPath;
            if (fs::exists(candidate) && IsInsideProject(candidate, modelDir))
                return { candidate, "direct" };
            std::error_code ec;
            if (IsImageFile(candidate) && fs::is_regular_file(candidate, ec))
                return { candidate, "external" };
        }

        // Strategy 2: filename only, in model directory
        {
            fs::path candidate = modelDir / filename;
            if (fs::exists(candidate))
                return { candidate, "filename_in_parent" };
        }

        // Strategy 3: common sibling texture directories
        for (const char* dir : k_CommonTextureDirs)
        {
            fs::path candidate = modelDir / dir / filename;
            if (fs::exists(candidate))
                return { candidate, "sibling_dir" };
        }

        // Strategy 4: recursive search within modelDir (depth-limited), exact filename
        if (fs::exists(modelDir))
        {
            try
            {
                for (const auto& entry : fs::recursive_directory_iterator(
                    modelDir, fs::directory_options::skip_permission_denied))
                {
                    if (!entry.is_regular_file()) continue;
                    fs::path rel = fs::relative(entry.path(), modelDir);
                    if (DirectoryDepth(rel) > k_MaxRecursionDepth) continue;
                    if (entry.path().filename() == filename)
                        return { entry.path(), "recursive" };
                }
            }
            catch (...) {}
        }

        // Strategy 5: extension-swap in the local dirs (DCC referenced .tga, a .png is on disk)
        {
            const std::string stem = assimp.stem().string();
            for (const char* ext : k_ImageExts)
            {
                const fs::path fn = stem + ext;
                if (fs::exists(modelDir / fn))
                    return { modelDir / fn, "ext_swap" };
                for (const char* dir : k_CommonTextureDirs)
                {
                    fs::path candidate = modelDir / dir / fn;
                    if (fs::exists(candidate))
                        return { candidate, "ext_swap" };
                }
            }
        }

        // Strategy 6: case-insensitive filename anywhere under modelDir (depth-limited)
        if (fs::exists(modelDir))
        {
            const std::string wantLower = LowerAscii(filename);
            try
            {
                for (const auto& entry : fs::recursive_directory_iterator(
                    modelDir, fs::directory_options::skip_permission_denied))
                {
                    if (!entry.is_regular_file()) continue;
                    fs::path rel = fs::relative(entry.path(), modelDir);
                    if (DirectoryDepth(rel) > k_MaxRecursionDepth) continue;
                    if (LowerAscii(entry.path().filename().string()) == wantLower)
                        return { entry.path(), "case_insensitive" };
                }
            }
            catch (...) {}
        }

        // Strategies 7-9 reach outside modelDir (parent/sibling/nested) via the project-wide index.
        if (index && !index->Empty())
        {
            if (fs::path p = index->FindByFilename(filename, modelDir); !p.empty())
                return { p, "index_filename" };
            if (fs::path p = index->FindByStem(assimp.stem().string(), modelDir); !p.empty())
                return { p, "index_stem" };
            std::string matched;
            if (fs::path p = index->FindFuzzy(assimp.stem().string(), modelDir, matched); !p.empty())
                return { p, "fuzzy" };
        }

        return {};
    }
}
