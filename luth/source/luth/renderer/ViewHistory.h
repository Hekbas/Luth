#pragma once

#include "luth/core/types/LuthTypes.h"

#include <array>

namespace Luth
{
    // Every consumer that reads data a view wrote on an earlier render. see arch/rendering-pipeline.md "Persistence"
    enum class HistoryChannel : u8
    {
        Taa, Fog, RestirDi, RestirGi, SvgfDi, SvgfDiSpec, SvgfGi, SvgfRefl, PathTrace, Gtao, Exposure,
        Count
    };

    // Why a view's histories were reset this render (bit mask; several can coincide).
    namespace HistoryReset
    {
        enum : u32
        {
            Created  = 1u << 0,   // fresh ViewResources: allocation or resize
            Realloc  = 1u << 1,   // history textures recreated in place (quality / half-res toggle)
            Scene    = 1u << 2,   // scene content replaced (load, new, play stop)
            Cut      = 1u << 3,   // camera cut: the view's camera does not continue the last render
            Settings = 1u << 4,   // a setting that changes what the histories mean
            Request  = 1u << 5,   // scene-side request (gameplay, harness)
        };
    }

    // Per-view history validity: one reset event per render that every history consumer obeys, and the
    // per-view render counter that history ping-pong selects by. see arch/rendering-pipeline.md "History validity"
    //
    // invariant: Begin runs once per render of the view, before its UBO write; Valid/Written run while the graph
    // is set up (render-stage thread), never inside pass execute lambdas, which record on worker fibers.
    class ViewHistory
    {
    public:
        // Harness negative controls (HarnessRenderSettings::historyReset / historyIgnore).
        struct Overrides { i32 mode = 1; u32 ignoreChannels = 0; };   // mode: 0 never reset, 1 normal, 2 every render

        void Request(u32 reasons) { m_Pending |= reasons; }

        // Resolves this render's reset (epochs from the snapshot, cut from the view's camera). cameraSource and
        // cameraEpoch name the camera that drives the view (CameraParams::sourceId / sourceEpoch): another camera of
        // the same scene than last render is a cut too.
        void Begin(u64 sceneEpoch, u64 requestEpoch, u64 settingsSig, bool cut, const Overrides& ov = {},
                   u64 cameraSource = 0, u64 cameraEpoch = 0);

        // Channels that wrote history this render without asking Valid() first (the checked contract).
        u32 End();

        bool Valid(HistoryChannel c);
        void Written(HistoryChannel c);

        bool ResetThisRender() const { return m_Reasons != 0; }
        u32  Reasons()         const { return m_Reasons; }
        u64  Generation()      const { return m_Generation; }    // number of resets so far
        u64  RenderIndex()     const { return m_RenderIndex; }   // renders of this view, 1 on the first
        u32  Parity()          const { return u32(m_RenderIndex & 1u); }
        u32  ResetCount()      const { return m_ResetCount; }

    private:
        static constexpr u64 k_Never = ~u64(0);
        static constexpr size_t N = static_cast<size_t>(HistoryChannel::Count);

        std::array<u64, N> m_LastWrite{ [] { std::array<u64, N> a{}; a.fill(k_Never); return a; }() };
        u32 m_Consulted = 0, m_WrittenNow = 0;
        u32 m_Pending   = HistoryReset::Created;
        u32 m_Reasons   = 0;
        u32 m_Ignore    = 0;
        u64 m_RenderIndex = 0, m_Generation = 0;
        u32 m_ResetCount  = 0;
        u64 m_SceneEpoch = k_Never, m_RequestEpoch = k_Never, m_SettingsSig = 0;
        u64 m_CameraSource = 0, m_CameraEpoch = k_Never;
        bool m_HasSettings = false;
    };
}
