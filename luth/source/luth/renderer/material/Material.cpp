#include "luthpch.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/PhotometricUnits.h"
#include "luth/resources/AssetDatabase.h"

namespace Luth
{
    void Material::SetShader(const UUID& uuid)
    {
        m_ShaderUUID = uuid;
        InitializeStorage();
    }

    void Material::UpdateGPUData()
    {
        // Slot 0 is the reserved null (1x1 white) texture; BindlessOrNull coerces the
        // "not registered" sentinel returned by VKTexture::GetBindlessIndex() back to 0
        // so the SSBO never carries an out-of-range value.
        auto GetIndex = [&](MapType type) -> u32 {
            auto tex = GetTextureByType(type);
            return tex ? BindlessOrNull(tex->GetBindlessIndex()) : 0u;
        };

        // MapType::Metalness slot maps to metalRoughIndex (glTF packs metal+rough into one texture).
        m_GPUData.diffuseIndex     = GetIndex(MapType::Diffuse);
        m_GPUData.normalIndex      = GetIndex(MapType::Normal);
        m_GPUData.metalRoughIndex  = GetIndex(MapType::Metalness);
        m_GPUData.occlusionIndex   = GetIndex(MapType::Occlusion);
        m_GPUData.emissiveIndex    = GetIndex(MapType::Emissive);
        m_GPUData.subsurfaceIndex  = GetIndex(MapType::Subsurface);
        m_GPUData.heightIndex      = GetIndex(MapType::Height);
        m_GPUData.thicknessIndex   = GetIndex(MapType::Thickness);
        m_GPUData.decalIndex       = GetIndex(MapType::Decal);

        // Declared graph textures: resolve each canonical slot's property UUID -> bindless index (mirrors the
        // fixed maps). Runs per frame, so async-loaded textures resolve next frame; empty for a non-graph material.
        m_GraphTexParams.assign(m_GraphTexSlots.size(), 0u);
        for (size_t k = 0; k < m_GraphTexSlots.size(); ++k)
            if (const MaterialProperty* p = FindProperty(m_Graph, m_GraphTexSlots[k]); p && p->texture.IsValid())
                if (auto tex = AssetManager::GetAsset<Texture>(p->texture))
                    m_GraphTexParams[k] = BindlessOrNull(tex->GetBindlessIndex());

        // metalness/roughness are direct GPUData fields (set via accessors / deserialize); the legacy
        // u_* uniform channel never reached the GPU (no Set-1 block in pbr). alphaCutoff stays derived.
        m_GPUData.alphaCutoff = (m_RenderMode == RenderMode::Cutout) ? m_AlphaCutoff : 0.0f;

        // Flags layout documented on GPUMaterialData. Existing bits 0-4 unchanged for byte-identical
        // shader behavior; bits 5-7 land the new HAS_* signals; UV indices shift to bits 16-23.
        m_GPUData.flags = 0;
        auto SetHas = [&](MapType type, u32 bit) {
            if (GetTextureByType(type) && IsUseMapEnabled(type))
                m_GPUData.flags |= (1u << bit);
        };
        SetHas(MapType::Normal,     0);
        SetHas(MapType::Metalness,  1);
        SetHas(MapType::Occlusion,  2);
        SetHas(MapType::Diffuse,    3);
        SetHas(MapType::Emissive,   4);
        SetHas(MapType::Subsurface, 5);
        SetHas(MapType::Height,     6);
        SetHas(MapType::Thickness,  7);

        auto PackUV = [&](MapType type, u32 bitOffset) {
            auto idx = GetUVIndex(type);
            if (idx.has_value())
                m_GPUData.flags |= ((idx.value() & 0x3u) << bitOffset);
        };
        PackUV(MapType::Diffuse,   16);
        PackUV(MapType::Normal,    18);
        PackUV(MapType::Metalness, 20);
        PackUV(MapType::Occlusion, 22);
        PackUV(MapType::Emissive,  26);

        // bits 8-15: RT graph eval variant (0 = stock decode; raster uses a per-material shader instead).
        m_GPUData.flags |= (m_GraphVariant & 0xFFu) << 8;
        // bit 24: blended coverage (rays test it stochastically; shadow rays never see the instance).
        if (m_RenderMode == RenderMode::Transparent || m_RenderMode == RenderMode::Fade) m_GPUData.flags |= (1u << 24);
        // bit 25: thin-walled transmission (only meaningful while the material transmits).
        if (m_ThinWalled && m_GPUData.transmission > 0.0f) m_GPUData.flags |= (1u << 25);
        // bit 28: raster fetches keep the extent's own mip bias.
        if (m_StableMips) m_GPUData.flags |= (1u << 28);
    }

