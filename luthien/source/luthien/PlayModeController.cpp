#include "lepch.h"
#include "luthien/PlayModeController.h"
#include "luthien/Editor.h"
#include "luthien/CommandHistory.h"
#include "luthien/EditorSelection.h"
#include "luthien/events/EditorSignals.h"
#include "luth/events/EventBus.h"
#include "luth/scene/Scene.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/scene/ModelReload.h"
#include "luth/renderer/resources/Model.h"

namespace Luth
{
    static void PublishPlayState(PlayState from, PlayState to)
    {
        EventBus::Enqueue<PlayStateChangedSignal>(BusType::MainThread, from, to);
    }

    void PlayModeController::EnterPlay()
    {
        if (s_State != PlayState::Editing) return;

        auto scene = Editor::GetActiveScene();
        if (!scene) {
            LH_LOG(Editor, warn, "PlayModeController::EnterPlay - no active scene");
            return;
        }

        s_Snapshot = SceneSerializer::SaveToString(*scene);
        s_DeferredReloads.clear();
        s_SavedDirtyFlag = Editor::IsDirty();
        // History survives Play: commands resolve entities by UUID and the snapshot restore keeps them.
        CommandHistory::SetBlocked(true);

        const PlayState from = s_State;
        s_State = PlayState::Playing;
        s_StepRequested = false;
        PublishPlayState(from, s_State);
        LH_LOG(Editor, info, "Play: enter");
    }

    void PlayModeController::Pause()
    {
        if (s_State != PlayState::Playing) return;
        const PlayState from = s_State;
        s_State = PlayState::Paused;
        PublishPlayState(from, s_State);
        LH_LOG(Editor, info, "Play: pause");
    }

    void PlayModeController::Resume()
    {
        if (s_State != PlayState::Paused) return;
        const PlayState from = s_State;
        s_State = PlayState::Playing;
        PublishPlayState(from, s_State);
        LH_LOG(Editor, info, "Play: resume");
    }

    void PlayModeController::Stop()
    {
        if (s_State == PlayState::Editing) return;

        auto scene = Editor::GetActiveScene();
        bool remapped = false;
        if (scene && !s_Snapshot.empty()) {
            if (!SceneSerializer::LoadFromString(*scene, s_Snapshot, /*preserveAssets=*/true)) {
                LH_LOG(Editor, error, "PlayModeController::Stop - failed to restore scene snapshot");
            }
            else {
                // The snapshot predates the reloads that landed during Play: replay them in order.
                for (const auto& d : s_DeferredReloads) {
                    const auto r = ModelReload::Apply(*scene, d.id, static_cast<const Model&>(*d.prev),
                                                      static_cast<const Model&>(*d.next));
                    remapped = remapped || r.remapped || r.removed || r.added;
                }
            }
        }
        s_Snapshot.clear();
        s_DeferredReloads.clear();

        CommandHistory::SetBlocked(false);
        Editor::ResetDirtyState(s_SavedDirtyFlag);
        if (remapped) {
            // Undo entries name the old mesh indices; the scene must be saved to keep the new ones.
            CommandHistory::Clear();
            Editor::MarkDirty();
        }
        // The restore recreated every entity, so selected handles point at recycled slots.
        EditorSelection::ClearSelection();

        const PlayState from = s_State;
        s_State = PlayState::Editing;
        s_StepRequested = false;
        PublishPlayState(from, s_State);
        LH_LOG(Editor, info, "Play: stop (scene restored)");
    }

    void PlayModeController::RequestStep()
    {
        if (s_State != PlayState::Paused) return;
        s_StepRequested = true;
    }

    bool PlayModeController::ConsumeStepRequest()
    {
        const bool r = s_StepRequested;
        s_StepRequested = false;
        return r;
    }

    void PlayModeController::DeferModelReload(UUID id, std::shared_ptr<Asset> prev, std::shared_ptr<Asset> next)
    {
        s_DeferredReloads.push_back({ id, std::move(prev), std::move(next) });
    }
}
