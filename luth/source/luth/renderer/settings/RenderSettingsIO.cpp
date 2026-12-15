#include "luthpch.h"
#include "luth/renderer/settings/RenderSettingsIO.h"

#include "luth/scene/systems/RenderingSystem.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/renderer/resources/TextureBudget.h"

#include <fstream>

namespace Luth
{
    using json = nlohmann::json;

    namespace
    {
        // Direction is picked by overload on the json's const-ness: Save passes json&, Load passes
        // const json&. Each Visit below is therefore written once and drives both, which is the whole
        // point -- adding a field makes it persist AND reload in one edit, so the two directions can
        // never disagree about the field set.
        template<typename T> void Field(json& j, const char* k, T& v)       { j[k] = v; }
        template<typename T> void Field(const json& j, const char* k, T& v) { v = j.value(k, v); }

        void Field(json& j, const char* k, Vec3& v) { j[k] = json::array({ v.x, v.y, v.z }); }
        void Field(const json& j, const char* k, Vec3& v)
        {
            if (!j.contains(k)) return;
            const auto& a = j.at(k);
            if (a.is_array() && a.size() >= 3)
                v = Vec3(a[0].get<f32>(), a[1].get<f32>(), a[2].get<f32>());
        }

        // Enums persist as their integer value: a name table would be friendlier to hand-edit but would
        // need maintaining in lockstep with every enum, and these files are tool-written.
        template<typename E> void FieldEnum(json& j, const char* k, E& v) { j[k] = static_cast<i32>(v); }
        template<typename E> void FieldEnum(const json& j, const char* k, E& v)
        {
            v = static_cast<E>(j.value(k, static_cast<i32>(v)));
        }

#define F(name)  Field(j, #name, s.name)
#define FE(name) FieldEnum(j, #name, s.name)

        template<typename J> void Visit(J& j, GTAOSettings& s)
        {
            F(enabled); F(halfRes); F(visualize); F(intensity); F(radius);
            F(falloff); F(power); F(sliceCount); F(stepsPerSlice); F(temporal);
        }

        template<typename J> void Visit(J& j, PostProcessSettings& s)
        {
            F(bloomThreshold); F(bloomIntensity); F(bloomRadius);
            FE(look); FE(displayTransfer); F(paperWhiteNits); F(peakNits);
            F(exposureCompensation); F(contrast); F(saturation);
            F(vignetteAmount); F(vignetteHardness); F(grainAmount);
            F(chromaticAberration);
            F(specularAaEnabled); F(specularAaSigma);
            F(taaEnabled); F(taaTemporalAlpha);
            // gtao is a sibling section, not flattened in here: --set takes a single <section>.<field>,
            // so giving GTAO its own section keeps "gtao.enabled" addressable and unambiguous.
        }

        template<typename J> void Visit(J& j, VolumetricSettings& s)
        {
            F(fogNear); F(fogFar); F(scatteringIntensity); F(skyScattering); F(temporalAlpha);
            F(vizScaleDensity); F(vizScaleInScatter); F(vizOpacity);
            F(noiseScale); F(noiseStrength); F(noiseWind); F(blueNoiseDither);
            FE(quality);
        }

        template<typename J> void Visit(J& j, TransparencySettings& s)
        {
            FE(mode); F(avgLayersBudget); F(maxResolveK);
        }

        template<typename J> void Visit(J& j, RestirSettings& s)
        {
            F(enabled); F(halfResolution); F(candidateCount); F(temporalMCap);
            F(temporalDepthThreshold); F(temporalNormalThreshold);
            F(spatialNeighbours); F(spatialRadius);
            F(spatialDepthThreshold); F(spatialNormalThreshold);
            F(roughnessThreshold); F(boilingStrength);
            F(specular); F(specularIntensity); F(diSpecClamp); F(confidenceNorm);
        }

        template<typename J> void Visit(J& j, UpscalerSettings& s)
        {
            FE(preset); FE(kernel); F(mipOffset); F(reactiveMask);
        }

