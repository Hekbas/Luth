#include "lepch.h"
#include "luthien/panels/RenderPanel.h"
#include "luthien/EditorSnapshot.h"
#include "luthien/EditorSettings.h"
#include "luthien/Editor.h"
#include "luth/scene/Scene.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/renderer/settings/PostProcessSettings.h"
#include "luth/renderer/settings/RestirSettings.h"
#include "luth/renderer/settings/RestirGiSettings.h"
#include "luth/renderer/settings/EmissiveLightSettings.h"
#include "luth/renderer/settings/SvgfSettings.h"
#include "luth/renderer/resources/TextureBudget.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include "luthien/widgets/Icons.h"
#include "luthien/widgets/Widgets.h"
#include "luthien/CommandHistory.h"
#include "luthien/commands/ComponentEditCommand.h"

namespace Luth
{
    namespace
    {
        // Category tabs, ordered by pipeline stage (light -> denoise -> world -> finish -> reference path).
        // Section bodies gate on the active tab; search mode renders every title-matching section flat.
        // Appended only: the selected tab persists as an index in the editor settings.
        enum RenderTab { Tab_Lighting, Tab_Denoise, Tab_Environment, Tab_Post, Tab_PathTrace, Tab_Geometry, Tab_Count };
        const char* const kTabLabels[Tab_Count] = { "Lighting", "Denoise", "Environment", "Post FX", "Path Tracing", "Geometry" };

        // Label column weight against the value column's 2: settings labels run longer than inspector fields
        // ("Sky Intensity (nits)", "Scattering Intensity") and were clipped at the default dock width.
        constexpr float k_LabelWeight = 3.0f;

        // Warning glyph flagging a control that reallocates GPU resources (not just a live-mutated value) on change.
        void ReallocHint(const char* tip)
        {
            ImGui::SameLine();
            ImGui::TextDisabled(ICON_WARNING);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Reallocates GPU resources on change.\n%s", tip);
        }

        void Tip(const char* tip)
        {
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
        }

        // Share of the path's luminance its firefly clamp removed last frame (common/clamp_stats.slang).
        void ClampReadout(RenderingSystem* rs, u32 path)
        {
            const auto& c = rs->GetPipeline().GetLastClampReadout();
            const f64 frac = c.seen[path] > 0.0 ? c.removed[path] / c.seen[path] : 0.0;
            UI::PropertyLabel("Clamped Energy");
            ImGui::TextDisabled("%.3f %%", frac * 100.0);
            ImGui::PopItemWidth();
        }

        // SVGF tunables shared by all four denoised signals (DI / GI / Specular / DI-Spec).
        // specRough: roughness edge-stop row (Specular + DI-Spec, where the a-trous consumes phiRough).
        // confidence: history-cap confidence row (the Specular signal is traced, so it has no reservoir confidence).
        void DrawSvgfControls(SvgfSettings& sv, const char* id, bool specRough, bool confidence)
        {
            if (UI::BeginProperties(id, k_LabelWeight)) {
                UI::Property("Enabled", sv.enabled);
                Tip("Denoise this signal (Schied 2017 SVGF). Off passes the raw input through (the A/B compare).");
                UI::Property("Color Alpha", sv.alphaColor, 0.01f, 0.0f, 1.0f);
                Tip("Temporal EMA blend for color at steady state.\nLower = more accumulation / stability, more lag under motion.");
                UI::Property("Moments Alpha", sv.alphaMoments, 0.01f, 0.0f, 1.0f);
                Tip("Temporal EMA blend for the luminance moments (variance estimate)\nthat drives a-trous edge-stopping. Usually tracks Color Alpha.");
                UI::Property("Depth Threshold", sv.depthThreshold, 0.005f, 0.0f, 1.0f);
                Tip("Relative linear-depth tolerance for accepting reprojected history.");
                UI::Property("Normal Threshold", sv.normalThreshold, 0.005f, 0.0f, 1.0f);
                Tip("Min dot(prevN, currN) to accept reprojected history (1 = identical normals).");
                UI::Property("Anti-Firefly Sigma", sv.antiFireflySigma, 0.1f, 0.0f, 32.0f);
                Tip("Clamps each incoming sample to its 3x3 neighbourhood mean + k*sigma before temporal\naccumulation, so one hot pixel cannot seed a history-long streak. 0 = off.");
                if (confidence) {
                    UI::Property("Confidence Scale", sv.confidenceScale, 0.01f, 0.0f, 2.0f);
                    Tip("How strongly low reservoir confidence (its sample count) shortens\nthe history cap, so fresh / post-boil reservoirs re-converge in a few frames. 0 = off.");
                }

                int atrous = static_cast<int>(sv.atrousIterations);
                if (UI::Property("A-trous Iterations", atrous, 0, 8)) sv.atrousIterations = static_cast<u32>(atrous);
                Tip("Edge-aware wavelet levels (footprint doubles each level).\nMore = smoother + wider; fewer = sharper + noisier.");

                int cap = static_cast<int>(sv.historyCap);
                if (UI::Property("History Cap", cap, 1, 64)) sv.historyCap = static_cast<u32>(cap);
                Tip("Temporal accumulation length clamp (alpha floor = 1/cap).\nHigher = more stable, more ghosting under motion.");

                UI::Property("Luma Sigma", sv.phiColor, 0.1f, 0.1f, 64.0f);
                Tip("Luminance edge-stopping sigma - the primary tuning knob.\nLower preserves detail; higher blurs across lighting changes.");
                UI::Property("Normal Sigma", sv.phiNormal, 1.0f, 1.0f, 256.0f);
                Tip("Normal edge-stopping exponent (higher = sharper normal edges).");
                UI::Property("Depth Sigma", sv.phiDepth, 0.05f, 0.0f, 8.0f);
                Tip("Depth edge-stopping scale (fwidth-normalized).");
                if (specRough) {
                    UI::Property("Roughness Sigma", sv.phiRough, 0.005f, 0.0f, 1.0f);
                    Tip("Roughness edge-stop for the a-trous filter: stops specular radiance smearing across\nmaterials of different roughness (mirror vs rough panel). 0 = off.");
                }
                UI::EndProperties();
            }
        }
    }