    void Material::RefreshDeadEmissiveMap()
    {
        m_DeadEmissiveMap = false;
        if (!IsUseMapEnabled(MapType::Emissive)) return;
        for (const MapInfo& m : m_Maps)
            if (m.type == MapType::Emissive)
            {
                m_DeadEmissiveMap = m.Uuid.IsValid() && !AssetManager::GetAsset<Texture>(m.Uuid) && !AssetDatabase::Exists(m.Uuid);
                return;
            }
    }

    GPUMaterialData Material::UploadData() const
    {
        GPUMaterialData d = m_GPUData;
        if (d.emissive.x + d.emissive.y + d.emissive.z > 0.0f && HasDeadEmissiveMap())
            d.emissive = Vec4(0.0f, 0.0f, 0.0f, d.emissive.w);
        return d;
    }

    // v2: colour factors are linear and the emissive strength is luminance in nits (factor x strength); graph
    // emission is a colour multiplied by that strength. see PhotometricUnits.h
    // v3: metal/rough factors multiply the metal-rough texel (glTF); earlier files had the texel replace them.
    static constexpr int kMaterialVersion = 3;

    // Does the graph write the emissive channel (Output or MakeLayer slot 5)? Before v2 that channel ignored
    // the strength, so the migration must set the strength rather than scale it.
    static bool GraphDrivesEmissive(const MaterialGraph& g)
    {
        for (const MatLink& l : g.links)
        {
            if (l.toSlot != 5) continue;
            for (const MatNode& n : g.nodes)
                if (n.id == l.toNode && (n.type == MatNodeType::Output || n.type == MatNodeType::MakeLayer))
                    return true;
        }
        return false;
    }