        template<typename J> void Visit(J& j, RestirGiSettings& s)
        {
            F(enabled); F(halfResolution); F(secondaryAlbedo); F(maxIndirect);
            F(temporalMCap); F(maxReservoirAge);
            F(temporalDepthThreshold); F(temporalNormalThreshold);
            F(spatialNeighbours); F(spatialRadius);
            F(spatialDepthThreshold); F(spatialNormalThreshold);
            F(boilingStrength); F(confidenceNorm);
        }

        template<typename J> void Visit(J& j, RadianceCacheSettings& s)
        {
            F(enabled); F(roughSpecular); F(transparents); F(envSampling); F(log2Entries); F(sceneScale);
            F(levelBias); F(updateTile); F(maxUpdatePaths); F(maxPathVertices); F(accumulationFrames); F(staleFrames); F(minSamples);
            F(fireflyClamp);
        }

        template<typename J> void Visit(J& j, SvgfSettings& s)
        {
            F(enabled); F(alphaColor); F(alphaMoments); F(historyCap);
            F(depthThreshold); F(normalThreshold); F(antiFireflySigma); F(confidenceScale);
            F(atrousIterations); F(phiColor); F(phiNormal); F(phiDepth); F(phiRough);
        }

        template<typename J> void Visit(J& j, WindSettings& s)
        {
            F(enabled); F(direction); F(strength); F(mainBendScale);
            F(detailScale); F(frequency);
            F(gustStrength); F(gustFrequency);
            F(turbulenceAmplitude); F(turbulenceFrequency);
        }

        template<typename J> void Visit(J& j, PathTraceSettings& s)
        {
            F(samplesPerFrame); F(maxBounces); F(rrStartDepth); F(fireflyClamp); F(accumulate); F(nee);
        }

        template<typename J> void Visit(J& j, ReflectionsSettings& s)
        {
            F(enabled); F(halfResolution); F(roughnessFadeStart); F(roughnessFadeEnd);
            F(maxRayDistance); F(minLobeAlpha); F(fireflyClamp);
        }

        template<typename J> void Visit(J& j, GeometrySettings& s)
        {
            F(gpuDriven); F(occlusion); F(lod); F(lodErrorPixels); F(forceLod); F(hzbDebugBias); F(tlasLodOverride);
        }

        template<typename J> void Visit(J& j, MemorySettings& s)
        {
            F(vramBudgetMB); F(textureBudgetMB);
        }

        template<typename J> void Visit(J& j, EmissiveLightSettings& s)
        {
            F(enabled); F(minPowerLum);
        }

        template<typename J> void Visit(J& j, ViewRenderSettings& s)
        {
            F(enableVolumetricFog);
        }

        template<typename J> void Visit(J& j, HarnessRenderSettings& s)
        {
            F(sun); F(local); F(emissive); F(sky); F(scale); F(evOffset); F(inject); F(denseLightSlots); F(slotQuarantine);
            F(historyReset); F(historyIgnore); F(sceneProbe); F(seedSalt); F(jitter); F(jitterPhases); F(jitterMvControl); F(taaNoClip); F(taaNoHold); F(taaHoldTrail);
            F(injectNonFinite); F(noScrub); F(denoiseGuides); F(gtaoNoChange);
        }

#undef F
#undef FE

        // By value so one visitor serves a const RenderingSystem: these are small PODs.
        template<typename T> void SaveSub(json& j, const char* key, T s)
        {
            json sub;
            Visit(sub, s);
            j[key] = std::move(sub);
        }

        template<typename T> void LoadSub(const json& j, const char* key, T& s)
        {
            if (j.contains(key) && j.at(key).is_object()) Visit(j.at(key), s);
        }