    RenderPanel::RenderPanel()
    {
        m_WindowID = "Render";
        LH_LOG(Editor, info, "Created Render panel");
    }

    void RenderPanel::OnInit()
    {
        m_RS = SystemRegistry::GetSystem<RenderingSystem>();
    }

    void RenderPanel::OnGather(EditorSnapshotBuilder& builder)
    {
        // Settings UI mutates RenderingSystem post-process settings live; nothing to capture in gather.
        builder.Add<RenderSettingsSnapshot>();
    }

    void RenderPanel::OnDraw(const EditorSnapshot& /*snapshot*/)
    {
        LH_PROFILE_FUNCTION();
        if (!m_RS) return;

        ImGui::PushFont(Editor::GetIconRegular());
        std::string title = ICON_FILM + std::string("  Render");
        const bool open = BeginWindow(title.c_str());
        ImGui::PopFont();

        if (open)
        {
            auto& settings = Editor::GetSettings();
            auto& pp       = m_RS->GetPostProcessSettings();

            // ---- Top bar: search only (the Raster/Path-Trace toggle lives in the Scene toolbar) ----
            UI::FilterBox("RenderSearch", m_Filter, sizeof(m_Filter), "Search settings...");
            ImGui::Separator();

            const bool searching = m_Filter[0] != '\0';
            int activeTab = settings.renderPanelTab;
            if (activeTab < 0 || activeTab >= Tab_Count) activeTab = 0;

            if (!searching) {
                if (UI::SegmentedButton("RenderTabs", kTabLabels, Tab_Count, &activeTab))
                    settings.renderPanelTab = activeTab;
                ImGui::Spacing();
            }

            // Section gate: tab mode uses a collapsing header (drawn only on its tab); search mode uses a flat
            // always-open block when the title matches. curHeader tells endSection whether to close a header.
            bool curHeader = false;
            auto beginSection = [&](RenderTab owner, const char* label) -> bool {
                if (searching) {
                    if (!UI::PassesFilter(m_Filter, label)) return false;
                    ImGui::SeparatorText(label);
                    curHeader = false;
                    return true;
                }
                if (activeTab != static_cast<int>(owner)) return false;
                curHeader = true;
                return UI::BeginCollapsingHeader(label, true);
            };
            auto endSection = [&]() { if (curHeader) UI::EndCollapsingHeader(); };

            // ---- Lighting (AO + direct/indirect RT) ----
            if (beginSection(Tab_Lighting, "Ambient Occlusion (GTAO)")) {
                auto& gtao = pp.gtao;
                if (UI::BeginProperties("GTAOProps", k_LabelWeight)) {
                    UI::Property("Enabled", gtao.enabled);
                    UI::Property("Half Resolution", gtao.halfRes);
                    ReallocHint("Trace AO at half-res (XeGTAO default), then upscale. ~4x fewer AO pixels.");
                    UI::Property("Intensity", gtao.intensity, 0.01f, 0.0f, 3.0f);
                    UI::Property("Radius (m)", gtao.radius, 0.01f, 0.05f, 5.0f);
                    UI::Property("Falloff", gtao.falloff, 0.01f, 0.0f, 1.0f);
                    UI::Property("Power", gtao.power, 0.01f, 0.1f, 4.0f);

                    const char* sliceItems[] = { "2", "3", "4", "8" };
                    int sliceIdx = (gtao.sliceCount == 2) ? 0 : (gtao.sliceCount == 3) ? 1 : (gtao.sliceCount == 4) ? 2 : 3;
                    if (UI::PropertyCombo("Slice Count", sliceIdx, sliceItems, IM_ARRAYSIZE(sliceItems))) {
                        const int values[] = { 2, 3, 4, 8 };
                        gtao.sliceCount = values[sliceIdx];
                    }
                    UI::Property("Steps / Slice", gtao.stepsPerSlice, 1, 6);
                    UI::Property("Temporal", gtao.temporal);
                    UI::Property("Visualize AO", gtao.visualize);
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Lighting, "ReSTIR DI")) {
                auto& rs = m_RS->GetRestirSettings();
                if (UI::BeginProperties("RestirProps", k_LabelWeight)) {
                    UI::Property("Enabled", rs.enabled);
                    Tip("Spatiotemporal reservoir resampling for shadowed point lights.\nOff falls back to the unshadowed Forward+ cluster loop. Requires a TLAS (RT).");
                    UI::Property("Half Resolution", rs.halfResolution);
                    ReallocHint("Trace + denoise DI at half-res, then bilateral-upscale. ~4x fewer rays/denoise pixels.");
                    UI::Property("Specular", rs.specular);
                    Tip("Demodulated point-light specular via a dedicated SVGF channel + combined RIS target.\nOff = diffuse-only DI.");
                    if (rs.specular) {
                        UI::Property("Specular Intensity", rs.specularIntensity, 0.01f, 0.0f, 4.0f);
                        UI::Property("Specular Firefly Clamp", rs.diSpecClamp, 1.0f, 0.0f, 512.0f);
                        Tip("Luminance cap on the demodulated spec lobe, in exposed units. Smooth metals drive D_GGX and\n1/(4*NoV) to huge values at grazing angles; this bounds the spike before the denoiser smears it.");
                        ClampReadout(m_RS, 0);
                    }

                    int candidateCount = static_cast<int>(rs.candidateCount);
                    if (UI::Property("Candidate Count (M)", candidateCount, 1, 64)) rs.candidateCount = static_cast<u32>(candidateCount);
                    Tip("Initial RIS candidates sampled per pixel before the visibility ray.\nHigher = less noise, more cost.");

                    int temporalMCap = static_cast<int>(rs.temporalMCap);
                    if (UI::Property("Temporal M-Cap", temporalMCap, 1, 64)) rs.temporalMCap = static_cast<u32>(temporalMCap);
                    Tip("History confidence clamp (prev.M <= cap * curr.M).\nLower = more responsive, more noise; higher = more stable, more lag.");

                    UI::Property("Temporal Depth Threshold", rs.temporalDepthThreshold, 0.005f, 0.0f, 1.0f);
                    UI::Property("Temporal Normal Threshold", rs.temporalNormalThreshold, 0.005f, 0.0f, 1.0f);

                    int spatialNeighbours = static_cast<int>(rs.spatialNeighbours);
                    if (UI::Property("Spatial Neighbours", spatialNeighbours, 0, 16)) rs.spatialNeighbours = static_cast<u32>(spatialNeighbours);
                    Tip("Random disk neighbours merged per pixel in the spatial pass. 0 = spatial reuse off.");

                    int spatialRadius = static_cast<int>(rs.spatialRadius);
                    if (UI::Property("Spatial Radius (px)", spatialRadius, 1, 64)) rs.spatialRadius = static_cast<u32>(spatialRadius);
                    UI::Property("Spatial Depth Threshold", rs.spatialDepthThreshold, 0.005f, 0.0f, 1.0f);
                    UI::Property("Spatial Normal Threshold", rs.spatialNormalThreshold, 0.005f, 0.0f, 1.0f);
                    UI::Property("Roughness Threshold", rs.roughnessThreshold, 0.005f, 0.0f, 1.0f);
                    Tip("Spatial reuse rejects neighbours whose roughness differs by more than this.\nStops smooth metals importing diffuse-shaped reservoirs (spec fireflies).");
                    UI::Property("Boiling Filter", rs.boilingStrength, 0.005f, 0.0f, 1.0f);
                    Tip("Resets reservoirs whose weight exceeds ~(10/strength - 9)x their 8x8 threadgroup's\naverage before they persist as history (0.2 = ~41x). Kills crawling bright blobs. 0 = off.");
                    UI::Property("Denoiser Confidence Norm", rs.confidenceNorm, 1.0f, 1.0f, 4096.0f);
                    Tip("Reservoir sample count (M) that maps to full denoiser confidence; the shade pass\nwrites saturate(M / norm) into the signal's alpha for SVGF history-cap control.");
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Lighting, "ReSTIR GI")) {
                auto& gi = m_RS->GetRestirGiSettings();
                if (UI::BeginProperties("RestirGiProps", k_LabelWeight)) {
                    UI::Property("Enabled", gi.enabled);
                    Tip("1-bounce indirect-diffuse GI via per-pixel path reservoirs.\nAdded on top of direct lighting. Requires a TLAS (RT).");
                    UI::Property("Half Resolution", gi.halfResolution);
                    ReallocHint("Trace + denoise GI at half-res, then bilateral-upscale. ~4x fewer rays/denoise pixels.");
                    UI::Property("Max Indirect (firefly)", gi.maxIndirect, 0.5f, 0.0f, 100.0f);
                    Tip("The GI path's one firefly control: luminance clamp on each sample's radiance (hit or sky)\nbefore reuse, in exposed units. Lower kills fireflies harder; higher preserves bright bounces.");
                    ClampReadout(m_RS, 1);

                    int giMCap = static_cast<int>(gi.temporalMCap);
                    if (UI::Property("Temporal M-Cap", giMCap, 1, 64)) gi.temporalMCap = static_cast<u32>(giMCap);
                    int giMaxAge = static_cast<int>(gi.maxReservoirAge);
                    if (UI::Property("Max Reservoir Age", giMaxAge, 1, 120)) gi.maxReservoirAge = static_cast<u32>(giMaxAge);
                    Tip("Discard temporal samples older than this many frames (staleness cap).");

                    UI::Property("Temporal Depth Threshold", gi.temporalDepthThreshold, 0.005f, 0.0f, 1.0f);
                    UI::Property("Temporal Normal Threshold", gi.temporalNormalThreshold, 0.005f, 0.0f, 1.0f);

                    int giNeighbours = static_cast<int>(gi.spatialNeighbours);
                    if (UI::Property("Spatial Neighbours", giNeighbours, 0, 16)) gi.spatialNeighbours = static_cast<u32>(giNeighbours);
                    int giRadius = static_cast<int>(gi.spatialRadius);
                    if (UI::Property("Spatial Radius (px)", giRadius, 1, 64)) gi.spatialRadius = static_cast<u32>(giRadius);
                    UI::Property("Spatial Depth Threshold", gi.spatialDepthThreshold, 0.005f, 0.0f, 1.0f);
                    UI::Property("Spatial Normal Threshold", gi.spatialNormalThreshold, 0.005f, 0.0f, 1.0f);
                    UI::Property("Boiling Filter", gi.boilingStrength, 0.005f, 0.0f, 1.0f);
                    Tip("Resets reservoirs whose luminance * W exceeds ~(10/strength - 9)x their 8x8\nthreadgroup's average before they persist as history (0.2 = ~41x). Kills GI boiling. 0 = off.");
                    UI::Property("Denoiser Confidence Norm", gi.confidenceNorm, 0.5f, 1.0f, 256.0f);
                    Tip("Reservoir sample count (M) that maps to full denoiser confidence; the shade pass\nwrites saturate(M / norm) into the signal's alpha for SVGF history-cap control.");

                    UI::Property("2nd Albedo (scaffold)", gi.secondaryAlbedo, 0.01f, 0.0f, 1.0f);
                    Tip("Constant fallback albedo for the secondary hit - only used when the\nshader's GI_USE_SCAFFOLD_LO debug path is enabled (real material otherwise).");
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Lighting, "Radiance Cache")) {
                auto& rc = m_RS->GetRadianceCacheSettings();
                if (UI::BeginProperties("RadianceCacheProps", k_LabelWeight)) {
                    UI::Property("Enabled", rc.enabled);
                    Tip("World-space irradiance cache with feedback: GI and reflection hits read it, so light\nbounces past the first hit. Scene-global; cleared on scene change.");
                    UI::Property("Rough Specular", rc.roughSpecular);
                    Tip("Reflections own the base specular lobe at every roughness, shading rough hits from the cache\n(needs RT reflections).");
                    UI::Property("Transparents", rc.transparents);
                    Tip("Transparent ambient from the cache instead of the unoccluded sky.");
                    UI::Property("Environment Sampling", rc.envSampling);
                    Tip("Importance-sample the sky at ray hits (MIS with the BSDF ray).");
                    int frames = static_cast<int>(rc.accumulationFrames);
                    if (UI::Property("Accumulation Frames", frames, 1, 255)) rc.accumulationFrames = static_cast<u32>(frames);
                    Tip("History window in updates. Shorter reacts faster and is noisier; light changes use 2 for a while.");
                    UI::Property("Scene Scale", rc.sceneScale, 1.0f, 1.0f, 1000.0f);
                    Tip("Voxels per metre at the nearest level; voxels double with each doubling of camera distance.");
                    int tile = static_cast<int>(rc.updateTile);
                    if (UI::Property("Update Tile (px)", tile, 1, 32)) rc.updateTile = static_cast<u32>(tile);
                    int paths = static_cast<int>(rc.maxUpdatePaths);
                    if (UI::Property("Update Path Budget", paths, 1024, 262144)) rc.maxUpdatePaths = static_cast<u32>(paths);
                    Tip("Most update paths per frame; past it the tile grows with resolution, so the update costs the same\nat any output size.");
                    int verts = static_cast<int>(rc.maxPathVertices);
                    if (UI::Property("Path Vertices", verts, 1, 6)) rc.maxPathVertices = static_cast<u32>(verts);
                    UI::Property("Firefly Clamp", rc.fireflyClamp, 1.0f, 0.0f, 4096.0f);
                    Tip("The cache path's one firefly control: luminance clamp on each irradiance sample, exposed units.");
                    ClampReadout(m_RS, 4);
                    const f64 mib = static_cast<f64>(m_RS->GetPipeline().GetRadianceCache().Bytes()) / (1024.0 * 1024.0);
                    UI::PropertyLabel("Memory");
                    ImGui::TextDisabled("%.0f MiB", mib);
                    ImGui::PopItemWidth();
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Lighting, "RT Reflections")) {
                auto& rf = m_RS->GetReflectionsSettings();
                if (UI::BeginProperties("ReflectionsProps", k_LabelWeight)) {
                    UI::Property("Enabled", rf.enabled);
                    Tip("Ray-traced specular reflections (supersedes SSR).\nComposited into the specular IBL below the roughness cutoff. Requires a TLAS (RT).");
                    UI::Property("Half Resolution", rf.halfResolution);
                    ReallocHint("Trace + denoise reflections at half-res, then bilateral-upscale. Large GPU win.");
                    UI::Property("Roughness Fade Start", rf.roughnessFadeStart, 0.01f, 0.0f, 1.0f);
                    Tip("Full RT reflection at or below this roughness.");
                    UI::Property("Roughness Fade End", rf.roughnessFadeEnd, 0.01f, 0.0f, 1.0f);
                    Tip("Pure prefiltered-env IBL above this roughness; smoothstep blend between Start and End.");
                    UI::Property("Max Ray Distance", rf.maxRayDistance, 1.0f, 0.0f, 10000.0f);
                    UI::Property("Min Lobe Alpha", rf.minLobeAlpha, 0.0002f, 0.0f, 0.05f);
                    Tip("GGX rough^2 floor. Spreads near-mirror lobes so the 1-spp ray stops point-sampling\nbright hits into fireflies the 3-tap specular denoiser cannot remove.");
                    UI::Property("Firefly Clamp", rf.fireflyClamp, 1.0f, 0.0f, 256.0f);
                    Tip("The reflection path's one firefly control: luminance cap on each ray's radiance, in\nexposed units (it follows the camera, not the scene).");
                    ClampReadout(m_RS, 2);
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Lighting, "Emissive Lights")) {
                auto& em = m_RS->GetEmissiveLightSettings();
                if (UI::BeginProperties("EmissiveLightProps", k_LabelWeight)) {
                    UI::Property("Enabled", em.enabled);
                    Tip("Emissive-material triangles as sampled area lights (ReSTIR DI/GI + reflections).\nRides with ReSTIR DI: DI off -> emitters keep self-glow only. Requires a TLAS (RT).");
                    UI::Property("Min Power", em.minPowerLum, 0.0001f, 0.0f, 1.0f);
                    Tip("Drop emissive triangles whose luminous power (2pi * area * luminance) is below this.\nCulls faint emitters from the light list.");
                    UI::EndProperties();
                }
                endSection();
            }

            // ---- Denoisers ----
            if (beginSection(Tab_Denoise, "Denoisers (SVGF)")) {
                const char* kChannels[] = { "DI", "GI", "Specular", "DI-Spec" };
                int dt = settings.renderDenoiserTab;
                if (dt < 0 || dt >= IM_ARRAYSIZE(kChannels)) dt = 0;
                if (UI::SegmentedButton("SvgfChannel", kChannels, IM_ARRAYSIZE(kChannels), &dt))
                    settings.renderDenoiserTab = dt;
                ImGui::Spacing();
                switch (dt) {
                    case 0:  DrawSvgfControls(m_RS->GetSvgfSettings(),       "SvgfDI",     false, true);  break;
                    case 1:  DrawSvgfControls(m_RS->GetSvgfGiSettings(),     "SvgfGI",     false, true);  break;
                    case 2:  DrawSvgfControls(m_RS->GetSvgfSpecSettings(),   "SvgfSpec",   true,  false); break;
                    default: DrawSvgfControls(m_RS->GetSvgfDiSpecSettings(), "SvgfDiSpec", true,  true);  break;
                }
                endSection();
            }

            // ---- Environment ----
            // Scene-owned (SceneEnvironment, saved in the .luth): sky radiance and the camera exposure the
            // scene was authored for. Units per PhotometricUnits.h.
            if (beginSection(Tab_Environment, "Sky and Exposure")) {
                auto& vrs = m_RS->GetViewRenderSettings();
                if (UI::BeginProperties("IblProps", k_LabelWeight)) {
                    if (auto scene = Editor::GetActiveScene()) {
                        SceneEnvironment& env = scene->GetEnvironment();
                        // Each committed edit is one undo step: the environment's registry JSON with the edited key
                        // set back to its pre-edit value, against the current state.
                        auto commitEnv = [&](const char* name, const char* key, Reflect::json oldValue) {
                            const Reflect::json now = Reflect::EnvironmentType().Save(&env, Reflect::ComponentInfo::k_EditState);
                            Reflect::json before = now;
                            Reflect::SetPath(before, key, std::move(oldValue));
                            auto cmd = std::make_unique<EnvironmentEditCommand>(name, scene.get(), std::move(before), now);
                            if (!cmd->IsNoOp()) CommandHistory::Execute(std::move(cmd));
                        };
                        auto envFloat = [&](const char* label, const char* key, f32& value, f32 speed, f32 lo, f32 hi) {
                            const UI::EditState st = UI::Property(label, value, speed, lo, hi);
                            if (st.committed) commitEnv((std::string("Change ") + label).c_str(), key, UI::ConsumeItemPreEdit<float>(st.itemId));
                        };
                        {
                            static const char* const kModes[] = { "Manual", "Auto" };
                            int mode = static_cast<int>(env.exposure.mode);
                            const int old = mode;
                            if (UI::PropertyCombo("Exposure", mode, kModes, 2).changed && mode != old) {
                                env.exposure.mode = static_cast<SceneEnvironment::Exposure::Mode>(mode);
                                commitEnv("Change Exposure Mode", "exposure.mode", kModes[old]);
                            }
                            Tip("Auto meters the image and adapts to it, per view.");
                        }
                        envFloat("Exposure (EV100)", "exposure.ev100", env.exposure.ev100, 0.05f, -6.0f, 20.0f);
                        Tip(env.exposure.IsAuto() ? "Where the eye starts in a new view or scene."
                                                  : "Manual camera exposure. EV 14-15 daylight, 8-10 bright interior, 3-6 dim interior.");
                        if (env.exposure.IsAuto()) {
                            envFloat("Min EV100", "exposure.minEV100", env.exposure.minEV100, 0.05f, -10.0f, 25.0f);
                            Tip("How far the eye adapts to the dark.");
                            envFloat("Max EV100", "exposure.maxEV100", env.exposure.maxEV100, 0.05f, -10.0f, 25.0f);
                            envFloat("Meter From (%)", "exposure.lowPercent", env.exposure.lowPercent, 0.1f, 0.0f, 100.0f);
                            Tip("The darkest pixels up to this share of the image are not metered.");
                            envFloat("Meter To (%)", "exposure.highPercent", env.exposure.highPercent, 0.1f, 0.0f, 100.0f);
                            Tip("The brightest pixels past this share of the image are not metered.");
                            envFloat("Speed Up (1/s)", "exposure.speedUp", env.exposure.speedUp, 0.05f, 0.0f, 100.0f);
                            Tip("Adaptation toward a brighter scene. 90% of a change takes 2.3 / speed seconds.");
                            envFloat("Speed Down (1/s)", "exposure.speedDown", env.exposure.speedDown, 0.05f, 0.0f, 100.0f);
                            Tip("Adaptation toward a darker scene.");
                            envFloat("Exposure Bias (stops)", "exposure.bias", env.exposure.bias, 0.05f, -10.0f, 10.0f);
                            Tip("Positive brightens. At 0 the metered mean lands on 18% grey.");
                            if (const ViewResources* vr = m_RS->GetPipeline().GetViewResources(&m_RS->GetSceneTargets())) {
                                UI::PropertyLabel("Adapted EV100");
                                const AutoExposure::Readback eye = vr->preExposureStep.last;
                                if (eye.renderIndex) ImGui::TextDisabled("%.2f (target %.2f)", eye.adaptedEV, eye.targetEV);
                                else                 ImGui::TextDisabled("-");
                                ImGui::PopItemWidth();
                            }
                        }
                        envFloat("Sky Intensity (nits)", "sky.intensity", env.sky.intensity, 50.0f, 0.0f, 1.0e6f);
                        Tip("Luminance of an HDRI texel of value 1. Lights and shows the sky.");
                        envFloat("Sky Rotation (deg)", "sky.rotation", env.sky.rotationDeg, 0.5f, -180.0f, 180.0f);
                        envFloat("Sun Threshold", "sky.sunThreshold", env.sky.sunThreshold, 1.0f, 0.0f, 10000.0f);
                        Tip("Texels near the HDRI's brightest spot and above this multiple of its median luminance\nbecome the analytic sun (unless a Directional Light is authored). 0 keeps the HDRI as is.");

                        // HDRI: drop a .hdr from the Project panel; empty = the default sky.
                        UI::PropertyLabel("Sky HDRI");
                        const std::string hdriName = (env.sky.hdri.IsValid() && AssetDatabase::Exists(env.sky.hdri))
                            ? AssetDatabase::GetMetadata(env.sky.hdri).Path.filename().string() : std::string("(default)");
                        ImGui::Button(hdriName.c_str(), ImVec2(-1, 0));
                        if (ImGui::BeginDragDropTarget()) {
                            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("ASSET_UUID")) {
                                const UUID dropped = *static_cast<const UUID*>(payload->Data);
                                if (AssetDatabase::Exists(dropped) && AssetDatabase::GetMetadata(dropped).Type == AssetType::Environment) {
                                    const UUID old = env.sky.hdri;
                                    env.sky.hdri = dropped;
                                    commitEnv("Change Sky HDRI", "sky.hdri", old.ToString());
                                }
                            }
                            ImGui::EndDragDropTarget();
                        }
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && env.sky.hdri.IsValid()) {
                            const UUID old = env.sky.hdri;
                            env.sky.hdri = UUID::Invalid();
                            commitEnv("Reset Sky HDRI", "sky.hdri", old.ToString());
                        }
                        Tip("Drop an .hdr here. Right-click to return to the default sky.");
                        ImGui::PopItemWidth();

                        const ExtractedSun& sun = m_RS->GetPipeline().GetSkySun();
                        UI::PropertyLabel("Extracted Sun");
                        if (sun.found)
                            ImGui::TextDisabled("%.0f lux, %.2f deg", (0.2126f * sun.illuminance.x + 0.7152f * sun.illuminance.y
                                                + 0.0722f * sun.illuminance.z) * env.sky.intensity, Math::Degrees(sun.angularRadius));
                        else
                            ImGui::TextDisabled("none");
                        ImGui::PopItemWidth();
                        // Participating medium: scene-owned like the sky, rendered by the fog and the path tracer.
                        ImGui::Spacing();
                        {
                            bool on = env.fog.enabled;
                            if (UI::Property("Fog", on)) { env.fog.enabled = on; commitEnv("Toggle Fog", "fog.enabled", !on); }
                            Tip("The scene's height fog. Physically parametrized; the path tracer renders the same medium.");
                        }
                        envFloat("Fog Extinction (1/m)", "fog.extinction", env.fog.extinction, 0.001f, 0.0f, 10.0f);
                        Tip("Extinction at the base height. Visibility distance ~ 3.912 / extinction (0.02 = ~200 m).");
                        envFloat("Fog Base Height (m)", "fog.baseHeight", env.fog.baseHeight, 0.1f, -10000.0f, 10000.0f);
                        envFloat("Fog Height Falloff (1/m)", "fog.falloff", env.fog.falloff, 0.001f, 0.0f, 10.0f);
                        Tip("Density halves every ln(2) / falloff metres above the base. 0 = homogeneous.");
                        envFloat("Fog Height (m)", "fog.height", env.fog.height, 1.0f, 0.0f, 100000.0f);
                        Tip("No medium above base height + this.");
                        {
                            Vec3 before = env.fog.albedo;
                            const UI::EditState st = UI::PropertyColorLinear("Fog Albedo", env.fog.albedo);
                            Vec3 pre;
                            if (st.changed && !UI::TryGetItemPreEdit<Vec3>(st.itemId, pre)) UI::SaveItemPreEdit<Vec3>(st.itemId, before);
                            if (st.committed)
                            {
                                const Vec3 o = UI::TryGetItemPreEdit<Vec3>(st.itemId, pre) ? UI::ConsumeItemPreEdit<Vec3>(st.itemId) : before;
                                commitEnv("Change Fog Albedo", "fog.albedo", Reflect::json::array({ o.x, o.y, o.z }));
                            }
                            Tip("Single-scattering albedo (scattering / extinction). Water fog ~0.95-1.");
                        }
                        envFloat("Fog Anisotropy (g)", "fog.anisotropy", env.fog.anisotropy, 0.01f, -0.95f, 0.95f);
                        Tip("Henyey-Greenstein g. 0 isotropic; water fog ~0.85 (strong forward glow around lights).");
                    }
                    UI::Property("Volumetric Fog", vrs.enableVolumetricFog);
                    Tip("Master toggle for the froxel fog pass.");
                    UI::EndProperties();
                }
                if (!settings.skyboxPath.empty())
                    ImGui::TextDisabled("HDR: %s", settings.skyboxPath.c_str());
                endSection();
            }

