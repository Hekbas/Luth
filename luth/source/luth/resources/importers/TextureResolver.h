#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <array>

namespace fs = std::filesystem;

namespace Luth
{
    class ProjectTextureIndex;

    // Common sibling directory names DCCs drop textures into, relative to the model. Shared by the
    // resolver and AssetDatabase::IngestFile so discovery and binding agree on where to look.
    inline constexpr std::array<const char*, 10> k_CommonTextureDirs = {
        "textures", "Textures", "texture", "Texture", "tex", "Tex", "maps", "Maps", "images", "Images"
    };

    struct ResolveResult
    {
        fs::path ResolvedPath;   // Empty if not found
        std::string Strategy;    // direct, filename_in_parent, sibling_dir, recursive, ext_swap,
                                 // case_insensitive, index_filename, index_stem, fuzzy, external
    };

    // Locate a texture referenced by Assimp, widening from exact-local to project-wide fuzzy:
    //   1 direct           modelDir / assimpPath (exact relative path from the DCC), when inside the project
    //     external         the same path, an image outside the project: the caller adopts it (TextureAdopter)
    //   2 filename_in_parent modelDir / filename (strips absolute DCC paths to their basename)
    //   3 sibling_dir      modelDir / <common>/ filename
    //   4 recursive        any file under modelDir with matching filename (depth <= 3)
    //   5 ext_swap         same stem, any image extension, in modelDir + common dirs (.tga vs .png)
    //   6 case_insensitive filename match ignoring case, under modelDir (depth <= 3)
    //   7 index_filename   project-wide exact filename (reaches parent/sibling/nested), nearest wins
    //   8 index_stem       project-wide stem, extension-agnostic
    //   9 fuzzy            project-wide stem-similarity (renamed exports); caller logs the pairing
    // Strategies 7-9 require the ProjectTextureIndex; pass nullptr for the filesystem-only path.
    ResolveResult ResolveTexturePath(const fs::path& modelDir, const std::string& assimpPath,
                                     const ProjectTextureIndex* index = nullptr);

    // False for a file outside the model's folder, the project's assets and the engine's. Such a file cannot be
    // referenced: the project scan never sees it, so its id would be dead on the next launch.
    bool IsInsideProject(const fs::path& file, const fs::path& modelDir);

    // Finds or makes the project file that stands for a texture the project cannot reference where it is (outside it,
    // or in a format the scan does not register). Names never decide: unrelated textures share names like diffuse.png,
    // and others collide once converted. Each adopted file keeps a hash of its source in its .meta ("adopted_from"),
    // so a reimport finds it again whatever was done to it since; a source that changed comes in as a new copy.
    class TextureAdopter
    {
    public:
        TextureAdopter(fs::path textureDir, const ProjectTextureIndex* index)
            : m_TextureDir(std::move(textureDir)), m_Index(index) {}

        // Empty when the file is not an image the engine can decode.
        fs::path Adopt(const fs::path& file);

    private:
        void Scan();

        fs::path m_TextureDir;
        const ProjectTextureIndex* m_Index;
        std::unordered_map<std::string, fs::path> m_BySource;   // source hash -> the file adopted for it
        bool m_Scanned = false;
    };

    // Copies a texture into destDir and returns the copy (empty on failure). Only a file that decodes as an image
    // comes in; a format the project scan does not register is converted to PNG. An identical file is reused, a
    // different one of that name is kept and the copy gets a suffix.
    fs::path CopyIntoProject(const fs::path& file, const fs::path& destDir);
}
