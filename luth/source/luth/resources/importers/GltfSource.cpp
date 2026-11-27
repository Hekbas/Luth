#include "luthpch.h"
#include "luth/resources/importers/GltfSource.h"
#include "luth/core/diagnostics/Log.h"

#include <assimp/scene.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <functional>
#include <unordered_set>

namespace Luth
{
    namespace
    {
        using json = nlohmann::json;

        // Read by ModelImporter, through Assimp or from the JSON. KHR_texture_transform is reported per texture instead.
        constexpr const char* k_Supported[] = {
            "KHR_materials_pbrSpecularGlossiness", "KHR_materials_specular", "KHR_materials_sheen",
            "KHR_materials_clearcoat", "KHR_materials_transmission", "KHR_materials_volume", "KHR_materials_ior",
            "KHR_materials_emissive_strength", "KHR_lights_punctual", "KHR_texture_transform",
        };

        bool IsSupported(const std::string& name)
        {
            return std::any_of(std::begin(k_Supported), std::end(k_Supported), [&](const char* s) { return name == s; });
        }

        json ReadRoot(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in) return {};
            u32 header[5] = {};   // .glb: magic, version, length, then the JSON chunk's length and type
            in.read(reinterpret_cast<char*>(header), sizeof(header));
            if (in.gcount() == sizeof(header) && std::memcmp(header, "glTF", 4) == 0)
            {
                std::error_code ec;
                const auto size = std::filesystem::file_size(path, ec);
                if (ec || header[3] > size) return {};
                std::string text(header[3], '\0');
                in.read(text.data(), (std::streamsize)text.size());
                return json::parse(text, nullptr, /*allow_exceptions*/ false);
            }
            in.clear();
            in.seekg(0);
            return json::parse(in, nullptr, /*allow_exceptions*/ false);
        }

        const json* Member(const json& obj, const char* key)
        {
            if (!obj.is_object()) return nullptr;
            const auto it = obj.find(key);
            return it != obj.end() ? &*it : nullptr;
        }

        const json* Item(const json& root, const char* array, i64 index)
        {
            const json* a = Member(root, array);
            return (a && a->is_array() && index >= 0 && index < (i64)a->size()) ? &(*a)[index] : nullptr;
        }

        i64 Index(const json* v) { return (v && v->is_number_unsigned()) ? v->get<i64>() : -1; }

        // invariant: the order Assimp numbers materials in, which is first use (its dictionaries load on reference):
        // the scene's nodes depth first with a node's children before its mesh, then skin joints, then animated nodes.
        std::vector<i32> MaterialsByFirstUse(const json& root)
        {
            std::vector<i32> order;
            std::unordered_set<i64> nodesSeen, meshesSeen, materialsSeen;

            std::function<void(i64)> visitNode = [&](i64 n) {
                const json* node = Item(root, "nodes", n);
                if (!node || !nodesSeen.insert(n).second) return;
                if (const json* children = Member(*node, "children"); children && children->is_array())
                    for (const json& c : *children) visitNode(Index(&c));
                const i64 m = Index(Member(*node, "mesh"));
                const json* mesh = Item(root, "meshes", m);
                if (!mesh || !meshesSeen.insert(m).second) return;
                if (const json* prims = Member(*mesh, "primitives"); prims && prims->is_array())
                    for (const json& p : *prims)
                        if (const i64 mat = Index(Member(p, "material")); Item(root, "materials", mat) && materialsSeen.insert(mat).second)
                            order.push_back((i32)mat);
            };

            const i64 sceneIndex = std::max<i64>(Index(Member(root, "scene")), 0);
            if (const json* scene = Item(root, "scenes", sceneIndex))
                if (const json* nodes = Member(*scene, "nodes"); nodes && nodes->is_array())
                    for (const json& n : *nodes) visitNode(Index(&n));
            if (const json* skins = Member(root, "skins"); skins && skins->is_array())
                for (const json& s : *skins)
                    if (const json* joints = Member(s, "joints"); joints && joints->is_array())
                        for (const json& j : *joints) visitNode(Index(&j));
            if (const json* anims = Member(root, "animations"); anims && anims->is_array())
                for (const json& a : *anims)
                    if (const json* channels = Member(a, "channels"); channels && channels->is_array())
                        for (const json& c : *channels)
                            if (const json* target = Member(c, "target")) visitNode(Index(Member(*target, "node")));
            return order;
        }