            if (beginSection(Tab_Environment, "Volumetric Fog")) {
                auto& vs = m_RS->GetVolumetricSettings();
                if (UI::BeginProperties("VolMaster", k_LabelWeight)) {
                    UI::Property("Enabled", settings.enableVolumetricFog);
                    Tip("Master toggle (editor preference). Off skips inject + integrate + composite passes.");
                    UI::EndProperties();
                }
                if (UI::BeginProperties("VolumetricQuality", k_LabelWeight)) {
                    const char* kQualities[] = { "Low (96x54x48)", "Medium (160x90x64)", "High (160x90x128)" };
                    int qIdx = static_cast<int>(vs.quality);
                    if (UI::PropertyCombo("Quality", qIdx, kQualities, IM_ARRAYSIZE(kQualities)))
                        vs.quality = static_cast<VolumetricSettings::Quality>(qIdx);
                    ReallocHint("Froxel grid. High is 3 x 14.7 MB per view.");
                    UI::Property("Near (m)", vs.fogNear, 0.05f, 0.05f, 10.0f);
                    UI::Property("Far (m)", vs.fogFar, 1.0f, 1.0f, 2000.0f);
                    Tip("Froxel range. Past it the medium is integrated in closed form, unshadowed.");
                    UI::EndProperties();
                }
                if (UI::BeginProperties("VolumetricInScatter", k_LabelWeight)) {
                    UI::Property("Scattering Intensity", vs.scatteringIntensity, 0.01f, 0.0f, 100.0f);
                    Tip("Art scale on all fog in-scatter. 1 = physical. Per-light scales live on the lights.");
                    UI::Property("Sky Scattering", vs.skyScattering, 0.01f, 0.0f, 100.0f);
                    Tip("Art scale on the sky's in-scatter (traced sky visibility). 0 skips its ray.");
                    UI::Property("Temporal Alpha", vs.temporalAlpha, 0.005f, 0.01f, 1.0f);
                    Tip("Weight of the fresh froxel sample. Lower = smoother, slower to respond (~1 / alpha frames).");
                    UI::Property("Blue-Noise Dither", vs.blueNoiseDither);
                    UI::EndProperties();
                }
                if (UI::BeginProperties("VolumetricNoise", k_LabelWeight)) {
                    UI::Property("Noise Scale",    vs.noiseScale,    0.005f, 0.001f, 1.0f);
                    Tip("World-space frequency (1/m). Larger = smaller clumps. Raster only (art layer).");
                    UI::Property("Noise Strength", vs.noiseStrength, 0.01f,  0.0f,   1.0f);
                    UI::Property("Wind (m/s)",     vs.noiseWind,     0.05f);
                    UI::EndProperties();
                }
                if (UI::BeginProperties("VolumetricViz", k_LabelWeight)) {
                    UI::Property("Viz Density Scale",    vs.vizScaleDensity,   0.1f, 0.0f, 50.0f);
                    UI::Property("Viz In-Scatter Scale", vs.vizScaleInScatter, 0.01f, 0.0f, 10.0f);
                    UI::Property("Viz Overlay Opacity",  vs.vizOpacity,        0.01f, 0.0f, 1.0f);
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Environment, "Wind")) {
                auto& w = m_RS->GetWindSettings();
                if (UI::BeginProperties("WindProps", k_LabelWeight)) {
                    UI::Property("Enabled", w.enabled);
                    Tip("Global wind on static wind-deformable meshes.\nOff = bind pose (the deform compute writes the un-bent vertex).");
                    UI::Property("Direction", w.direction, 0.05f);
                    Tip("Sway direction in WORLD space (transformed into each mesh's object space at dispatch).");
                    UI::Property("Strength", w.strength, 0.01f, 0.0f, 4.0f);
                    UI::Property("Main Bend Scale", w.mainBendScale, 0.01f, 0.0f, 2.0f);
                    Tip("Sway along the wind direction, scaled by vertex height (local +Y).");
                    UI::Property("Detail Scale", w.detailScale, 0.005f, 0.0f, 1.0f);
                    Tip("Per-vertex shimmer along the normal (leaf flutter / cloth folds).");
                    UI::Property("Frequency", w.frequency, 0.05f, 0.0f, 10.0f);
                    UI::Property("Gust Strength", w.gustStrength, 0.01f, 0.0f, 2.0f);
                    UI::Property("Gust Frequency", w.gustFrequency, 0.01f, 0.0f, 4.0f);
                    UI::Property("Turbulence", w.turbulenceAmplitude, 0.005f, 0.0f, 1.0f);
                    UI::Property("Turbulence Frequency", w.turbulenceFrequency, 0.01f, 0.0f, 6.0f);
                    UI::EndProperties();
                }
                endSection();
            }