    void Material::Serialize(nlohmann::json& json) const
    {
        LH_PROFILE_FUNCTION();
        json["version"] = kMaterialVersion;
        json["shader"] = m_ShaderUUID.ToString();
        if (m_GraphShaderUUID.IsValid())
            json["graph_shader"] = m_GraphShaderUUID.ToString();   // only present when the material carries a graph
        if (HasGraph())
        {
            nlohmann::json g;
            for (const auto& n : m_Graph.nodes)
            {
                nlohmann::json nj = { {"id", n.id}, {"type", static_cast<int>(n.type)},
                    {"value", { n.value.x, n.value.y, n.value.z, n.value.w }},
                    {"tex", n.tex}, {"pos", { n.pos.x, n.pos.y }} };
                // Exposed-parameter keys only when set: unexposed graphs serialize byte-identical.
                if (!n.name.empty())  nj["name"]  = n.name;
                if (!n.group.empty()) nj["group"] = n.group;
                if (n.ui != 0)        nj["ui"]    = n.ui;
                if (!n.code.empty())  nj["code"]  = n.code;
                g["nodes"].push_back(std::move(nj));
            }
            for (const auto& l : m_Graph.links)
                g["links"].push_back({ {"from", l.fromNode}, {"fromSlot", l.fromSlot},
                    {"to", l.toNode}, {"toSlot", l.toSlot} });
            json["graph"] = std::move(g);
        }

        // Declared Blackboard properties: top-level (independent of the node graph) so a declared-but-unwired
        // property still round-trips. Absent -> empty on load. Keys only when set (unused graphs stay byte-stable).
        if (!m_Graph.properties.empty())
        {
            nlohmann::json pj = nlohmann::json::array();
            for (const auto& p : m_Graph.properties)
            {
                nlohmann::json e = { {"id", p.id}, {"type", static_cast<int>(p.type)}, {"ui", p.uiKind},
                    {"value", { p.value.x, p.value.y, p.value.z, p.value.w }} };
                if (!p.name.empty())     e["name"]    = p.name;
                if (!p.group.empty())    e["group"]   = p.group;
                if (p.texture.IsValid()) e["texture"] = p.texture.ToString();
                pj.push_back(std::move(e));
            }
            json["properties"] = std::move(pj);
        }

        json["render_mode"] = static_cast<int>(m_RenderMode);
        json["alpha_cutoff"] = m_AlphaCutoff;
        json["blend_src"] = static_cast<int>(m_BlendSrc);
        json["blend_dst"] = static_cast<int>(m_BlendDst);
        json["alpha_from_diffuse"] = static_cast<int>(m_AlphaFromDiffuse);
        json["cull_mode"] = static_cast<int>(m_CullMode);

        json["color"] = { m_GPUData.color.r, m_GPUData.color.g, m_GPUData.color.b, m_GPUData.color.a };

        // Emissive (rgb = linear factor, a = HDR strength); direct GPUData field like color.
        json["emissive"] = { m_GPUData.emissive.r, m_GPUData.emissive.g,
                             m_GPUData.emissive.b, m_GPUData.emissive.a };

        // Metalness/roughness: direct GPUData fields (the u_* uniform channel is dead).
        json["metalness"] = m_GPUData.metalness;
        json["roughness"] = m_GPUData.roughness;

        // Dielectric specular F0 weight: written only when not the physical default (1.0), so pre-feature .mat stays byte-stable.
        if (m_GPUData.surfaceExt.x != 1.0f) json["specular"] = m_GPUData.surfaceExt.x;

        // glTF normalTexture.scale / occlusionTexture.strength: written only when not 1, so most files stay byte-stable.
        if (m_GPUData.surfaceExt.z != 1.0f) json["normal_scale"] = m_GPUData.surfaceExt.z;
        if (m_GPUData.surfaceExt.w != 1.0f) json["occlusion_strength"] = m_GPUData.surfaceExt.w;

        // Shading-model factors: written only when non-default, so materials that use neither stay byte-stable.
        if (m_GPUData.clearcoat != 0.0f)          json["clearcoat"] = m_GPUData.clearcoat;
        if (m_GPUData.clearcoatRoughness != 0.0f) json["clearcoat_roughness"] = m_GPUData.clearcoatRoughness;
        if (m_GPUData.anisotropy != 0.0f)         json["anisotropy"] = m_GPUData.anisotropy;
        if (m_GPUData.anisotropyRotation != 0.0f) json["anisotropy_rotation"] = m_GPUData.anisotropyRotation;

        // Dielectric transmission: written only when non-default (glass materials), pre-feature .mat stays byte-stable.
        if (m_GPUData.ior != 1.5f)                json["ior"] = m_GPUData.ior;
        if (m_GPUData.transmission != 0.0f)       json["transmission"] = m_GPUData.transmission;
        if (m_GPUData.thickness != 0.0f)          json["thickness"] = m_GPUData.thickness;
        if (m_GPUData.transmission != 0.0f)       json["thinWalled"] = m_ThinWalled;
        if (m_StableMips)                         json["stableMips"] = true;
        const Vec4& att = m_GPUData.attenuation;
        if (att.x != 1.0f || att.y != 1.0f || att.z != 1.0f || att.w != 0.0f)
            json["attenuation"] = { att.x, att.y, att.z, att.w };

        // Sheen: written only when a non-black color is set (roughness rides along), so sheen-free
        // materials stay byte-stable. A black sheenColor takes the BRDF fast path, so roughness is moot.
        const Vec4& sh = m_GPUData.sheen;
        if (sh.x != 0.0f || sh.y != 0.0f || sh.z != 0.0f)
        {
            json["sheenColor"]     = { sh.x, sh.y, sh.z };
            json["sheenRoughness"] = sh.w;
        }

        // Subsurface: written only when a non-black color is set (radius rides along), so SSS-free
        // materials stay byte-stable (black subsurfaceColor takes the BRDF fast path).
        const Vec4& ss = m_GPUData.subsurface;
        if (ss.x != 0.0f || ss.y != 0.0f || ss.z != 0.0f)
        {
            json["subsurfaceColor"]     = { ss.x, ss.y, ss.z };
            json["subsurfaceRadius"]    = ss.w;
            json["subsurfaceThickness"] = m_GPUData.surfaceExt.y;
        }

        // Serialize Uniforms
        nlohmann::json uniformsJson;
        auto shader = GetShader();
        if (shader && !m_UniformStorage.empty())
        {
            for (const auto& [bufferName, buffer] : shader->GetBuffers())
            {
                for (const auto& [name, uniform] : buffer.Uniforms)
                {
                    if (uniform.Offset + uniform.Size > m_UniformStorage.size()) continue;
                    
                    const uint8_t* ptr = m_UniformStorage.data() + uniform.Offset;
                    
                    switch (uniform.Type)
                    {
                        case ShaderDataType::Float:  uniformsJson[name] = *(float*)ptr; break;
                        case ShaderDataType::Float2: uniformsJson[name] = { ((float*)ptr)[0], ((float*)ptr)[1] }; break;
                        case ShaderDataType::Float3: uniformsJson[name] = { ((float*)ptr)[0], ((float*)ptr)[1], ((float*)ptr)[2] }; break;
                        case ShaderDataType::Float4: uniformsJson[name] = { ((float*)ptr)[0], ((float*)ptr)[1], ((float*)ptr)[2], ((float*)ptr)[3] }; break;
                        case ShaderDataType::Int:    uniformsJson[name] = *(int*)ptr; break;
                        case ShaderDataType::Bool:   uniformsJson[name] = *(bool*)ptr; break;
                        default: break;
                    }
                }
            }
        }
        else if (!m_CachedUniformJSON.empty())
        {
            uniformsJson = m_CachedUniformJSON;
        }
        json["uniforms"] = uniformsJson;

        json["textures"] = nlohmann::json::array();
        for (const auto& tex : m_Maps) {
            nlohmann::json texJson;
            texJson["type"] = static_cast<int>(tex.type);
            texJson["uuid"] = tex.Uuid.ToString();
            texJson["uv"] = tex.uvIndex;
            texJson["useTexture"] = tex.useTexture;
            json["textures"].push_back(texJson);
        }
    }

