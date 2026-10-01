#pragma once

#include "luth/scene/systems/ISystem.h"
#include "luth/scene/Components.h"
#include "luth/jobs/JobSystem.h"
#include "luth/core/diagnostics/Profiler.h"
#include "luth/core/time/Time.h"

namespace Luth
{
    // Propagates local-to-world transforms. invariant: parent levels finish before child levels dispatch
    // (level-parallel BFS, one Counter per level), so any child reading its parent's WorldTransform sees an
    // up-to-date value without a barrier. The hierarchy version counter drives the BFS rebuild.
    //
    // Update is the full pass at the start of the game stage (every world matrix and ActiveInHierarchy).
    // PropagateDirty runs after each phase that moves things (physics, animation, attachments): it recomputes only
    // entities whose Transform is dirty or whose parent it recomputed in the same pass, so simulated poses reach
    // their children and the snapshot in the frame they were produced.
    class TransformSystem : public ISystem
    {
    public:
        TransformSystem() {}

        struct TransformJobData
        {
            entt::registry* registry;
            std::vector<entt::entity>* entities;
            u32 totalCount;
            u32 groupSize;
            u32 pass;          // stamp written into every recomputed WorldTransform
            bool dirtyOnly;    // skip entities that are clean and whose parent this pass left alone
        };

        static void UpdateTransformsJob(JobSystem::JobArgs args)
        {
            LH_PROFILE_FUNCTION();

            TransformJobData* data = (TransformJobData*)args.data;
            entt::registry& reg = *data->registry;

            // Dispatch creates one job per group. Each job processes a range of entities.
            const u32 frame = Time::GetFrameCount();
            u32 start = args.jobIndex;
            u32 end = std::min(start + data->groupSize, data->totalCount);

            for (u32 i = start; i < end; i++)
            {
                entt::entity entity = (*data->entities)[i];

                if (!reg.valid(entity) || !reg.all_of<Component::Transform, Component::WorldTransform>(entity)) continue;

                auto& transform = reg.get<Component::Transform>(entity);
                auto& world = reg.get<Component::WorldTransform>(entity);

                const Component::Parent* parentLink = reg.try_get<Component::Parent>(entity);
                if (data->dirtyOnly && !transform.IsDirty)
                {
                    const bool parentMoved = parentLink &&
                        reg.get<Component::WorldTransform>(parentLink->Value).PassStamp == data->pass;
                    if (!parentMoved) continue;
                }

                // Update local matrix
                if (transform.IsDirty)
                {
                    Mat4 rotation = Math::ToMat4(Quat(Math::Radians(transform.Rotation)));
                    transform.LocalMatrix = Math::Translate(Mat4(1.0f), transform.Position)
                        * rotation
                        * Math::Scale(Mat4(1.0f), transform.Scale);
                }

                // Update world matrix. Parent is already up to date (level-order processing).
                // Active-in-hierarchy rides the same parent-before-child order, propagating Disabled down.
                const bool selfDisabled = reg.all_of<Component::Disabled>(entity);
                if (parentLink)
                {
                    const auto& parentWorld = reg.get<Component::WorldTransform>(parentLink->Value);
                    world.Matrix = parentWorld.Matrix * transform.LocalMatrix;
                    world.ActiveInHierarchy = parentWorld.ActiveInHierarchy && !selfDisabled;
                }
                else
                {
                    world.Matrix = transform.LocalMatrix;
                    world.ActiveInHierarchy = !selfDisabled;
                }

                // A simulating system's presentation pose for this frame replaces the TRS result.
                if (const auto* pose = reg.try_get<Component::PresentationPose>(entity); pose && pose->Frame == frame)
                    world.Matrix = pose->World;

                transform.IsDirty = false;
                world.PassStamp = data->pass;
            }
        }

        void Update(Scene* scene) override
        {
            LH_PROFILE_FUNCTION();
            RunPass(scene, /*dirtyOnly*/ false);
        }

        // Recompute what moved since the last pass, and everything under it.
        void PropagateDirty(Scene* scene)
        {
            LH_PROFILE_FUNCTION();
            RunPass(scene, /*dirtyOnly*/ true);
        }

    private:
        void RunPass(Scene* scene, bool dirtyOnly)
        {
            // Rebuild if version changed OR roots exist but no levels (first-frame init). A reparent leaves both
            // entities clean, so a dirty pass after one recomputes everything.
            if (scene->GetHierarchyVersion() != m_LastHierarchyVersion || (m_Levels.empty() && !scene->GetRootEntities().empty()))
            {
                RebuildHierarchy(scene);
                m_LastHierarchyVersion = scene->GetHierarchyVersion();
                dirtyOnly = false;
            }

            // 0 is the default stamp of a new WorldTransform, so it never names a pass.
            if (++m_Pass == 0) ++m_Pass;

            JobSystem::Counter counter;
            TransformJobData jobData;
            jobData.registry = &scene->Registry();
            jobData.groupSize = 64;
            jobData.pass = m_Pass;
            jobData.dirtyOnly = dirtyOnly;

            for (auto& level : m_Levels)
            {
                if (level.empty()) continue;

                jobData.entities = &level;
                jobData.totalCount = (u32)level.size();
                JobSystem::Dispatch(jobData.totalCount, jobData.groupSize, UpdateTransformsJob, &jobData, &counter, "TransformUpdate");
                JobSystem::WaitForCounter(&counter);
            }
        }

        void RebuildHierarchy(Scene* scene)
        {
            LH_PROFILE_FUNCTION();
            m_Levels.clear();
            
            // Level 0: Roots
            m_Levels.push_back({});
            for (auto entity : scene->GetRootEntities())
                m_Levels[0].push_back((entt::entity)entity);

            // BFS
            size_t currentLevel = 0;
            entt::registry& reg = scene->Registry();

            while (true)
            {
                std::vector<entt::entity> nextLevel;
                // Reserve optimization?
                
                for (auto parent : m_Levels[currentLevel])
                {
                    if (reg.any_of<Component::Children>(parent))
                    {
                        const auto& children = reg.get<Component::Children>(parent).Value;
                        for (auto child : children)
                            nextLevel.push_back((entt::entity)child);
                    }
                }

                if (nextLevel.empty()) break;
                m_Levels.push_back(std::move(nextLevel));
                currentLevel++;
            }
        }

        std::vector<std::vector<entt::entity>> m_Levels;
        u32 m_LastHierarchyVersion = 0;
        u32 m_Pass = 0;
    };
}