            // ---- Post FX ----
            if (beginSection(Tab_Post, "Transparency (OIT)")) {
                auto& ts = m_RS->GetTransparencySettings();
                if (UI::BeginProperties("TransparencyProps", k_LabelWeight)) {
                    const char* modeItems[] = { "Sorted (back-to-front)", "OIT (per-pixel linked list)" };
                    int modeIdx = static_cast<int>(ts.mode);
                    if (UI::PropertyCombo("Mode", modeIdx, modeItems, IM_ARRAYSIZE(modeItems)))
                        ts.mode = static_cast<Luth::TransparencyMode>(modeIdx);
                    Tip("Sorted: per-mesh back-to-front alpha blend. OIT: per-pixel linked-list store + exact sorted resolve.");

                    int budget = static_cast<int>(ts.avgLayersBudget);
                    if (UI::Property("OIT Layer Budget (avg)", budget, 1, 16)) ts.avgLayersBudget = static_cast<u32>(budget);
                    ReallocHint("Node pool = w*h*budget*20 B per view (1080p @ 4 = ~166 MB). Reallocates on change.");

                    int resolveK = static_cast<int>(ts.maxResolveK);
                    if (UI::Property("OIT Resolve Layers (K)", resolveK, 1, 16)) ts.maxResolveK = static_cast<u32>(resolveK);
                    Tip("Nearest fragments exact-sorted per pixel; deeper fragments tail-merge into the farthest slot.");
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Post, "Anti-Aliasing")) {
                if (UI::BeginProperties("TaaProps", k_LabelWeight)) {
                    auto& up = m_RS->GetUpscalerSettings();
                    static const char* const kPresets[] = { "Native", "Quality (67%)", "Balanced (58%)", "Performance (50%)" };
                    static const char* const kKernels[] = { "Legacy", "Jittered" };
                    int preset = static_cast<int>(up.preset), kernel = static_cast<int>(up.kernel);
                    if (UI::PropertyCombo("Upscaling", preset, kPresets, 4)) up.preset = static_cast<UpscalerPreset>(preset);
                    Tip("Extent the scene is lit at, per axis, before the temporal upscaler.\nReallocates on change. Path tracing is always native.");
                    if (UI::PropertyCombo("Resolve Kernel", kernel, kKernels, 2)) up.kernel = static_cast<UpscalerKernel>(kernel);
                    Tip("Jittered weights samples by their sub-pixel position and is always used when upscaling.");
                    UI::Property("Texture Sharpness", up.mipOffset, 0.05f, -2.0f, 0.0f);
                    Tip("Mip bias on top of the preset's own, while TAA jitters the view.\nLower = sharper textures, more shimmer. Materials opt out with Stable Mips.");
                    UI::Property("Reactive Mask", up.reactiveMask);
                    Tip("Moving glass and other transparents keep less history.");
                    UI::Property("TAA", pp.taaEnabled);
                    Tip("Karis14 temporal AA (YCoCg-clip + closest-depth velocity dilation + luma feedback).\nReads slim-G-buffer motion. Disables jitter when off.\nOff below Native, the image is only enlarged with a bilinear filter.");
                    UI::Property("Temporal Blend (alpha)", pp.taaTemporalAlpha, 0.005f, 0.05f, 0.3f);
                    Tip("Current-frame feedback weight (Karis default 0.1 = 90% history).\nLower = smoother + more ghosting; higher = sharper + more flicker.");
                    UI::EndProperties();
                }
                if (UI::BeginProperties("SpecAaProps", k_LabelWeight)) {
                    UI::Property("Specular AA", pp.specularAaEnabled);
                    Tip("Tokuyoshi 2019 - lifts BRDF roughness from screen-space normal curvature.\nKills specular sparkle on curved metal at glancing angles.");
                    UI::Property("Sigma", pp.specularAaSigma, 0.01f, 0.0f, 1.0f);
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Post, "Bloom")) {
                if (UI::BeginProperties("BloomProps", k_LabelWeight)) {
                    UI::Property("Threshold", pp.bloomThreshold, 0.01f, 0.0f, 5.0f);
                    UI::Property("Intensity", pp.bloomIntensity, 0.005f, 0.0f, 1.0f);
                    UI::Property("Radius", pp.bloomRadius, 0.01f, 0.0f, 2.0f);
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Post, "Display Transform")) {
                if (UI::BeginProperties("ToneMapProps", k_LabelWeight)) {
                    const char* looks[] = { "AgX", "AgX Punchy" };
                    int look = static_cast<int>(pp.look);
                    if (UI::PropertyCombo("Look", look, looks, IM_ARRAYSIZE(looks)))
                        pp.look = static_cast<DisplayLook>(look);
                    Tip("The one display transform is AgX (neutral-preserving, with a path to white). Punchy is a\ncontrast/saturation look on top of it.");
                    const char* transfers[] = { "Gamma 2.2", "sRGB (piecewise)" };
                    int transfer = static_cast<int>(pp.displayTransfer);
                    if (UI::PropertyCombo("Transfer", transfer, transfers, IM_ARRAYSIZE(transfers)))
                        pp.displayTransfer = static_cast<DisplayTransfer>(transfer);
                    UI::Property("Paper White (nits)", pp.paperWhiteNits, 1.0f, 80.0f, 400.0f);
                    UI::Property("Display Peak (nits)", pp.peakNits, 10.0f, 80.0f, 10000.0f);
                    Tip("Stored for the HDR output path: AgX's log window grows by log2(peak / paper white) stops. The\nswapchain is SDR today, so the transform runs at peak = paper white regardless.");
                    UI::Property("Exposure Compensation", pp.exposureCompensation, 0.05f, -8.0f, 8.0f);
                    Tip("Stops on top of the scene's EV100 (Environment tab). A display grade: it does not\nmove any firefly clamp.");
                    UI::Property("Contrast", pp.contrast, 0.01f, 0.5f, 2.0f);
                    UI::Property("Saturation", pp.saturation, 0.01f, 0.0f, 2.0f);
                    UI::EndProperties();
                }
                endSection();
            }

