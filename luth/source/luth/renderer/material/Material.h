#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/UUID.h"
#include "luth/resources/Asset.h"
#include "luth/resources/AssetManager.h"
#include "luth/renderer/shader/Shader.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/material/MaterialGraph.h"

#include <nlohmann/json.hpp>
#include <vector>
#include <filesystem>
#include <iostream>
#include <optional>

namespace Luth
{
    // PBR-shading asset. Holds the map UUIDs (resolved to bindless texture slots at runtime),
    // GPU-uploaded factors (color, metalness, roughness), and the render-mode plus cull-mode
    // selectors that drive PipelineManager combo lookups.
    enum class MapType {
        Diffuse     = 0,
        Alpha       = 1,
        Normal      = 2,
        Metalness   = 3,
        Roughness   = 4,
        Specular    = 5,   // legacy spec-gloss (baked to metal-rough at import, unsampled); kept for .mat back-compat
        Occlusion   = 6,
        Emissive    = 7,
        Thickness   = 8,
        Height      = 9,   // parallax-occlusion displacement -> GPUMaterialData::heightIndex
        Decal       = 10,  // UV-space decal RGBA -> GPUMaterialData::decalIndex
        Subsurface  = 11   // SSS scatter mask (modulates subsurfaceColor) -> GPUMaterialData::subsurfaceIndex
    };

    struct MapInfo {
        UUID Uuid = UUID::Invalid();
        MapType type;
        u32 uvIndex = 0;
        bool useMap = true;
        bool useTexture = true;
        
        // Bindless Index (Runtime only)
        u32 bindlessIndex = 0; 
    };

    // GPU-friendly material data (std430); must match the shader-side struct.
    //
    // flags layout (u32):
    //   bits 0-7   : HAS_* per map (NORMAL=0, METALROUGH=1, OCCLUSION=2, DIFFUSE=3,
    //                EMISSIVE=4, SUBSURFACE=5, HEIGHT=6, THICKNESS=7)
    //   bits 8-15  : node-graph eval variant (0 = stock decode; RT megakernel dispatch)
    //   bits 16-23 : UV index per map (2 bits each: DIFFUSE@16, NORMAL@18,
    //                METALROUGH@20, OCCLUSION@22)
    //   bit  24    : ALPHA_BLEND (Transparent/Fade: stochastic ray coverage)
    //   bit  25    : THIN_WALLED transmission
    //   bits 26-27 : UV index of EMISSIVE
    //   bit  28    : STABLE_MIPS (no sharpening mip bias)
    //   bits 29-31 : reserved
    struct GPUMaterialData
    {
        Vec4 color = { 1.0f, 1.0f, 1.0f, 1.0f };

        // Texture Indices (Bindless; slot 0 = reserved null/white)
        u32 diffuseIndex = 0;
        u32 normalIndex = 0;
        u32 metalRoughIndex = 0;
        u32 occlusionIndex = 0;
        u32 emissiveIndex = 0;
        u32 subsurfaceIndex = 0; // SSS scatter-mask map (repurposed the dead alpha slot); modulates subsurfaceColor
        u32 heightIndex = 0;     // parallax displacement map (repurposed the dead specular slot); sampled by GraphParallax
        u32 thicknessIndex = 0;  // translucency thickness map (R); scales the thickness factor

        // Factors
        f32 metalness = 0.0f;
        f32 roughness = 0.5f;
        f32 alphaCutoff = 0.5f;
        u32 flags = 0;

        // Emissive: rgb = factor (linear), a = HDR strength. Emission = rgb * a, modulated by the
        // emissive texture when FLAG_HAS_EMISSIVE is set. Byte 64, std430 vec4-aligned (no padding).
        Vec4 emissive = { 0.0f, 0.0f, 0.0f, 1.0f };

        // Decal RGBA (rgb color, a coverage); sampled by GraphDecal. decalIndex@80.
        u32 decalIndex = 0;