    void Material::Deserialize(const nlohmann::json& json)
    {
        LH_PROFILE_FUNCTION();
        m_ShaderUUID = UUID::FromString(json["shader"].get<std::string>());
        m_GraphShaderUUID = json.contains("graph_shader")
            ? UUID::FromString(json["graph_shader"].get<std::string>()) : UUID::Invalid();

        m_Graph = {};
        if (json.contains("graph") && json["graph"].is_object())
        {
            const auto& g = json["graph"];
            if (g.contains("nodes"))
                for (const auto& n : g["nodes"])
                {
                    MatNode node;
                    node.id   = n.value("id", 0u);
                    node.type = static_cast<MatNodeType>(n.value("type", 0));
                    if (n.contains("value") && n["value"].is_array() && n["value"].size() == 4)
                        node.value = Vec4(n["value"][0], n["value"][1], n["value"][2], n["value"][3]);
                    node.tex  = n.value("tex", 0u);
                    if (n.contains("pos") && n["pos"].is_array() && n["pos"].size() == 2)
                        node.pos = Vec2(n["pos"][0], n["pos"][1]);
                    node.name  = n.value("name",  std::string{});
                    node.group = n.value("group", std::string{});
                    node.ui    = static_cast<u8>(n.value("ui", 0));
                    node.code  = n.value("code",  std::string{});
                    m_Graph.nodes.push_back(node);
                }
            if (g.contains("links"))
                for (const auto& l : g["links"])
                {
                    MatLink link;
                    link.fromNode = l.value("from", 0u);
                    link.fromSlot = static_cast<u8>(l.value("fromSlot", 0));
                    link.toNode   = l.value("to", 0u);
                    link.toSlot   = static_cast<u8>(l.value("toSlot", 0));
                    m_Graph.links.push_back(link);
                }
        }

        // Declared Blackboard properties (top-level; read independent of the "graph" block so a properties-only
        // material still restores them). m_Graph was reset above, so an absent array leaves properties empty.
        if (json.contains("properties") && json["properties"].is_array())
            for (const auto& e : json["properties"])
            {
                MaterialProperty p;
                p.id     = e.value("id", 0u);
                p.type   = static_cast<MatPropType>(e.value("type", 0));
                p.uiKind = static_cast<u8>(e.value("ui", 0));
                if (e.contains("value") && e["value"].is_array() && e["value"].size() == 4)
                    p.value = Vec4(e["value"][0], e["value"][1], e["value"][2], e["value"][3]);
                p.name  = e.value("name",  std::string{});
                p.group = e.value("group", std::string{});
                if (e.contains("texture")) p.texture = UUID::FromString(e["texture"].get<std::string>());
                m_Graph.properties.push_back(p);
            }

        if (json.contains("uniforms"))
            m_CachedUniformJSON = json["uniforms"];

        InitializeStorage();

        m_RenderMode = static_cast<RenderMode>(json.value("render_mode", 0));
        m_AlphaCutoff = json.value("alpha_cutoff", 0.5f);
        m_BlendSrc = static_cast<BlendFactor>(json.value("blend_src",
            static_cast<int>(BlendFactor::SrcAlpha)));
        m_BlendDst = static_cast<BlendFactor>(json.value("blend_dst",
            static_cast<int>(BlendFactor::OneMinusSrcAlpha)));
        m_AlphaFromDiffuse = static_cast<bool>(json.value("alpha_from_diffuse", 0));
        m_CullMode = static_cast<CullMode>(json.value("cull_mode", static_cast<int>(CullMode::Back)));

        if (json.contains("color") && json["color"].is_array() && json["color"].size() == 4)
            m_GPUData.color = Vec4(json["color"][0], json["color"][1], json["color"][2], json["color"][3]);
        else if (m_CachedUniformJSON.is_object() && m_CachedUniformJSON.contains("u_AlbedoColor")
                 && m_CachedUniformJSON["u_AlbedoColor"].is_array() && m_CachedUniformJSON["u_AlbedoColor"].size() == 4)
        {
            // Legacy import: base color landed in the dead u_* uniform channel. Recover it.
            const auto& c = m_CachedUniformJSON["u_AlbedoColor"];
            m_GPUData.color = Vec4(c[0], c[1], c[2], c[3]);
        }

        // Metalness/roughness: direct fields; fall back to the legacy (dead) u_* uniform JSON so
        // materials imported before these became direct fields recover their factors.
        f32 legacyMetal = m_GPUData.metalness, legacyRough = m_GPUData.roughness;
        if (m_CachedUniformJSON.is_object())
        {
            legacyMetal = m_CachedUniformJSON.value("u_Metalness", legacyMetal);
            legacyRough = m_CachedUniformJSON.value("u_Roughness", legacyRough);
        }
        m_GPUData.metalness = json.value("metalness", legacyMetal);
        m_GPUData.roughness = json.value("roughness", legacyRough);

        // Shading-model factors (0-default; absent key => inert, so pre-feature .mat files are unchanged).
        m_GPUData.clearcoat          = json.value("clearcoat", 0.0f);
        m_GPUData.clearcoatRoughness = json.value("clearcoat_roughness", 0.0f);
        m_GPUData.anisotropy         = json.value("anisotropy", 0.0f);
        m_GPUData.anisotropyRotation = json.value("anisotropy_rotation", 0.0f);

        // Dielectric transmission (defaults keep glass inert; absent keys reset explicitly so a reused
        // Material can't inherit a prior load's glass factors).
        m_GPUData.ior          = json.value("ior", 1.5f);
        m_GPUData.transmission = json.value("transmission", 0.0f);
        m_GPUData.thickness    = json.value("thickness", 0.0f);
        // Absent = thin-walled: every pane authored before the mode existed is an open sheet, not a closed volume.
        m_ThinWalled           = json.value("thinWalled", true);
        m_StableMips           = json.value("stableMips", false);
        if (json.contains("attenuation") && json["attenuation"].is_array() && json["attenuation"].size() == 4)
            m_GPUData.attenuation = Vec4(json["attenuation"][0], json["attenuation"][1],
                                         json["attenuation"][2], json["attenuation"][3]);
        else
            m_GPUData.attenuation = Vec4(1.0f, 1.0f, 1.0f, 0.0f);

        // Sheen (absent keys => inert black/0, reset explicitly so a reused Material can't inherit prior sheen).
        if (json.contains("sheenColor") && json["sheenColor"].is_array() && json["sheenColor"].size() == 3)
            m_GPUData.sheen = Vec4(json["sheenColor"][0], json["sheenColor"][1], json["sheenColor"][2],
                                   json.value("sheenRoughness", 0.0f));
        else
            m_GPUData.sheen = Vec4(0.0f, 0.0f, 0.0f, json.value("sheenRoughness", 0.0f));

        // Subsurface (absent keys => inert black/0, reset explicitly so a reused Material can't inherit prior SSS).
        // subsurfaceRadius reads the new key, falling back to the legacy scatterRadius so pre-rename .mat files load.
        f32 subRadius = json.value("subsurfaceRadius", json.value("scatterRadius", 0.0f));
        if (json.contains("subsurfaceColor") && json["subsurfaceColor"].is_array() && json["subsurfaceColor"].size() == 3)
            m_GPUData.subsurface = Vec4(json["subsurfaceColor"][0], json["subsurfaceColor"][1], json["subsurfaceColor"][2],
                                        subRadius);
        else
            m_GPUData.subsurface = Vec4(0.0f, 0.0f, 0.0f, subRadius);

        // Extended surface scalars (surfaceExt): specular default 1.0 (physical). subsurfaceThickness split off the
        // glass thickness -- migrate the legacy single thickness into it when the new key is absent, so pre-split
        // materials render identically (one thickness served both glass path-length and SSS back-scatter depth).
        m_GPUData.surfaceExt = Vec4(json.value("specular", 1.0f),
                                    json.value("subsurfaceThickness", m_GPUData.thickness),
                                    json.value("normal_scale", 1.0f),
                                    json.value("occlusion_strength", 1.0f));

        m_Maps.clear();
        TouchMaps();
        for (const auto& texJson : json["textures"]) {
            MapInfo tex;
            tex.type = static_cast<MapType>(texJson["type"].get<int>());
            tex.Uuid = UUID::FromString(texJson["uuid"].get<std::string>());
            tex.uvIndex = texJson["uv"].get<u32>();
            tex.useTexture = static_cast<bool>(texJson.value("useTexture", 0));
            m_Maps.push_back(tex);
        }

        // Emissive factor (rgb) + HDR strength (a). Direct GPUData field, mirrors color.
        if (json.contains("emissive") && json["emissive"].is_array() && json["emissive"].size() == 4)
        {
            m_GPUData.emissive = Vec4(json["emissive"][0], json["emissive"][1],
                                      json["emissive"][2], json["emissive"][3]);
        }
        else
        {
            // Migration for files predating the emissive field. Preserve the prior "emissive texture
            // emits at full" behavior so existing emissive-textured assets don't go dark in the RT
            // path; default to no emission otherwise. Gated on key-absence only; never overrides a
            // deliberate factor from a newer save (those always carry the "emissive" key).
            bool hasEmissiveTex = false;
            for (const auto& m : m_Maps)
                if (m.type == MapType::Emissive && m.Uuid.IsValid()) { hasEmissiveTex = true; break; }
            m_GPUData.emissive = hasEmissiveTex ? Vec4(1.0f, 1.0f, 1.0f, 1.0f)
                                                : Vec4(0.0f, 0.0f, 0.0f, 1.0f);
        }

        // Before v3 a bound metal-rough map replaced the factors; factor 1 keeps those files rendering as they did.
        const int fileVersion = json.value("version", 1);
        if (fileVersion < 3)
            for (const auto& m : m_Maps)
                if (m.type == MapType::Metalness && m.Uuid.IsValid() && AssetDatabase::Exists(m.Uuid))
                {
                    m_GPUData.metalness = 1.0f;
                    m_GPUData.roughness = 1.0f;
                    break;
                }

        // v1 strengths were unitless: mechanical conversion at the reference exposure (PhotometricUnits.h).
        // Serialize always writes the current version, so undo snapshots and re-saves never convert twice.
        if (fileVersion < 2)
        {
            if (HasGraph() && GraphDrivesEmissive(m_Graph)) m_GPUData.emissive.a  = Units::kLegacyUnitScale;
            else                                            m_GPUData.emissive.a *= Units::kLegacyUnitScale;
        }
    }