            if (beginSection(Tab_Post, "Lens")) {
                if (UI::BeginProperties("VignetteProps", k_LabelWeight)) {
                    UI::Property("Vignette Amount", pp.vignetteAmount, 0.01f, 0.0f, 1.0f);
                    UI::Property("Vignette Hardness", pp.vignetteHardness, 0.01f, 0.0f, 1.0f);
                    UI::Property("Grain", pp.grainAmount, 0.001f, 0.0f, 0.2f);
                    UI::Property("Chromatic Aberration", pp.chromaticAberration, 0.001f, 0.0f, 0.02f);
                    UI::EndProperties();
                }
                endSection();
            }

            // ---- Path Tracing ----
            if (beginSection(Tab_PathTrace, "Path Tracer")) {
                auto& pt = m_RS->GetPathTraceSettings();
                ImGui::TextDisabled("Activate via the Raster/Path Trace switch at the top.");
                if (UI::BeginProperties("PathTraceProps", k_LabelWeight)) {
                    int spp = static_cast<int>(pt.samplesPerFrame);
                    if (UI::Property("Samples / Frame", spp, 1, 4)) pt.samplesPerFrame = static_cast<u32>(spp);
                    Tip("Paths per pixel each frame. Higher converges faster but a long megakernel risks a GPU TDR.");
                    int mb = static_cast<int>(pt.maxBounces);
                    if (UI::Property("Max Bounces", mb, 1, 16)) pt.maxBounces = static_cast<u32>(mb);
                    int rr = static_cast<int>(pt.rrStartDepth);
                    if (UI::Property("RR Start Depth", rr, 1, 16)) pt.rrStartDepth = static_cast<u32>(rr);
                    Tip("Russian roulette begins after this bounce depth (unbiased path termination).");
                    UI::Property("Firefly Clamp", pt.fireflyClamp, 1.0f, 0.0f, 10000.0f);   // 0 = unbiased
                    ClampReadout(m_RS, 3);
                    Tip("Luminance clamp on INDIRECT bounces (primary stays unbiased). High = true ground-truth.");
                    UI::Property("Accumulate", pt.accumulate);
                    Tip("Progressive accumulation (resets on camera/scene change). Off = single-frame noisy preview.");
                    UI::EndProperties();
                }
                endSection();
            }