        // Shading-model factors (all default-inert). clearcoat@84 weight [0,1]; clearcoatRoughness@88
        // perceptual (decode clamps [0.04,1]); anisotropy@92 [-1,1] (mesh-tangent aligned); anisotropyRotation@96
        // turns [0,1] (x2pi in shader).
        f32 clearcoat = 0.0f;
        f32 clearcoatRoughness = 0.0f;
        f32 anisotropy = 0.0f;
        f32 anisotropyRotation = 0.0f;

        // Dielectric transmission (glTF KHR_materials_transmission + _volume). ior@100 (>=1); transmission@104
        // [0,1]; thickness@108 (glTF thicknessFactor, raster Beer-Lambert path-length proxy); attenuation@112
        // vec4 (rgb = attenuationColor linear, a = attenuationDistance, 0 = off).
        f32  ior = 1.5f;
        f32  transmission = 0.0f;
        f32  thickness = 0.0f;
        Vec4 attenuation = { 1.0f, 1.0f, 1.0f, 0.0f };

        // Sheen (Estevez-Kulla production cloth). sheen@128 vec4: rgb = sheenColor (linear, 0 = no sheen,
        // takes the BRDF fast path), a = sheenRoughness (perceptual; eval clamps [0.04,1]).
        Vec4 sheen = { 0.0f, 0.0f, 0.0f, 0.0f };

        // Subsurface (SSS). subsurface@144 vec4: rgb = subsurfaceColor (linear diffusion albedo A, 0 = no
        // SSS -> BRDF fast path), a = subsurfaceRadius (mean-free-path, world units).
        Vec4 subsurface = { 0.0f, 0.0f, 0.0f, 0.0f };

        // Extended surface scalars. surfaceExt@160 vec4: x = specular (dielectric F0 weight >= 0, F0 capped at 1, default 1
        // = identity; scales the IOR-derived base reflectance), y = subsurfaceThickness (SSS thin-shell depth
        // [0,1], split off the glass thickness above), z = normalScale (glTF normalTexture.scale, 1 = as authored),
        // w = occlusionStrength (glTF occlusionTexture.strength). Struct rounds to 176.
        Vec4 surfaceExt = { 1.0f, 0.0f, 1.0f, 1.0f };
    };
    // std430 layout must stay byte-identical to material.slang's GPUMaterialData; MaterialLayoutGuard
    // cross-checks the field offsets at init; a desync silently corrupts every material index > 0.
    static_assert(sizeof(GPUMaterialData) == 176, "GPUMaterialData std430 layout must stay 176 B");

    // Per-material graph-constant stride (float4 slots/material). invariant: matches material.slang MAT_GRAPH_STRIDE;
    // shader paramBase = materialIndex * MAT_GRAPH_STRIDE indexes gMatParams; drift cross-corrupts. Bounds value nodes.
    inline constexpr u32 MAT_GRAPH_STRIDE = 16;
    static_assert(sizeof(Vec4) == 16, "gMatParams is StructuredBuffer<float4> - Vec4 must be 16 B std430");

    // Per-material declared-texture stride (u32 bindless indices/material). invariant: matches material.slang
    // MAT_TEX_STRIDE; the fetch policy's texBase = materialIndex * MAT_TEX_STRIDE indexes gMatTexParams. Bounds
    // declared textures (overflow renders stock, mirroring the value-node cap).
    inline constexpr u32 MAT_TEX_STRIDE = 16;

    class Material : public Asset
    {
    public:
        virtual AssetType GetType() const override { return AssetType::Material; }
        
        enum class RenderMode { Opaque, Cutout, Transparent, Fade };
        enum class BlendFactor { Zero, One, SrcAlpha, OneMinusSrcAlpha, DstAlpha, OneMinusDstAlpha };
        enum class CullMode { Back, Front, None };