    void Material::InitializeStorage()
    {
        LH_PROFILE_FUNCTION();
        auto shader = GetShader();
        if (!shader) return;

        const ShaderBuffer* targetBuffer = nullptr;
        for (const auto& [name, buffer] : shader->GetBuffers())
        {
            if (buffer.Set == 1) 
            {
                targetBuffer = &buffer;
                break;
            }
        }

        if (targetBuffer)
        {
            if (m_UniformStorage.size() != targetBuffer->Size)
            {
                m_UniformStorage.resize(targetBuffer->Size);
                memset(m_UniformStorage.data(), 0, m_UniformStorage.size());
            }

            if (!m_CachedUniformJSON.empty())
            {
                for (const auto& [name, uniform] : targetBuffer->Uniforms)
                {
                    if (m_CachedUniformJSON.contains(name))
                    {
                        auto& jVal = m_CachedUniformJSON[name];
                        void* ptr = m_UniformStorage.data() + uniform.Offset;

                        switch (uniform.Type)
                        {
                            case ShaderDataType::Float:  *(float*)ptr = jVal.get<float>(); break;
                            case ShaderDataType::Float2: *(Vec2*)ptr = Vec2(jVal[0], jVal[1]); break;
                            case ShaderDataType::Float3: *(Vec3*)ptr = Vec3(jVal[0], jVal[1], jVal[2]); break;
                            case ShaderDataType::Float4: *(Vec4*)ptr = Vec4(jVal[0], jVal[1], jVal[2], jVal[3]); break;
                            case ShaderDataType::Int:    *(int*)ptr = jVal.get<int>(); break;
                            case ShaderDataType::Bool:   *(bool*)ptr = jVal.get<bool>(); break;
                            default: break;
                        }
                    }
                }
                m_CachedUniformJSON.clear();
            }
        }
    }