            // Convergence lives with the Path Tracer settings it operates on (read-out + reset).
            if (beginSection(Tab_PathTrace, "Convergence")) {
                if (ImGui::Button("Reset Accumulation"))
                    m_RS->GetPipeline().GetPathTrace().RequestReset();
                ImGui::SameLine();
                ImGui::Text("%u spp accumulated", m_RS->GetPipeline().GetPathTrace().GetLastSampleCount());
                endSection();
            }

            // ---- Geometry: GPU-driven culling, LODs, VRAM budget ----
            if (beginSection(Tab_Geometry, "Culling and LOD")) {
                auto& gs = m_RS->GetGeometrySettings();
                if (UI::BeginProperties("GeometryProps", k_LabelWeight)) {
                    UI::Property("GPU Driven", gs.gpuDriven);
                    Tip("Prepass, slim G-buffer and forward draw GPU-culled, compacted indirect lists (one draw per\npipeline bucket). Off = the per-object loop.");
                    UI::Property("Occlusion Culling", gs.occlusion);
                    Tip("Two-pass HZB occlusion. Off = frustum only.");
                    UI::Property("LODs", gs.lod);
                    UI::Property("LOD Error (px)", gs.lodErrorPixels, 0.05f, 0.0f, 16.0f);
                    Tip("Coarsest LOD whose projected simplification error stays under this many pixels in every view.\nRaster and the TLAS always use the same LOD.");
                    UI::Property("Force LOD", gs.forceLod, -1, 8);
                    Tip("-1 = automatic. Otherwise every instance at this LOD (clamped per mesh).");
                    UI::EndProperties();
                }
                if (const ViewResources* vr = m_RS->GetPipeline().GetViewResources(&m_RS->GetSceneTargets()); vr && vr->cull.latest.valid)
                    ImGui::Text("Scene view: %u of %u items drawn, %.2f M triangles", vr->cull.latest.draws[2], vr->cull.latest.items,
                                vr->cull.latest.triangles[2] / 1.0e6);
                endSection();
            }
            if (beginSection(Tab_Geometry, "Memory")) {
                auto& ms = m_RS->GetMemorySettings();
                if (UI::BeginProperties("MemoryProps", k_LabelWeight)) {
                    int vram = static_cast<int>(ms.vramBudgetMB), tex = static_cast<int>(ms.textureBudgetMB);
                    if (UI::Property("VRAM Budget (MB)", vram, 0, 65536)) ms.vramBudgetMB = static_cast<u32>(std::max(vram, 0));
                    Tip("0 = min(9 GiB, the OS device-local budget).");
                    if (UI::Property("Texture Budget (MB)", tex, 0, 65536)) ms.textureBudgetMB = static_cast<u32>(std::max(tex, 0));
                    Tip("0 = 60 % of the VRAM budget. Applies to textures as they load: an overflowing BCn texture\nskips its top mips. Reload the scene to re-apply.");
                    UI::EndProperties();
                }
                const auto heap = VulkanAllocator::GetDeviceLocalBudget();
                const auto tb   = TextureBudget::GetStats();
                ImGui::Text("Device-local: %.0f / %.0f MB budget (OS %.0f MB)", heap.usage / 1048576.0, tb.vramBudgetBytes / 1048576.0,
                            heap.budget / 1048576.0);
                ImGui::Text("Textures: %.0f / %.0f MB, %u capped", tb.textureBytes / 1048576.0, tb.textureBudgetBytes / 1048576.0, tb.capped);
                endSection();
            }
        }

        ImGui::End();
    }
}