        // Shader management
        void SetShader(const UUID& uuid);
        UUID GetShaderUUID() const { return m_ShaderUUID; }
        std::shared_ptr<Shader> GetShader() const {
             return AssetManager::GetAsset<Shader>(m_ShaderUUID);
        }

        // Per-material fragment shader emitted by the node graph (MaterialGraphCodegen). Invalid = the
        // geometry subsystem's stock pbr fragment; the vertex stage stays shared (pbr.vert) either way.
        UUID GetGraphShaderUUID() const { return m_GraphShaderUUID; }
        void SetGraphShaderUUID(const UUID& uuid) { m_GraphShaderUUID = uuid; }

        // Generated Lambert-over-graph fragment for the editor thumbnail/inspector preview (PreviewFetch
        // tier, self-contained UBO). Invalid = the preview falls back to the stock Lambert shader.
        UUID GetGraphPreviewShaderUUID() const { return m_GraphPreviewShaderUUID; }
        void SetGraphPreviewShaderUUID(const UUID& uuid) { m_GraphPreviewShaderUUID = uuid; }

        // RT eval-variant index (0 = stock). MaterialGraphCodegen assigns it so the RT megakernel's shared
        // EvalGraphVariant dispatch selects this material's graph eval; packed into GPUMaterialData flags 8-15.
        u32  GetGraphVariant() const { return m_GraphVariant; }
        void SetGraphVariant(u32 v) { m_GraphVariant = v; }

        // Node-graph authoring source (channel routing). MaterialGraphCodegen lowers it to the fragment
        // shader whose UUID lands in m_GraphShaderUUID. Empty graph = plain (non-graph) material.
        const MaterialGraph& GetGraph() const { return m_Graph; }
        MaterialGraph&       GetGraphMutable() { return m_Graph; }
        void SetGraph(MaterialGraph graph) { m_Graph = std::move(graph); }
        bool HasGraph() const { return !m_Graph.Empty(); }

        // Cached graph constants in canonical codegen order: the float4 the generated EvalGraph reads via
        // fetch.Param(k). Rebuilt off-frame on edit, memcpy'd into gMatParams each frame; empty for non-graph.
        const std::vector<Vec4>& GetGraphParams() const { return m_GraphParams; }
        void SetGraphParams(std::vector<Vec4> params) { m_GraphParams = std::move(params); }

        // Declared-texture property ids in canonical codegen order (structure-derived, set at codegen); resolved
        // per frame to bindless indices in m_GraphTexParams, memcpy'd into gMatTexParams. Empty for non-graph.
        void SetGraphTexSlots(std::vector<u32> slots) { m_GraphTexSlots = std::move(slots); }
        const std::vector<u32>& GetGraphTexParams() const { return m_GraphTexParams; }

        // Map management
        void AddTexture(const MapInfo& texture) { m_Maps.push_back(texture); TouchMaps(); }
        
        void SetTexture(const MapInfo& texture) {
            TouchMaps();
            bool found = false;
            for (auto& map : m_Maps) {
                if (map.type == texture.type) {
                    map = texture;
                    found = true;
                    break;
                }
            }
            if (!found) m_Maps.push_back(texture);
        }
        
        const std::vector<MapInfo>& GetTextures() const { return m_Maps; }

        std::optional<u32> GetUVIndex(MapType type) const {
            for (const auto& tex : m_Maps) {
                if (tex.type == type) return tex.uvIndex;
            }
            return std::nullopt;
        }

        void EnableUseMap(MapType type, bool enable) {
            TouchMaps();
            for (auto& tex : m_Maps) {
                if (tex.type == type) tex.useMap = enable;
            }
        }
        
        bool IsUseMapEnabled(MapType type) const {
            for (const auto& tex : m_Maps) {
                if (tex.type == type) return tex.useMap;
            }
            return false;
        }

