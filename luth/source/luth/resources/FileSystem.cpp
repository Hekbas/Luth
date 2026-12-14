#include "luthpch.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/AssetDatabase.h"

#include <regex>

namespace Luth
{
    fs::path FileSystem::s_EngineRoot;
    fs::path FileSystem::s_EngineAssetsRoot;
    fs::path FileSystem::s_ProjectRoot;
    fs::path FileSystem::s_AssetsRoot;
    bool     FileSystem::s_HasProject = false;

    // ---- Engine-only init (called at startup, before any project) ----

    void FileSystem::InitEngine(const fs::path& engineRoot)
    {
        s_EngineRoot       = engineRoot.empty() ? fs::current_path() : fs::absolute(engineRoot);
        s_EngineAssetsRoot = s_EngineRoot / "assets";

        // No project yet
        s_ProjectRoot.clear();
        s_AssetsRoot.clear();
        s_HasProject = false;

        LH_LOG(Assets, info, "FileSystem: Engine root = {}", s_EngineRoot.string());
    }

    // ---- Project root setup (called when user selects a project) ----

    void FileSystem::SetProjectRoot(const fs::path& projectRoot)
    {
        s_ProjectRoot = fs::absolute(projectRoot);
        s_AssetsRoot  = s_ProjectRoot / "assets";
        s_HasProject  = true;

        LH_LOG(Assets, info, "FileSystem: Project root = {}", s_ProjectRoot.string());
        LH_LOG(Assets, info, "FileSystem: Assets root  = {}", s_AssetsRoot.string());

        EnsureBaseStructure();
    }

    bool FileSystem::SameContent(const fs::path& a, const fs::path& b)
    {
        std::error_code ea, eb;
        const auto na = fs::file_size(a, ea), nb = fs::file_size(b, eb);
        if (ea || eb || na != nb) return false;
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        if (!fa || !fb) return false;
        std::vector<char> ba(1 << 20), bb(1 << 20);
        for (u64 left = na; left > 0;)
        {
            const std::streamsize n = static_cast<std::streamsize>(std::min<u64>(left, ba.size()));
            if (!fa.read(ba.data(), n) || !fb.read(bb.data(), n) || std::memcmp(ba.data(), bb.data(), (size_t)n) != 0)
                return false;
            left -= static_cast<u64>(n);
        }
        return true;
    }

