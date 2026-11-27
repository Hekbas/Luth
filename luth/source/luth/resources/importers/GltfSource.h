#pragma once

#include "luth/core/types/LuthMath.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

struct aiScene;

namespace Luth
{
    // The glTF JSON beside Assimp's view of it: material values Assimp drops (specularFactor 0) or defaults differently
    // from the specification (emissiveStrength), and the extensions it skips without a word.
    class GltfSource
    {
    public:
        // Reads a .gltf or the JSON chunk of a .glb and matches its materials to `scene`'s. Anything unreadable leaves
        // the source empty: every lookup then returns null and the import runs on Assimp's values alone.
        static GltfSource Load(const std::filesystem::path& path, const aiScene* scene);

        // The JSON of an aiScene material; null for Assimp's appended default material and when nothing matched.
        const nlohmann::json* Material(u32 aiMaterialIndex) const;
        // A material's extension object, or null.
        const nlohmann::json* Extension(u32 aiMaterialIndex, const char* name) const;

        // Extensions of one material that the importer does not read.
        std::vector<std::string> UnsupportedMaterialExtensions(u32 aiMaterialIndex) const;
        // Extensions the file declares that neither a listed material nor the importer accounts for.
        std::vector<std::string> UnsupportedFileExtensions() const;

    private:
        nlohmann::json   m_Root;
        std::vector<i32> m_JsonIndex;   // aiScene material index -> index in the file's "materials", -1 = none
    };
}