        std::string NameOf(const json& material)
        {
            const json* n = Member(material, "name");
            return (n && n->is_string()) ? n->get<std::string>() : std::string();
        }
    }

    GltfSource GltfSource::Load(const std::filesystem::path& path, const aiScene* scene)
    {
        GltfSource src;
        src.m_Root = ReadRoot(path);
        if (!src.m_Root.is_object())
        {
            LH_LOG(Assets, warn, "ModelImporter: '{}' is not valid JSON or UTF-8; its materials come from Assimp alone",
                path.filename().string());
            src.m_Root = json::object();
            return src;
        }

        std::vector<std::string> names(scene->mNumMaterials);
        for (u32 i = 0; i < scene->mNumMaterials; ++i)
        {
            aiString n;
            if (scene->mMaterials[i]->Get(AI_MATKEY_NAME, n) == AI_SUCCESS) names[i] = n.C_Str();
        }

        // Trust the order only when it accounts for every material (Assimp appends one default) under its own name.
        std::vector<i32> order = MaterialsByFirstUse(src.m_Root);
        bool matches = order.size() + 1 == names.size();
        for (size_t i = 0; matches && i < order.size(); ++i)
            matches = names[i] == NameOf(*Item(src.m_Root, "materials", order[i]));
        if (!matches)
        {
            // Names that occur once on both sides still match.
            LH_LOG(Assets, warn, "ModelImporter: '{}' materials matched to their source by name only",
                path.filename().string());
            order.assign(names.size(), -1);
            const json* mats = Member(src.m_Root, "materials");
            for (size_t i = 0; mats && mats->is_array() && i < names.size(); ++i)
            {
                if (names[i].empty() || std::count(names.begin(), names.end(), names[i]) != 1) continue;
                i32 found = -1, hits = 0;
                for (size_t j = 0; j < mats->size(); ++j)
                    if (NameOf((*mats)[j]) == names[i]) { found = (i32)j; ++hits; }
                if (hits == 1) order[i] = found;
            }
        }
        src.m_JsonIndex = std::move(order);
        return src;
    }

    const nlohmann::json* GltfSource::Material(u32 aiMaterialIndex) const
    {
        return aiMaterialIndex < m_JsonIndex.size() ? Item(m_Root, "materials", m_JsonIndex[aiMaterialIndex]) : nullptr;
    }

    const nlohmann::json* GltfSource::Extension(u32 aiMaterialIndex, const char* name) const
    {
        const json* mat  = Material(aiMaterialIndex);
        const json* exts = mat ? Member(*mat, "extensions") : nullptr;
        return exts ? Member(*exts, name) : nullptr;
    }

    std::vector<std::string> GltfSource::UnsupportedMaterialExtensions(u32 aiMaterialIndex) const
    {
        std::vector<std::string> out;
        const json* mat  = Material(aiMaterialIndex);
        const json* exts = mat ? Member(*mat, "extensions") : nullptr;
        if (exts && exts->is_object())
            for (const auto& [name, _] : exts->items())
                if (!IsSupported(name)) out.push_back(name);
        return out;
    }

    std::vector<std::string> GltfSource::UnsupportedFileExtensions() const
    {
        std::unordered_set<std::string> named;
        for (u32 i = 0; i < (u32)m_JsonIndex.size(); ++i)
            for (std::string& e : UnsupportedMaterialExtensions(i)) named.insert(std::move(e));

        std::vector<std::string> out;
        if (const json* used = Member(m_Root, "extensionsUsed"); used && used->is_array())
            for (const json& e : *used)
                if (e.is_string() && !IsSupported(e.get<std::string>()) && !named.count(e.get<std::string>()))
                    out.push_back(e.get<std::string>());
        return out;
    }
}