        void EnableUseTexture(MapType type, bool enable) {
            for (auto& tex : m_Maps) {
                if (tex.type == type) tex.useTexture = enable;
            }
        }
        
        bool IsUseTextureEnabled(MapType type) const {
            for (const auto& tex : m_Maps) {
                if (tex.type == type) return tex.useTexture;
            }
            return false;
        }

        // Runtime texture access
        std::shared_ptr<Texture> GetTextureByType(MapType type) const {
            for (const auto& tex : m_Maps) {
                if (tex.type == type) return AssetManager::GetAsset<Texture>(tex.Uuid);
            }
            return nullptr;
        }

        // Render mode
        RenderMode GetRenderMode() const { return m_RenderMode; }
        void SetRenderMode(RenderMode mode) { m_RenderMode = mode; }

        // Alpha cutoff for RenderMode::Cutout
        float GetAlphaCutoff() const { return m_AlphaCutoff; }
        void SetAlphaCutoff(float cutoff) { m_AlphaCutoff = cutoff; }

        // Blend factors
        void SetBlendSrc(BlendFactor factor) { m_BlendSrc = factor; }
        BlendFactor GetBlendSrc() const { return m_BlendSrc; }

        void SetBlendDst(BlendFactor factor) { m_BlendDst = factor; }
        BlendFactor GetBlendDst() const { return m_BlendDst; }

        // Face culling
        CullMode GetCullMode() const { return m_CullMode; }
        void SetCullMode(CullMode mode) { m_CullMode = mode; }

        void EnableAlphaFromDiffuse(bool enable) { m_AlphaFromDiffuse = enable; }
        bool IsAlphaFromDiffuseEnabled() const { return m_AlphaFromDiffuse; }

        // Generic Uniform Access
        template<typename T>
        void Set(const std::string& name, const T& value) {
            SetUniformData(name, &value, sizeof(T));
        }

        template<typename T>
        T Get(const std::string& name, T defaultValue = T()) const {
            T value;
            if (GetUniformData(name, &value, sizeof(T)))
                return value;
            return defaultValue;
        }

        const std::vector<uint8_t>& GetUniformStorage() const { return m_UniformStorage; }
        
        // Albedo color (direct access; bypasses uniform storage)
        Vec4 GetColor() const { return m_GPUData.color; }
        void SetColor(const Vec4& color) { m_GPUData.color = color; }

        // Emissive (direct access; same pattern as color). rgb = linear factor, a = HDR strength.
        Vec3 GetEmissiveColor() const { return Vec3(m_GPUData.emissive); }
        void SetEmissiveColor(const Vec3& c) { m_GPUData.emissive = Vec4(c, m_GPUData.emissive.a); }
        f32  GetEmissiveStrength() const { return m_GPUData.emissive.a; }
        void SetEmissiveStrength(f32 s) { m_GPUData.emissive.a = s; }

        // Metalness / roughness (direct access, like color/emissive; the u_* uniform channel is dead).
        f32  GetMetalness() const { return m_GPUData.metalness; }
        void SetMetalness(f32 m) { m_GPUData.metalness = m; }
        f32  GetRoughness() const { return m_GPUData.roughness; }
        void SetRoughness(f32 r) { m_GPUData.roughness = r; }

        // Clear-coat / anisotropy shading-model factors (direct GPUData fields, like metalness/roughness).
        f32  GetClearcoat() const { return m_GPUData.clearcoat; }
        void SetClearcoat(f32 c) { m_GPUData.clearcoat = c; }
        f32  GetClearcoatRoughness() const { return m_GPUData.clearcoatRoughness; }
        void SetClearcoatRoughness(f32 r) { m_GPUData.clearcoatRoughness = r; }
        f32  GetAnisotropy() const { return m_GPUData.anisotropy; }
        void SetAnisotropy(f32 a) { m_GPUData.anisotropy = a; }
        f32  GetAnisotropyRotation() const { return m_GPUData.anisotropyRotation; }
        void SetAnisotropyRotation(f32 r) { m_GPUData.anisotropyRotation = r; }

