#pragma once

#include "luth/core/UUID.h"
#include "luthien/widgets/ThumbnailPreviewScene.h"

#include <nlohmann/json.hpp>

namespace Luth
{
    class Material;

    // Inspector pane for Material assets. Snapshots the JSON at the top of every Draw that has no edit
    // pending, i.e. before any widget can mutate it, so the MaterialSnapshotCommand pushed once editing
    // pauses (debounced by m_SaveTimer) holds the true pre-edit state. Embedded in InspectorPanel.
    class MaterialEditor
    {
    public:
        void Draw(Material& material);
        // Commits a pending edit now (undo/redo, shutdown), or when the inspector stopped drawing it.
        void FlushPending();
        void FlushIfNotDrawn();

        // Writes the .mat source + artifact. Shared with undo/redo so a restored state reaches disk.
        // Engine-shipped materials (luth/assets) are never written: an edit there would change every
        // project and the engine repo. It stays live for the session only.
        static void SaveMaterial(Material& material);

    private:
        // Records and saves the pending edit of `material` (the current state against m_UndoSnapshot).
        void CommitPending(Material& material);

        int   m_LastDrawFrame = -1;
        float m_SaveTimer    = 0.0f;
        bool  m_PendingSave  = false;
        UUID  m_PendingHandle = UUID::Invalid();

        // Captured when editing begins so undo can restore the full pre-edit state.
        nlohmann::json m_UndoSnapshot;
        bool m_HasUndoSnapshot = false;

        // Session-transient feature-reveal state: bits mark optional shading features force-shown for the
        // material being edited, so controls can be authored up from a zero weight without the group
        // collapsing. Reset when the edited material changes; never persisted (the weight is authoritative).
        UUID m_RevealHandle = UUID::Invalid();
        u32  m_RevealMask = 0;

        // Per-MaterialEditor orbit state for the pinned-footer 3D preview.
        UI::ThumbnailPreviewScene::OrbitCamera m_OrbitCam;

        static constexpr float kAutoSaveDelay = 0.5f; // seconds idle before autosave fires
    };
}