        // Section keys are the --set namespace, so renaming one breaks every sweep script that
        // referenced it. Keep them stable.
        constexpr const char* k_View        = "view";
        constexpr const char* k_PostProcess = "postProcess";
        constexpr const char* k_Gtao        = "gtao";
        constexpr const char* k_Volumetric  = "volumetric";
        constexpr const char* k_Transparency = "transparency";
        constexpr const char* k_Restir      = "restirDi";
        constexpr const char* k_RestirGi    = "restirGi";
        constexpr const char* k_Upscaler    = "upscaler";
        constexpr const char* k_Cache       = "radianceCache";
        constexpr const char* k_Svgf        = "svgfDi";
        constexpr const char* k_SvgfGi      = "svgfGi";
        constexpr const char* k_SvgfSpec    = "svgfSpec";
        constexpr const char* k_SvgfDiSpec  = "svgfDiSpec";
        constexpr const char* k_Wind        = "wind";
        constexpr const char* k_PathTrace   = "pathTrace";
        constexpr const char* k_Reflections = "reflections";
        constexpr const char* k_Emissive    = "emissiveLights";
        constexpr const char* k_Geometry    = "geometry";
        constexpr const char* k_Memory      = "memory";
        constexpr const char* k_RenderMode  = "renderMode";
        constexpr const char* k_Harness     = "harness";   // never saved; see HarnessRenderSettings
        constexpr const char* k_Schema      = "schema";
        // 2: DI reuse with 2 spatial neighbours and no DI denoiser firefly clamp (both measured biased before).
        // 3: the texture mip bias has a default and applies at Native too.
        constexpr i32         k_SchemaVersion = 3;

        json ToJson(const RenderingSystem& rs)
        {
            json j;
            SaveSub(j, k_View,         rs.GetViewRenderSettings());
            // Kept until every v1 scene of the project has migrated: they read it lazily, scene by scene.
            if (SceneSerializer::GetLegacySkyIntensity() != 1.0f)
                j[k_View]["legacyIblIntensity"] = SceneSerializer::GetLegacySkyIntensity();
            SaveSub(j, k_PostProcess,  rs.GetPostProcessSettings());
            SaveSub(j, k_Gtao,         rs.GetPostProcessSettings().gtao);
            SaveSub(j, k_Volumetric,   rs.GetVolumetricSettings());
            SaveSub(j, k_Transparency, rs.GetTransparencySettings());
            SaveSub(j, k_Restir,       rs.GetRestirSettings());
            SaveSub(j, k_RestirGi,     rs.GetRestirGiSettings());
            SaveSub(j, k_Upscaler,     rs.GetUpscalerSettings());
            SaveSub(j, k_Cache,        rs.GetRadianceCacheSettings());
            SaveSub(j, k_Svgf,         rs.GetSvgfSettings());
            SaveSub(j, k_SvgfGi,       rs.GetSvgfGiSettings());
            SaveSub(j, k_SvgfSpec,     rs.GetSvgfSpecSettings());
            SaveSub(j, k_SvgfDiSpec,   rs.GetSvgfDiSpecSettings());
            SaveSub(j, k_Wind,         rs.GetWindSettings());
            SaveSub(j, k_PathTrace,    rs.GetPathTraceSettings());
            SaveSub(j, k_Reflections,  rs.GetReflectionsSettings());
            SaveSub(j, k_Emissive,     rs.GetEmissiveLightSettings());
            SaveSub(j, k_Geometry,     rs.GetGeometrySettings());
            SaveSub(j, k_Memory,       rs.GetMemorySettings());
            j[k_RenderMode] = static_cast<i32>(rs.GetRenderMode());
            SaveSub(j, k_Harness,      HarnessRenderSettings::Get());
            j[k_Schema] = k_SchemaVersion;
            return j;
        }