    bool Material::SetUniformData(const std::string& name, const void* data, uint32_t size)
    {
        LH_PROFILE_FUNCTION();
        if (m_UniformStorage.empty()) InitializeStorage();
        if (m_UniformStorage.empty()) return false;

        auto shader = GetShader();
        if (!shader) return false;

        for (const auto& [buffName, buffer] : shader->GetBuffers())
        {
            if (buffer.Set != 1) continue;
            
            auto it = buffer.Uniforms.find(name);
            if (it != buffer.Uniforms.end())
            {
                const auto& uniform = it->second;
                if (uniform.Size == size)
                {
                    memcpy(m_UniformStorage.data() + uniform.Offset, data, size);
                    return true;
                }
            }
        }
        return false;
    }

    bool Material::GetUniformData(const std::string& name, void* outData, uint32_t size) const
    {
        LH_PROFILE_FUNCTION();
        if (m_UniformStorage.empty()) return false;
        auto shader = GetShader();
        if (!shader) return false;

        for (const auto& [buffName, buffer] : shader->GetBuffers()) {
            if (buffer.Set != 1) continue;
            auto it = buffer.Uniforms.find(name);
            if (it != buffer.Uniforms.end() && it->second.Size == size) {
                memcpy(outData, m_UniformStorage.data() + it->second.Offset, size);
                return true;
            }
        }
        return false;
    }

    const char* Material::ToString(MapType type) {
        switch (type) {
            case MapType::Diffuse:   return "Diffuse";
            case MapType::Alpha:     return "Alpha";
            case MapType::Normal:    return "Normal";
            case MapType::Emissive:  return "Emissive";
            case MapType::Metalness: return "Metalness";
            case MapType::Roughness: return "Roughness";
            case MapType::Specular:  return "Specular";
            case MapType::Occlusion:  return "Occlusion";
            case MapType::Thickness:  return "Thickness";
            case MapType::Height:    return "Height";
            case MapType::Decal:     return "Decal";
            case MapType::Subsurface: return "Subsurface";
            default: return "Unknown";
        }
    }
}
