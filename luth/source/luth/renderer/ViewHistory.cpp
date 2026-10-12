#include "luthpch.h"
#include "luth/renderer/ViewHistory.h"

namespace Luth
{
    void ViewHistory::Begin(u64 sceneEpoch, u64 requestEpoch, u64 settingsSig, bool cut, const Overrides& ov,
                            u64 cameraSource, u64 cameraEpoch)
    {
        ++m_RenderIndex;
        u32 r = m_Pending;
        m_Pending = 0;
        // The first render adopts the epochs it finds: Created already covers it.
        if (m_SceneEpoch != k_Never && sceneEpoch != m_SceneEpoch)       r |= HistoryReset::Scene;
        if (m_RequestEpoch != k_Never && requestEpoch != m_RequestEpoch) r |= HistoryReset::Request;
        if (m_HasSettings && settingsSig != m_SettingsSig)               r |= HistoryReset::Settings;
        if (cut)                                                         r |= HistoryReset::Cut;
        // Only within one scene: a new scene's camera arrives with the main thread's state a render before the
        // snapshot carries the new content epoch, and that switch is the Scene reset's (one reset, on the content).
        if (cameraEpoch == m_CameraEpoch && cameraSource != m_CameraSource) r |= HistoryReset::Cut;
        m_SceneEpoch = sceneEpoch; m_RequestEpoch = requestEpoch;
        m_CameraSource = cameraSource; m_CameraEpoch = cameraEpoch;
        m_SettingsSig = settingsSig; m_HasSettings = true;

        if (ov.mode == 0)      r &= HistoryReset::Created;   // control: only a fresh view (no history at all) resets
        else if (ov.mode == 2) r |= HistoryReset::Request;   // control: reset every render
        m_Reasons = r;
        m_Ignore  = ov.ignoreChannels;
        if (r) { ++m_Generation; ++m_ResetCount; }
        m_Consulted = m_WrittenNow = 0;
    }

    bool ViewHistory::Valid(HistoryChannel c)
    {
        const u32 i = static_cast<u32>(c);
        m_Consulted |= 1u << i;
        // Ignored channels (harness control) skip the reset but still need a history from the previous render.
        const bool reset = m_Reasons != 0 && (m_Ignore & (1u << i)) == 0u;
        return !reset && m_LastWrite[i] != k_Never && m_LastWrite[i] + 1 == m_RenderIndex;
    }

    void ViewHistory::Written(HistoryChannel c)
    {
        const u32 i = static_cast<u32>(c);
        m_WrittenNow |= 1u << i;
        m_LastWrite[i] = m_RenderIndex;
    }

    u32 ViewHistory::End()
    {
        return m_WrittenNow & ~m_Consulted;
    }
}