        // Pre-photometric render.json keys. The linear exposure multiplier becomes a compensation in stops;
        // the sky weight moved into each scene, so it is handed to the v1 scene migration.
        void MigrateLegacy(RenderingSystem& rs, const json& j)
        {
            if (j.contains(k_PostProcess) && j[k_PostProcess].contains("exposure")
                && !j[k_PostProcess].contains("exposureCompensation"))
                rs.GetPostProcessSettings().exposureCompensation =
                    std::log2(std::max(j[k_PostProcess].value("exposure", 1.0f), 1e-4f));
            // One display transform: the old operator picker collapses onto AgX, keeping Punchy as a look.
            if (j.contains(k_PostProcess) && j[k_PostProcess].contains("tonemapOp")
                && !j[k_PostProcess].contains("look"))
                rs.GetPostProcessSettings().look = (j[k_PostProcess].value("tonemapOp", 4) == 5)
                                                 ? DisplayLook::Punchy : DisplayLook::None;
            if (j.contains(k_View) && j[k_View].contains("legacyIblIntensity"))
                SceneSerializer::SetLegacySkyIntensity(j[k_View].value("legacyIblIntensity", 1.0f));
            if (j.contains(k_View) && j[k_View].contains("iblIntensity"))
            {
                const f32 ibl = j[k_View].value("iblIntensity", 1.0f);
                if (j[k_View].value("skyboxIntensity", ibl) != ibl)
                    LH_LOG(Renderer, warn, "RenderSettingsIO: legacy skybox and IBL intensities differ; the scene sky "
                                           "takes the IBL value (one sky lights and shows the scene)");
                SceneSerializer::SetLegacySkyIntensity(ibl);
            }
        }

        void FromJson(RenderingSystem& rs, const json& j)
        {
            MigrateLegacy(rs, j);
            LoadSub(j, k_View,         rs.GetViewRenderSettings());
            LoadSub(j, k_PostProcess,  rs.GetPostProcessSettings());
            LoadSub(j, k_Gtao,         rs.GetPostProcessSettings().gtao);
            LoadSub(j, k_Volumetric,   rs.GetVolumetricSettings());
            LoadSub(j, k_Transparency, rs.GetTransparencySettings());
            LoadSub(j, k_Restir,       rs.GetRestirSettings());
            LoadSub(j, k_RestirGi,     rs.GetRestirGiSettings());
            LoadSub(j, k_Upscaler,     rs.GetUpscalerSettings());
            LoadSub(j, k_Cache,        rs.GetRadianceCacheSettings());
            LoadSub(j, k_Svgf,         rs.GetSvgfSettings());
            LoadSub(j, k_SvgfGi,       rs.GetSvgfGiSettings());
            LoadSub(j, k_SvgfSpec,     rs.GetSvgfSpecSettings());
            LoadSub(j, k_SvgfDiSpec,   rs.GetSvgfDiSpecSettings());
            LoadSub(j, k_Wind,         rs.GetWindSettings());
            LoadSub(j, k_PathTrace,    rs.GetPathTraceSettings());
            LoadSub(j, k_Reflections,  rs.GetReflectionsSettings());
            LoadSub(j, k_Emissive,     rs.GetEmissiveLightSettings());
            LoadSub(j, k_Geometry,     rs.GetGeometrySettings());
            LoadSub(j, k_Memory,       rs.GetMemorySettings());
            TextureBudget::Configure(rs.GetMemorySettings());   // textures finalizing before the next frame see it
            LoadSub(j, k_Harness,      HarnessRenderSettings::Get());
            if (j.contains(k_RenderMode))
                rs.SetRenderMode(static_cast<RenderMode>(
                    j.value(k_RenderMode, static_cast<i32>(rs.GetRenderMode()))));
            // Values a pre-2 file saved for these fields were the biased defaults, not choices: reset them.
            if (j.value(k_Schema, 1) < 2)
            {
                rs.GetRestirSettings().spatialNeighbours = RestirSettings{}.spatialNeighbours;
                rs.GetSvgfSettings().antiFireflySigma = 0.0f;
                rs.GetSvgfDiSpecSettings().antiFireflySigma = 0.0f;
            }
            // A pre-3 zero is the old default; any other value was typed in and stays.
            if (j.value(k_Schema, 1) < 3 && rs.GetUpscalerSettings().mipOffset == 0.0f)
                rs.GetUpscalerSettings().mipOffset = UpscalerSettings{}.mipOffset;
        }
    }