        // Dielectric transmission factors (direct GPUData fields). attenuationColor = attenuation.rgb.
        f32  GetIor() const { return m_GPUData.ior; }
        void SetIor(f32 v) { m_GPUData.ior = v; }
        f32  GetTransmission() const { return m_GPUData.transmission; }
        void SetTransmission(f32 v) { m_GPUData.transmission = v; }
        f32  GetThickness() const { return m_GPUData.thickness; }
        void SetThickness(f32 v) { m_GPUData.thickness = v; }
        // Thin-walled: the surface is a two-sided sheet of the authored thickness (a pane modelled as one quad), so
        // light crosses it straight and tinted by the base colour instead of refracting into a closed volume.
        bool GetThinWalled() const { return m_ThinWalled; }
        void SetThinWalled(bool v) { m_ThinWalled = v; }
        // Stable mips: raster fetches skip UpscalerSettings::mipOffset. For dense grids, screens and print that shimmer with it.
        bool GetStableMips() const { return m_StableMips; }
        void SetStableMips(bool v) { m_StableMips = v; }
        Vec3 GetAttenuationColor() const { return Vec3(m_GPUData.attenuation); }
        void SetAttenuationColor(const Vec3& c) { m_GPUData.attenuation.x = c.x; m_GPUData.attenuation.y = c.y; m_GPUData.attenuation.z = c.z; }
        f32  GetAttenuationDistance() const { return m_GPUData.attenuation.w; }
        void SetAttenuationDistance(f32 d) { m_GPUData.attenuation.w = d; }

        // Sheen cloth factors (direct GPUData fields). sheenColor = sheen.rgb, sheenRoughness = sheen.a.
        Vec3 GetSheenColor() const { return Vec3(m_GPUData.sheen); }
        void SetSheenColor(const Vec3& c) { m_GPUData.sheen.x = c.x; m_GPUData.sheen.y = c.y; m_GPUData.sheen.z = c.z; }
        f32  GetSheenRoughness() const { return m_GPUData.sheen.w; }
        void SetSheenRoughness(f32 r) { m_GPUData.sheen.w = r; }

        // Subsurface (SSS) factors (direct GPUData fields). subsurfaceColor = subsurface.rgb, subsurfaceRadius = subsurface.a,
        // subsurfaceThickness = surfaceExt.y (thin-shell back-scatter depth, split from the glass thickness factor).
        Vec3 GetSubsurfaceColor() const { return Vec3(m_GPUData.subsurface); }
        void SetSubsurfaceColor(const Vec3& c) { m_GPUData.subsurface.x = c.x; m_GPUData.subsurface.y = c.y; m_GPUData.subsurface.z = c.z; }
        f32  GetSubsurfaceRadius() const { return m_GPUData.subsurface.w; }
        void SetSubsurfaceRadius(f32 r) { m_GPUData.subsurface.w = r; }
        f32  GetSubsurfaceThickness() const { return m_GPUData.surfaceExt.y; }
        void SetSubsurfaceThickness(f32 t) { m_GPUData.surfaceExt.y = t; }

        // Dielectric specular F0 weight, >= 0 (direct GPUData field; surfaceExt.x; the shader caps F0 at 1). Scales the IOR-derived base
        // reflectance; 1 = physical default (no attenuation), metals unaffected (the F0 lerp targets albedo).
        f32  GetSpecular() const { return m_GPUData.surfaceExt.x; }
        void SetSpecular(f32 s) { m_GPUData.surfaceExt.x = s; }

        // Normal-map XY scale and occlusion-map strength (glTF semantics; surfaceExt.z / .w, 1 = map as authored).
        f32  GetNormalScale() const { return m_GPUData.surfaceExt.z; }
        void SetNormalScale(f32 s) { m_GPUData.surfaceExt.z = s; }
        f32  GetOcclusionStrength() const { return m_GPUData.surfaceExt.w; }
        void SetOcclusionStrength(f32 s) { m_GPUData.surfaceExt.w = s; }