    static bool ReadBytes(const fs::path& path, std::string& bytes)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    }

    static std::string MatchLineEndings(const std::string& disk, const std::string& text)
    {
        const size_t newline = disk.find('\n');
        const bool crlf = newline != std::string::npos && newline > 0 && disk[newline - 1] == '\r';
        std::string out;
        out.reserve(text.size() + (crlf ? text.size() / 16 : 0) + 2);
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (text[i] == '\n' && crlf && (i == 0 || text[i - 1] != '\r')) out += '\r';
            out += text[i];
        }
        if (disk.ends_with('\n') && !out.ends_with('\n')) out += crlf ? "\r\n" : "\n";
        return out;
    }

    std::string FileSystem::KeepLineEndings(const fs::path& path, const std::string& text)
    {
        std::string disk;
        return ReadBytes(path, disk) ? MatchLineEndings(disk, text) : text;
    }

    bool FileSystem::WriteTextAtomic(const fs::path& path, const std::string& text)
    {
        std::string disk, bytes = text;
        if (ReadBytes(path, disk))
        {
            bytes = MatchLineEndings(disk, text);
            if (bytes == disk) return true;
        }

        // Two importers can write one sidecar at once, so each write gets its own tmp name.
        static std::atomic<u32> s_TmpCounter{ 0 };
        fs::path tmp = path;
        tmp += ".tmp" + std::to_string(s_TmpCounter.fetch_add(1, std::memory_order_relaxed));
        bool ok = false;
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            ok = out && out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())) && out.flush();
        }
        std::error_code ec;
        // A reader (the watcher, a scanner) can hold the target for a moment. No sleep: this runs on worker fibers.
        for (int attempt = 0; ok && attempt < 64; ++attempt)
        {
            fs::rename(tmp, path, ec);
            if (!ec) break;
        }
        if (!ok || ec)
        {
            std::error_code ignored;
            fs::remove(tmp, ignored);
            LH_LOG(Assets, error, "Cannot write '{}'", path.string());
            return false;
        }
        return true;
    }

    void FileSystem::ClearProject()
    {
        s_ProjectRoot.clear();
        s_AssetsRoot.clear();
        s_HasProject = false;
    }

    bool FileSystem::HasProject()
    {
        return s_HasProject;
    }

    // ---- Path Operations ----

    fs::path FileSystem::GetPath(AssetType type, const fs::path& name, bool addExtension)
    {
        const auto& info = GetTypeInfo().at(type);

        // For engine-internal asset types (fonts, shaders), check engine assets first
        fs::path enginePath = s_EngineAssetsRoot / info.directory / name;
        if (fs::exists(addExtension && !name.has_extension() && !info.extension.empty()
                ? fs::path(enginePath).replace_extension(info.extension)
                : enginePath))
        {
            fs::path path = enginePath;
            if (addExtension && !name.has_extension() && !info.extension.empty())
                path += info.extension;
            return path.lexically_normal();
        }

        // Fall back to project assets (if a project is loaded)
        if (s_HasProject)
        {
            fs::path path = s_AssetsRoot / info.directory / name;
            if (addExtension && !name.has_extension() && !info.extension.empty()) {
                path += info.extension;
            }
            return path.lexically_normal();
        }

        // No project loaded: return engine path as default
        fs::path path = enginePath;
        if (addExtension && !name.has_extension() && !info.extension.empty())
            path += info.extension;
        return path.lexically_normal();
    }

    fs::path FileSystem::EnginePath(const fs::path& relative) {
        return (s_EngineRoot / relative).lexically_normal();
    }

    fs::path FileSystem::ProjectPath(const fs::path& relative) {
        return (s_ProjectRoot / relative).lexically_normal();
    }

    fs::path FileSystem::AssetsPath(const fs::path& relative) {
        return (s_AssetsRoot / relative).lexically_normal();
    }

    fs::path FileSystem::EngineAssetsPath(const fs::path& relative) {
        return (s_EngineAssetsRoot / relative).lexically_normal();
    }

    fs::path FileSystem::ResolveAsset(const fs::path& relative)
    {
        // Check project assets first (user can override engine defaults)
        if (s_HasProject)
        {
            fs::path projectPath = s_AssetsRoot / relative;
            if (fs::exists(projectPath))
                return projectPath.lexically_normal();
        }

        // Fall back to engine assets
        fs::path enginePath = s_EngineAssetsRoot / relative;
        if (fs::exists(enginePath))
            return enginePath.lexically_normal();

        // Return project path as default (even if it doesn't exist)
        if (s_HasProject)
            return (s_AssetsRoot / relative).lexically_normal();

        return enginePath.lexically_normal();
    }

    // ---- Platform / Utility ----

    fs::path FileSystem::PlatformAssetsPath()
    {
        #if defined(_WIN32)
            const fs::path rel = fs::path("config") / "windows";
        #elif defined(__APPLE__)
            const fs::path rel = fs::path("config") / "macos";
        #else
            const fs::path rel = fs::path("config") / "linux";
        #endif

        // Project override first; engine fallback otherwise.
        if (s_HasProject)
        {
            fs::path projectPath = s_AssetsRoot / rel;
            if (fs::exists(projectPath))
                return projectPath.lexically_normal();
        }
        return (s_EngineAssetsRoot / rel).lexically_normal();
    }

    fs::path FileSystem::LogPath() {
        // Logs go alongside the project when one is loaded; otherwise next to the engine so the
        // launcher / pre-project boot still has somewhere to write.
        return s_HasProject ? ProjectPath("Logs") : EnginePath("Logs");
    }

    bool FileSystem::Exists(const fs::path& path) {
        return fs::exists(path);
    }

    size_t FileSystem::FileSize(const fs::path& path) {
        return fs::exists(path) ? fs::file_size(path) : 0;
    }

    bool FileSystem::Validate(const fs::path& path) {
        return Exists(path) && path.extension() != ".tmp";
    }

    AssetType FileSystem::ClassifyFileType(const fs::path& path)
    {
        static const std::unordered_map<std::string, AssetType> extensionMap = {
            { ".fbx",     AssetType::Model    },
            { ".obj",     AssetType::Model    },
            { ".gltf",    AssetType::Model    },
            { ".glb",     AssetType::Model    },
            { ".dae",     AssetType::Model    },
            { ".blend",   AssetType::Model    },
            { ".md5mesh", AssetType::Model    },
            { ".png",     AssetType::Texture  },
            { ".jpg",     AssetType::Texture  },
            { ".tga",     AssetType::Texture  },
            { ".mat",     AssetType::Material },
            { ".physmat", AssetType::PhysicsMaterial },
            // .slang carries its stage in a [shader("...")] attribute, not the extension; the importer
            // resolves it via reflection. Shared common/*.slang include modules have no [shader] entry,
            // so the importer skips them (no standalone artifact).
            { ".slang",   AssetType::Shader   },
            { ".ttf",     AssetType::Font     },
            { ".luth",    AssetType::Scene    },
            { ".anim",    AssetType::Animation },
            { ".hdr",     AssetType::Environment },
        };

        std::string ext = path.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
            [](unsigned char c) { return std::tolower(c); });

        auto it = extensionMap.find(ext);
        AssetType type = (it != extensionMap.end()) ? it->second : AssetType::None;

        // common/*.slang are import-only modules (like common/*.glsl includes); compiling a no-entry
        // module standalone collides in Slang's cache; consumers resolve the import from disk. Skip it.
        if (type == AssetType::Shader && ext == ".slang" && path.parent_path().filename() == "common")
            return AssetType::None;

        return type;
    }

    void FileSystem::CreateDirectories(const fs::path& path) {
        fs::create_directories(path);
    }

    void FileSystem::EnsureBaseStructure()
    {
        if (!s_HasProject) return;

        for (const auto& [type, info] : GetTypeInfo()) {
            if (AssetDatabase::SourcesReadOnly()) break;
            CreateDirectories(s_AssetsRoot / info.directory);
        }
        CreateDirectories(LogPath());
    }

    const std::unordered_map<AssetType, FileSystem::ResourceTypeInfo>& FileSystem::GetTypeInfo()
    {
        static const std::unordered_map<AssetType, ResourceTypeInfo> typeInfo = {
            { AssetType::Model,    { "Model",    "models",    ".fbx",  Vec4(0.4f, 0.8f, 1.0f, 1.0f) } },
            { AssetType::Texture,  { "Texture",  "textures",  ".png",  Vec4(0.8f, 0.6f, 0.2f, 1.0f) } },
            { AssetType::Material,        { "Material",        "materials",        ".mat",     Vec4(0.2f, 0.9f, 0.4f, 1.0f) } },
            { AssetType::PhysicsMaterial, { "Physics Material", "physics_materials", ".physmat", Vec4(0.95f, 0.55f, 0.2f, 1.0f) } },
            { AssetType::Shader,          { "Shader",          "shaders",          ".glsl",    Vec4(0.9f, 0.3f, 0.3f, 1.0f) } },
            { AssetType::Font,      { "Font",      "fonts",      ".ttf",  Vec4(0.5f, 0.5f, 0.5f, 1.0f) } },
            { AssetType::Scene,     { "Scene",     "scenes",     ".luth", Vec4(0.6f, 0.4f, 0.9f, 1.0f) } },
            { AssetType::Animation, { "Animation", "animations", ".anim", Vec4(0.3f, 0.8f, 0.7f, 1.0f) } },
        };
        return typeInfo;
    }
}
