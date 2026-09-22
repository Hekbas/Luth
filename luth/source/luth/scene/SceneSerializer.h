#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace Luth
{
    class Scene;
    class Entity;

    class SceneSerializer
    {
    public:
        // File I/O: delegates to the string variants below.
        static bool Save(const Scene& scene, const std::filesystem::path& path);
        static bool Load(Scene& scene, const std::filesystem::path& path);

        // In-memory I/O: used for play-mode scene snapshot/restore. LoadFromString with preserveAssets=true
        // keeps Scene::m_HeldAssets alive across the clear, avoiding an AssetManager reload.
        static std::string SaveToString(const Scene& scene);
        static bool LoadFromString(Scene& scene, std::string_view json, bool preserveAssets = false);

        // One entity and its descendants (parents first), with exactly the component coverage of a scene
        // file, plus trailing {"inbound": ...} records for references from outside the subtree into it, which
        // a restore re-points at the recreated entities. Undo, duplicate and instantiate snapshots use these.
        static nlohmann::json SerializeEntitySubtree(Entity root);
        static void DeserializeEntitySubtree(Scene& scene, const nlohmann::json& snapshot);

        // Version 1 scenes predate photometric units and kept the sky weight in the project's render.json.
        // RenderSettingsIO hands that legacy weight over so a v1 load can fold it into the scene's sky.
        static void SetLegacySkyIntensity(f32 iblIntensity);
        static f32  GetLegacySkyIntensity();
    };
}
