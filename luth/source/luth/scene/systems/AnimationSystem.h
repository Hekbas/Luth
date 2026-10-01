#pragma once

#include "luth/scene/systems/ISystem.h"
#include "luth/scene/components/AnimationController.h"
#include "luth/jobs/JobSystem.h"
#include "luth/renderer/resources/AnimationClip.h"
#include "luth/renderer/resources/Skeleton.h"

#include <memory>

namespace Luth::Component { struct Animation; }

namespace Luth
{
    class Model;

    // Game-stage system that samples each Animation / AnimationController, blends layer poses in
    // SQT space, propagates bind-space-to-bone-space matrices through the Skeleton hierarchy, and
    // uploads the resulting bone matrices to BoneMatrixBuffer for GPU skinning. App holds it still while the
    // Frame Debugger is Frozen so per-draw replay sees a stable pose. See arch/animation-system.md.
    class AnimationSystem : public ISystem
    {
    public:
        AnimationSystem();
        ~AnimationSystem();
        void Update(Scene* scene) override;

        // Places BoneAttachment entities on their posed bones. Runs after the post-simulation TransformSystem pass
        // (the owner's world pose includes this frame's physics and root motion) and writes parent-local Transforms,
        // so a following PropagateDirty carries the attachment and its children. Returns whether any moved;
        // outChained reports an attachment riding another attachment, which needs another resolve after propagating.
        static bool ResolveAttachments(Scene* scene, bool* outChained = nullptr);

    private:
        struct EvalJobData {
            entt::registry* registry;
            std::vector<entt::entity>* entities;
            u32 totalCount;
        };
        static void EvaluateAnimJob(JobSystem::JobArgs args);

        // Keyframe sampling
        static u32 FindKeyIndex(const std::vector<VectorKey>& keys, f32 time);
        static u32 FindKeyIndex(const std::vector<QuatKey>& keys, f32 time);
        static Vec3 SamplePosition(const BoneTrack& track, f32 time);
        static Quat SampleRotation(const BoneTrack& track, f32 time);
        static Vec3 SampleScale(const BoneTrack& track, f32 time);

        // SQT blending helpers
        using BonePose = Component::BonePose;

        static void SampleClipSQT(
            const AnimationClip& clip,
            const Skeleton& skeleton,
            f32 timeSeconds,
            std::vector<BonePose>& outPoses);

        static void BlendPoses(
            const std::vector<BonePose>& a,
            const std::vector<BonePose>& b,
            f32 alpha,
            std::vector<BonePose>& result,
            const std::vector<bool>& boneMask);

        static void PosesToLocalTransforms(
            const std::vector<BonePose>& poses,
            std::vector<Mat4>& outLocal);

        static void PropagateAndUpload(
            const Skeleton& skeleton,
            const std::vector<Mat4>& localTransforms,
            Component::Animation& anim,
            entt::registry& registry,
            entt::entity entity,
            const std::shared_ptr<Model>& model);

        static void EvaluateBlended(
            entt::registry& registry,
            entt::entity entity,
            const std::shared_ptr<Model>& model,
            const Skeleton& skeleton,
            Component::Animation& anim);

        // Track allocated entities to detect removals
        std::vector<entt::entity> m_PreviousEntities;
        entt::connection m_DestroyConnection;
    };
}