    namespace RenderSettingsIO
    {
        static json s_Defaults;

        void CaptureDefaults(const RenderingSystem& rs)
        {
            s_Defaults = ToJson(rs);
            s_Defaults.erase(k_Harness);
        }

        std::filesystem::path DefaultPath(const std::filesystem::path& projectRoot)
        {
            return projectRoot / ".luth" / "render.json";
        }

        bool Load(RenderingSystem& rs, const std::filesystem::path& path)
        {
            SceneSerializer::SetLegacySkyIntensity(1.0f);   // per project: never inherit another project's weight
            if (!s_Defaults.is_null()) FromJson(rs, s_Defaults);

            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) return false;

            std::ifstream file(path);
            if (!file.is_open()) {
                LH_CORE_WARN("RenderSettingsIO: cannot open '{}'", path.string());
                return false;
            }

            // A malformed file must not silently fall back to defaults: that is exactly the failure
            // mode this system exists to remove, so say so loudly and keep whatever is in memory.
            json j;
            try { j = json::parse(file); }
            catch (const std::exception& e) {
                LH_CORE_ERROR("RenderSettingsIO: parse failed for '{}': {}", path.string(), e.what());
                return false;
            }

            FromJson(rs, j);
            LH_CORE_INFO("RenderSettingsIO: loaded render settings from '{}'", path.string());
            return true;
        }

        bool Save(const RenderingSystem& rs, const std::filesystem::path& path)
        {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);

            std::ofstream file(path, std::ios::trunc);
            if (!file.is_open()) {
                LH_CORE_ERROR("RenderSettingsIO: cannot write '{}'", path.string());
                return false;
            }
            json j = ToJson(rs);
            j.erase(k_Harness);
            file << j.dump(4);
            return true;
        }

        bool ApplyOverride(RenderingSystem& rs, const std::string& assignment)
        {
            const auto eq = assignment.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= assignment.size()) {
                LH_CORE_ERROR("RenderSettingsIO: --set expects <section>.<field>=<value>, got '{}'", assignment);
                return false;
            }
            const std::string key = assignment.substr(0, eq);
            const std::string val = assignment.substr(eq + 1);

            // Round-trip through the visitor's own json so every serialized field is settable and the
            // existing value decides the type. No second name->member table to fall out of sync.
            json j = ToJson(rs);

            // A dotted key addresses a field inside a section; a bare key addresses a top-level scalar
            // such as renderMode, which is how a sweep selects the path-traced reference.
            const auto dot = key.find('.');
            json* secPtr = &j;
            std::string field = key;
            if (dot != std::string::npos) {
                const std::string section = key.substr(0, dot);
                field = key.substr(dot + 1);
                if (!j.contains(section) || !j.at(section).is_object()) {
                    LH_CORE_ERROR("RenderSettingsIO: --set unknown section '{}'", section);
                    return false;
                }
                secPtr = &j.at(section);
            }
            json& sec = *secPtr;
            if (!sec.contains(field) || sec.at(field).is_object()) {
                LH_CORE_ERROR("RenderSettingsIO: --set unknown field '{}'", key);
                return false;
            }

            const json& existing = sec.at(field);
            try {
                if (existing.is_boolean())
                    sec[field] = (val == "1" || val == "true" || val == "on");
                else if (existing.is_number_integer())
                    sec[field] = std::stoll(val);
                else if (existing.is_number_float())
                    sec[field] = std::stod(val);
                else if (existing.is_array())
                    sec[field] = json::parse(val);   // "[1,0,0]"
                else
                    sec[field] = val;
            }
            catch (const std::exception& e) {
                LH_CORE_ERROR("RenderSettingsIO: --set bad value '{}' for '{}': {}", val, key, e.what());
                return false;
            }

            FromJson(rs, j);
            LH_CORE_INFO("RenderSettingsIO: --set {}={}", key, val);
            return true;
        }
    }
}