        // GPU Data Access
        const GPUMaterialData& GetGPUData() const { return m_GPUData; }
        // True when the emissive slot samples a texture no asset in the database has. Such a surface emits nothing:
        // the factor alone (usually white) would turn the whole mesh into a lamp.
        // A cached answer: the frame path must not take the asset database's lock. RefreshDeadEmissiveMap updates it
        // on the main thread between stages (AssetManager::Update), when MapRevision or the database changed.
        bool HasDeadEmissiveMap() const { return m_DeadEmissiveMap; }
        void RefreshDeadEmissiveMap();
        static u64 MapRevision() { return s_MapRevision.load(std::memory_order_acquire); }
        // The record the GPU reads: GetGPUData with a dead emissive map's glow removed.
        GPUMaterialData UploadData() const;
        void UpdateGPUData(); // Updates m_GPUData from internal state/maps

        // Dirty tracking
        bool IsGpuDirty() const { return m_GpuDirty; }
        bool NeedsSave()  const { return m_NeedsSave; }
        void MarkDirty()        { m_GpuDirty = true; m_NeedsSave = true; }
        void ClearGpuDirty()    { m_GpuDirty = false; }
        void ClearNeedsSave()   { m_NeedsSave = false; }

        // Serialization/Deserialization
        void Serialize(nlohmann::json& json) const;
        void Deserialize(const nlohmann::json& json);

        static const char* ToString(MapType type);

    private:
        bool SetUniformData(const std::string& name, const void* data, uint32_t size);
        bool GetUniformData(const std::string& name, void* outData, uint32_t size) const;
        void InitializeStorage();

        UUID m_ShaderUUID = UUID::Invalid();
        UUID m_GraphShaderUUID = UUID::Invalid();   // node-graph fragment override; invalid = stock pbr
        UUID m_GraphPreviewShaderUUID = UUID::Invalid();  // editor preview consumer; invalid = stock Lambert
        MaterialGraph m_Graph;                      // authoring source; empty = plain material
        u32 m_GraphVariant = 0;                     // RT eval-variant (0 = stock); packed into flags 8-15
        bool m_StableMips = false;                  // flags bit 28
        bool m_ThinWalled = true;                   // flags bit 25 while transmissive; closed-volume glass opts out
        std::vector<Vec4> m_GraphParams;            // codegen-ordered graph constants (gMatParams upload source)
        std::vector<u32>  m_GraphTexSlots;          // canonical slot -> declared-texture property id (structure-derived)
        std::vector<u32>  m_GraphTexParams;         // per-frame resolved bindless indices (gMatTexParams upload source)
        std::vector<uint8_t> m_UniformStorage;
        // Temporary storage for deserialization if shader is not loaded yet
        nlohmann::json m_CachedUniformJSON;

        std::vector<MapInfo> m_Maps;
        bool m_DeadEmissiveMap = false;
        static void TouchMaps() { s_MapRevision.fetch_add(1, std::memory_order_release); }
        static inline std::atomic<u64> s_MapRevision{ 0 };

        GPUMaterialData m_GPUData;

        RenderMode m_RenderMode = RenderMode::Opaque;
        BlendFactor m_BlendSrc = BlendFactor::SrcAlpha;
        BlendFactor m_BlendDst = BlendFactor::OneMinusSrcAlpha;
        float m_AlphaCutoff = 0.5f;
        CullMode m_CullMode = CullMode::Back;
        bool m_AlphaFromDiffuse = false;
        bool m_GpuDirty  = false;
        bool m_NeedsSave = false;
    };

    inline std::ostream& operator<<(std::ostream& os, const MapType type) {
        return os << Material::ToString(type);
    }
}
