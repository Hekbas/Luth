#include "luthpch.h"
#include "ModelImporter.h"
#include "luth/core/types/LuthMath.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/MetaFile.h"
#include "luth/resources/Image.h"
#include "luth/renderer/PhotometricUnits.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/AssetSerializer.h"
#include "luth/resources/importers/TextureResolver.h"
#include "luth/resources/importers/ProjectTextureIndex.h"
#include "luth/resources/importers/TextureBaker.h"
#include "luth/resources/importers/ImportReport.h"
#include "luth/resources/importers/GeometryCook.h"
#include "luth/resources/importers/GltfSource.h"
#include "luth/resources/importers/AnimationClipImporter.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Skeleton.h"
#include "luth/renderer/resources/AnimationClip.h"
#include "luth/jobs/SpinLock.h"

#include <assimp/Importer.hpp>
#include <assimp/scene.h>
#include <assimp/postprocess.h>
#include <assimp/GltfMaterial.h>
#include <fstream>
#include <queue>
#include <algorithm>
#include <cctype>

namespace Luth
{
    // Published report from the most recent completed import. Model imports can run concurrently (ImportDirty dispatches one job per dirty
    // asset), so each import fills its own ImportContext::Report and publishes it here once at the end under s_ReportLock; the editor reads
    // a copy under the same lock.
    static ImportReport s_LastImportReport;
    static SpinLock s_ReportLock;

    // Caller holds s_ReportLock.
    static void PublishReport(ImportReport& report)
    {
        report.Serial = s_LastImportReport.Serial + 1;
        s_LastImportReport = report;
    }

    ImportReport ModelImporter::GetLastImportReport()
    {
        SpinLockGuard lock(s_ReportLock);
        return s_LastImportReport;
    }

    // ---- Import Settings Serialization ----

    ModelImportSettings ModelImportSettings::FromJson(const nlohmann::json& j)
    {
        ModelImportSettings s;
        s.ImportNormals                = j.value("import_normals", true);
        s.ImportTangents               = j.value("import_tangents", false);
        s.RecalculateNormals           = j.value("recalculate_normals", false);
        s.OptimizeMesh                 = j.value("optimize_mesh", true);
        s.MarkDeformable               = j.value("mark_deformable", false);
        s.ScaleFactor                  = j.value("scale_factor", 1.0f);
        s.UpAxis                       = j.value("up_axis", -1);
        s.BakeAxisConversion           = j.value("bake_axis_conversion", true);
        s.SkinMeshTransform            = static_cast<MeshTransformMode>(j.value("skin_mesh_transform", 0));
        s.ExtractClipsAsSeparateAssets = j.value("extract_clips_as_separate_assets", true);
        s.ImportCameras                = j.value("import_cameras", true);
        s.ImportLights                 = j.value("import_lights", true);
        s.PhysicsBake                  = static_cast<PhysicsBakeMode>(j.value("physics_bake", 0));
        s.AutoDetectTextureRoles       = j.value("auto_detect_texture_roles", true);
        s.ConventionAutoBind           = j.value("convention_auto_bind", true);
        s.RefreshMaterialsOnReimport   = j.value("refresh_materials_on_reimport", false);
        return s;
    }

    nlohmann::json ModelImportSettings::ToJson() const
    {
        return {
            { "import_normals",                  ImportNormals },
            { "import_tangents",                 ImportTangents },
            { "recalculate_normals",             RecalculateNormals },
            { "optimize_mesh",                   OptimizeMesh },
            { "mark_deformable",                 MarkDeformable },
            { "scale_factor",                    ScaleFactor },
            { "up_axis",                         UpAxis },
            { "bake_axis_conversion",            BakeAxisConversion },
            { "skin_mesh_transform",             static_cast<int>(SkinMeshTransform) },
            { "extract_clips_as_separate_assets", ExtractClipsAsSeparateAssets },
            { "import_cameras",                  ImportCameras },
            { "import_lights",                   ImportLights },
            { "physics_bake",                    static_cast<int>(PhysicsBake) },
            { "auto_detect_texture_roles",       AutoDetectTextureRoles },
            { "convention_auto_bind",            ConventionAutoBind },
            { "refresh_materials_on_reimport",   RefreshMaterialsOnReimport }
        };
    }

    // ---- Helpers ----
    static Mat4 AxisCorrectionMatrix(const aiScene* scene)
    {
        Mat4 correction = Mat4(1.0f);

        if (scene->mMetaData) {
            int upAxis = 1, frontAxis = 1;
            int upSign = 1, frontSign = 1;
            bool hasUp = false, hasFront = false;

            hasUp = scene->mMetaData->Get("UpAxis", upAxis);
            hasFront = scene->mMetaData->Get("FrontAxis", frontAxis);

            if (hasUp) { upSign = upAxis >= 0 ? 1 : -1; upAxis = abs(upAxis); }
            if (hasFront) { frontSign = frontAxis >= 0 ? 1 : -1; frontAxis = abs(frontAxis); }

            if (hasUp && upAxis == 2) {
                correction = Math::Rotate(correction, Math::Radians(-90.0f), Vec3(1.0f, 0.0f, 0.0f));
                if (hasFront && frontAxis == 1) {
                    correction = Math::Rotate(correction, Math::Radians(90.0f), Vec3(0.0f, 0.0f, 1.0f));
                }
            }

            if (scene->mMetaData->HasKey("AxisMode")) {
                int axisMode;
                if (scene->mMetaData->Get("AxisMode", axisMode)) {
                    if (axisMode == 2) {
                        correction = Math::Scale(correction, Vec3(-1.0f, 1.0f, 1.0f));
                    }
                }
            }
        }
        return correction;
    }

    static bool IsNearIdentity(const Mat4& m, float tolerance = 0.01f)
    {
        Mat4 identity(1.0f);
        float diff = 0.0f;
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++)
                diff += std::abs(m[c][r] - identity[c][r]);
        return diff <= tolerance;
    }

    static f32 Handedness(const Mat4& m) { return Math::Determinant(Mat3(m)) < 0.0f ? -1.0f : 1.0f; }

    // The space a skinned mesh is baked into: its node's world transform `nodeWorld`, unless only one of the node and
    // the skeleton mirrors. invariant: a clip shows joint x offset x vertex, where the node cancels out, so baking a
    // mirror the skeleton does not carry (or missing one it does) turns the animated mesh inside out. The skeleton's
    // rest pose then is the space.
    static Mat4 SkinnedMeshSpace(const aiScene* scene, const aiMesh* mesh, const Mat4& nodeWorld)
    {
        for (unsigned int b = 0; b < mesh->mNumBones; ++b)
        {
            const aiNode* joint = scene->mRootNode->FindNode(mesh->mBones[b]->mName);
            if (!joint) continue;
            Mat4 rest = AiMat4ToGLM(mesh->mBones[b]->mOffsetMatrix);
            for (; joint; joint = joint->mParent) rest = AiMat4ToGLM(joint->mTransformation) * rest;
            return Handedness(rest) == Handedness(nodeWorld) ? nodeWorld : rest;
        }
        return nodeWorld;
    }

    // Walk the scene graph from root to the first skinned mesh node, accumulating aiNode::mTransformation.
    // Captures DCC-baked rotations on mesh nodes that mOffsetMatrix (mesh-local space) doesn't account for.
    static Mat4 ComputeMeshSpaceCorrection(const aiScene* scene)
    {
        // Find the first mesh that has bones
        for (unsigned int mi = 0; mi < scene->mNumMeshes; ++mi) {
            if (!scene->mMeshes[mi]->HasBones()) continue;

            // Find which node hosts this mesh
            std::function<const aiNode*(const aiNode*, unsigned int)> FindMeshNode;
            FindMeshNode = [&](const aiNode* node, unsigned int meshIndex) -> const aiNode* {
                for (unsigned int i = 0; i < node->mNumMeshes; ++i) {
                    if (node->mMeshes[i] == meshIndex) return node;
                }
                for (unsigned int i = 0; i < node->mNumChildren; ++i) {
                    auto result = FindMeshNode(node->mChildren[i], meshIndex);
                    if (result) return result;
                }
                return nullptr;
            };

            const aiNode* meshNode = FindMeshNode(scene->mRootNode, mi);
            if (!meshNode) continue;

            // Accumulate transforms from root to mesh node (inclusive)
            std::vector<const aiNode*> chain;
            const aiNode* current = meshNode;
            while (current) {
                chain.push_back(current);
                current = current->mParent;
            }

            Mat4 accumulated(1.0f);
            for (int i = static_cast<int>(chain.size()) - 1; i >= 0; --i) {
                accumulated = accumulated * AiMat4ToGLM(chain[i]->mTransformation);
            }
            return SkinnedMeshSpace(scene, scene->mMeshes[mi], accumulated);
        }
        return Mat4(1.0f);
    }

    // ---- Skeleton Extraction ----

    static bool SceneHasBones(const aiScene* scene)
    {
        for (unsigned int i = 0; i < scene->mNumMeshes; ++i) {
            if (scene->mMeshes[i]->HasBones())
                return true;
        }
        return false;
    }

    // Collect all bone names and inverse bind poses from all meshes
    static void CollectBoneData(const aiScene* scene,
        std::unordered_map<std::string, Mat4>& boneInvBindPoses)
    {
        for (unsigned int mi = 0; mi < scene->mNumMeshes; ++mi) {
            aiMesh* mesh = scene->mMeshes[mi];
            if (!mesh->HasBones()) continue;

            for (unsigned int bi = 0; bi < mesh->mNumBones; ++bi) {
                aiBone* bone = mesh->mBones[bi];
                std::string name = bone->mName.C_Str();
                if (boneInvBindPoses.find(name) == boneInvBindPoses.end()) {
                    boneInvBindPoses[name] = AiMat4ToGLM(bone->mOffsetMatrix);
                }
            }
        }
    }

    // BFS from root builds the skeleton in topological order, including nodes that are bones or ancestors of bones.
    // meshSpaceCorrection: accumulated root-to-skinned-mesh-node transform, lifts bone poses from mesh-local into engine space.
    static void ExtractSkeleton(const aiScene* scene, Skeleton& skeleton,
        const Mat4& axisCorrection, const Mat4& meshSpaceCorrection)
    {
        std::unordered_map<std::string, Mat4> boneInvBindPoses;
        CollectBoneData(scene, boneInvBindPoses);

        if (boneInvBindPoses.empty()) return;

        // First pass: mark all nodes that are bones or ancestors of bones
        std::unordered_set<const aiNode*> relevantNodes;

        // Find all bone nodes and mark their ancestor chains
        std::function<const aiNode*(const aiNode*, const std::string&)> FindNode;
        FindNode = [&](const aiNode* node, const std::string& name) -> const aiNode* {
            if (std::string(node->mName.C_Str()) == name) return node;
            for (unsigned int i = 0; i < node->mNumChildren; ++i) {
                auto result = FindNode(node->mChildren[i], name);
                if (result) return result;
            }
            return nullptr;
        };

        auto MarkNodeAndAncestors = [&](const aiNode* node) {
            const aiNode* current = node;
            while (current) {
                if (relevantNodes.count(current)) break; // Already marked
                relevantNodes.insert(current);
                current = current->mParent;
            }
        };

        // Mark actual bone nodes and their ancestors
        for (const auto& [boneName, _] : boneInvBindPoses) {
            const aiNode* boneNode = FindNode(scene->mRootNode, boneName);
            if (!boneNode) continue;
            MarkNodeAndAncestors(boneNode);
        }

        // Mark nodes targeted by animation channels (handles $AssimpFbx$ intermediate nodes)
        for (unsigned int ai = 0; ai < scene->mNumAnimations; ++ai) {
            const aiAnimation* anim = scene->mAnimations[ai];
            for (unsigned int ci = 0; ci < anim->mNumChannels; ++ci) {
                std::string channelName = anim->mChannels[ci]->mNodeName.C_Str();
                const aiNode* channelNode = FindNode(scene->mRootNode, channelName);
                if (channelNode)
                    MarkNodeAndAncestors(channelNode);
            }
        }

        // BFS to build skeleton in topological order (parents before children)
        struct QueueEntry {
            const aiNode* node;
            i32 parentIndex;
        };

        std::queue<QueueEntry> bfsQueue;
        bfsQueue.push({ scene->mRootNode, -1 });

        while (!bfsQueue.empty()) {
            auto [node, parentIdx] = bfsQueue.front();
            bfsQueue.pop();

            if (!relevantNodes.count(node)) continue;

            std::string name = node->mName.C_Str();

            BoneInfo info;
            info.Name = name;
            info.ParentIndex = parentIdx;
            info.LocalBindPose = AiMat4ToGLM(node->mTransformation);

            // Apply axis correction to root node's local bind pose
            if (parentIdx == -1) {
                info.LocalBindPose = axisCorrection * info.LocalBindPose;
            }

            auto it = boneInvBindPoses.find(name);
            if (it != boneInvBindPoses.end()) {
                info.InverseBindPose = it->second;
            }
            // else: structural node (armature), keep identity inverse bind pose

            i32 currentIndex = static_cast<i32>(skeleton.Bones.size());
            skeleton.BoneNameToIndex[name] = currentIndex;
            skeleton.Bones.push_back(info);

            for (unsigned int i = 0; i < node->mNumChildren; ++i) {
                if (relevantNodes.count(node->mChildren[i])) {
                    bfsQueue.push({ node->mChildren[i], currentIndex });
                }
            }
        }
        
        // ---- Fix FBX Export Pose Issue ----
        // FBX stores the current timeline frame in mTransformation, NOT the T-pose. Reverse-engineer the true
        // T-pose from mOffsetMatrix to fix the "double animation" glitch.
        
        // 1. Strip the axis correction off the root temporarily to work in pure Assimp space
        for (auto& bone : skeleton.Bones) {
            if (bone.ParentIndex == -1) {
                bone.LocalBindPose = Math::Inverse(axisCorrection) * bone.LocalBindPose;
            }
        }

        // 2. Reconstruct true global poses from Assimp's Offset matrices
        std::vector<Mat4> trueGlobalBindPoses(skeleton.BoneCount(), Mat4(1.0f));
        for (u32 i = 0; i < skeleton.BoneCount(); ++i) {
            auto it = boneInvBindPoses.find(skeleton.Bones[i].Name);
            if (it != boneInvBindPoses.end()) {
                // mOffsetMatrix transforms mesh-local to bone space; its inverse is the bone global transform in
                // mesh-local space. Multiply by meshSpaceCorrection to lift into engine space (where vertices are baked).
                trueGlobalBindPoses[i] = meshSpaceCorrection * Math::Inverse(it->second);
            } else {
                // Structural node (no offset matrix): fallback to the exported pose
                i32 parent = skeleton.Bones[i].ParentIndex;
                Mat4 local = skeleton.Bones[i].LocalBindPose;
                trueGlobalBindPoses[i] = (parent >= 0) ? (trueGlobalBindPoses[parent] * local) : local;
            }
        }

        // 3. Convert true global poses back to true local poses, and re-apply axis correction to root
        for (u32 i = 0; i < skeleton.BoneCount(); ++i) {
            i32 parent = skeleton.Bones[i].ParentIndex;
            if (parent >= 0) {
                skeleton.Bones[i].LocalBindPose = Math::Inverse(trueGlobalBindPoses[parent]) * trueGlobalBindPoses[i];
            } else {
                skeleton.Bones[i].LocalBindPose = axisCorrection * trueGlobalBindPoses[i];
            }
        }

        LH_LOG(Assets, info, "ModelImporter: Extracted skeleton with {0} bones ({1} actual bones, rest structural)",
            skeleton.BoneCount(), boneInvBindPoses.size());
    }

    // Recompute InverseBindPose from the skeleton's own hierarchy. Assimp's mOffsetMatrix was computed against
    // its internal hierarchy, which may differ (e.g. $AssimpFbx$ intermediate nodes included, or axis correction
    // applied to the root). Deriving InverseBindPose from the LocalBindPose chain guarantees skin[i] = I at bind pose.
    static void RecomputeInverseBindPoses(Skeleton& skeleton)
    {
        u32 boneCount = skeleton.BoneCount();
        if (boneCount == 0) return;

        std::vector<Mat4> globalBindPose(boneCount);
        for (u32 i = 0; i < boneCount; i++)
        {
            i32 parent = skeleton.Bones[i].ParentIndex;
            globalBindPose[i] = (parent >= 0)
                ? globalBindPose[parent] * skeleton.Bones[i].LocalBindPose
                : skeleton.Bones[i].LocalBindPose;

            skeleton.Bones[i].InverseBindPose = Math::Inverse(globalBindPose[i]);
        }
    }

    // ---- Bone Weight Extraction ----

    static void ExtractBoneWeights(aiMesh* mesh, MeshData& data, const Skeleton& skeleton)
    {
        u32 vertexCount = static_cast<u32>(data.SkinnedVertices.size());

        // Temporary per-vertex bone influence counters
        std::vector<u32> influenceCount(vertexCount, 0);

        for (unsigned int bi = 0; bi < mesh->mNumBones; ++bi) {
            aiBone* bone = mesh->mBones[bi];
            std::string boneName = bone->mName.C_Str();
            i32 boneIndex = skeleton.FindBone(boneName);

            if (boneIndex < 0) {
                LH_LOG(Assets, warn, "ModelImporter: Bone '{0}' not found in skeleton", boneName);
                continue;
            }

            for (unsigned int wi = 0; wi < bone->mNumWeights; ++wi) {
                u32 vertexId = bone->mWeights[wi].mVertexId;
                f32 weight = bone->mWeights[wi].mWeight;

                if (vertexId >= vertexCount || weight <= 0.0f) continue;

                u32& count = influenceCount[vertexId];
                if (count < MAX_BONES_PER_VERTEX) {
                    data.SkinnedVertices[vertexId].BoneIDs[count] = boneIndex;
                    data.SkinnedVertices[vertexId].BoneWeights[count] = weight;
                    count++;
                }
            }
        }

        // Normalize weights and fix vertices with no influences
        for (u32 i = 0; i < vertexCount; ++i) {
            auto& sv = data.SkinnedVertices[i];

            if (influenceCount[i] == 0) {
                // No bone influences: bind to first bone with full weight
                sv.BoneIDs = IVec4(0, 0, 0, 0);
                sv.BoneWeights = Vec4(1.0f, 0.0f, 0.0f, 0.0f);
                continue;
            }

            // Normalize weights to sum to 1.0
            f32 total = sv.BoneWeights.x + sv.BoneWeights.y + sv.BoneWeights.z + sv.BoneWeights.w;
            if (total > 0.0f && std::abs(total - 1.0f) > 0.001f) {
                sv.BoneWeights /= total;
            }
        }
    }

    // ---- Animation Clip Extraction ----

    static void ExtractAnimationClips(const aiScene* scene, const Skeleton& skeleton,
        std::vector<AnimationClip>& clips)
    {
        for (unsigned int ai = 0; ai < scene->mNumAnimations; ++ai) {
            aiAnimation* anim = scene->mAnimations[ai];

            AnimationClip clip;
            clip.Name = anim->mName.C_Str();
            if (clip.Name.empty()) clip.Name = "Animation_" + std::to_string(ai);
            clip.Duration = static_cast<f32>(anim->mDuration);
            clip.TicksPerSecond = static_cast<f32>(anim->mTicksPerSecond);
            if (clip.TicksPerSecond <= 0.0f) clip.TicksPerSecond = 25.0f;

            for (unsigned int ci = 0; ci < anim->mNumChannels; ++ci) {
                aiNodeAnim* channel = anim->mChannels[ci];
                std::string nodeName = channel->mNodeName.C_Str();

                i32 boneIndex = skeleton.FindBone(nodeName);
                if (boneIndex < 0) {
                    LH_LOG(Assets, warn, "ModelImporter: Animation channel '{}' not found in skeleton - skipping", nodeName);
                    continue;
                }

                BoneTrack track;
                track.BoneIndex = boneIndex;

                // Position keyframes
                track.Positions.reserve(channel->mNumPositionKeys);
                for (unsigned int k = 0; k < channel->mNumPositionKeys; ++k) {
                    VectorKey key;
                    key.Time = static_cast<f32>(channel->mPositionKeys[k].mTime);
                    key.Value = AiVec3ToGLM(channel->mPositionKeys[k].mValue);
                    track.Positions.push_back(key);
                }

                // Rotation keyframes
                track.Rotations.reserve(channel->mNumRotationKeys);
                for (unsigned int k = 0; k < channel->mNumRotationKeys; ++k) {
                    QuatKey key;
                    key.Time = static_cast<f32>(channel->mRotationKeys[k].mTime);
                    key.Value = AiQuatToGLM(channel->mRotationKeys[k].mValue);
                    track.Rotations.push_back(key);
                }

                // Scale keyframes
                track.Scales.reserve(channel->mNumScalingKeys);
                for (unsigned int k = 0; k < channel->mNumScalingKeys; ++k) {
                    VectorKey key;
                    key.Time = static_cast<f32>(channel->mScalingKeys[k].mTime);
                    key.Value = AiVec3ToGLM(channel->mScalingKeys[k].mValue);
                    track.Scales.push_back(key);
                }

                clip.Tracks.push_back(std::move(track));

                // Detect root motion: root bone (index 0 or 1) has translation keyframes
                if (boneIndex <= 1 && channel->mNumPositionKeys > 1) {
                    clip.HasRootMotion = true;
                }
            }

            clips.push_back(std::move(clip));
        }

        LH_LOG(Assets, info, "ModelImporter: Extracted {0} animation clips", clips.size());
    }

    // ---- Mesh Processing ----

    // A baked transform that mirrors (negative determinant) turns the triangles inside out and swaps the bitangent's
    // side. Unbaked meshes keep the source order: there the instance's own determinant flips the winding at draw time.
    static bool IsMirrored(const Mat4& transform) { return Handedness(transform) < 0.0f; }

    static void AppendIndices(const aiMesh* mesh, bool mirrored, MeshData& data)
    {
        for (unsigned int i = 0; i < mesh->mNumFaces; i++) {
            const aiFace& face = mesh->mFaces[i];
            const size_t first = data.Indices.size();
            for (unsigned int j = 0; j < face.mNumIndices; j++)
                data.Indices.push_back(face.mIndices[j]);
            if (mirrored && face.mNumIndices == 3) std::swap(data.Indices[first + 1], data.Indices[first + 2]);
        }
    }

    static MeshData ProcessStaticMesh(aiMesh* mesh, const aiScene* scene, const Mat4& transform)
    {
        MeshData data;
        data.Name = mesh->mName.C_Str();
        data.MaterialIndex = mesh->mMaterialIndex;
        data.IsSkinned = false;
        const bool mirrored = IsMirrored(transform);

        data.Vertices.reserve(mesh->mNumVertices);
        for (unsigned int i = 0; i < mesh->mNumVertices; i++) {
            Vertex vertex;

            Vec4 pos = transform * Vec4(AiVec3ToGLM(mesh->mVertices[i]), 1.0f);
            vertex.Position = Vec3(pos);

            Mat3 normalMatrix = ConvertToNormalMatrix(transform);
            if (mesh->HasNormals())
                vertex.Normal = Math::Normalize(normalMatrix * AiVec3ToGLM(mesh->mNormals[i]));
            else
                vertex.Normal = Vec3(0.0f);

            if (mesh->mTextureCoords[0])
                vertex.TexCoord0 = Vec2(mesh->mTextureCoords[0][i].x, mesh->mTextureCoords[0][i].y);
            else
                vertex.TexCoord0 = Vec2(0.0f);

            if (mesh->mTextureCoords[1])
                vertex.TexCoord1 = Vec2(mesh->mTextureCoords[1][i].x, mesh->mTextureCoords[1][i].y);
            else
                vertex.TexCoord1 = Vec2(0.0f);

            if (mesh->HasTangentsAndBitangents()) {
                Vec3 T = AiVec3ToGLM(mesh->mTangents[i]);
                Vec3 B = AiVec3ToGLM(mesh->mBitangents[i]);
                Vec3 Nn = mesh->HasNormals() ? AiVec3ToGLM(mesh->mNormals[i]) : Vec3(0.0f, 0.0f, 1.0f);
                // glTF-convention handedness: the shader rebuilds bitangent = cross(N, T) * w. Compute w from
                // the raw mesh basis so mirrored-UV islands (cross gives the wrong side) shade correctly.
                float sign = (Math::Dot(Math::Cross(Nn, T), B) < 0.0f) ? -1.0f : 1.0f;
                if (mirrored) sign = -sign;
                vertex.Tangent = Vec4(Math::Normalize(normalMatrix * T), sign);
            } else {
                vertex.Tangent = Vec4(0.0f, 0.0f, 0.0f, 1.0f);
            }
            if (mesh->HasVertexColors(0)) {
                const aiColor4D& c = mesh->mColors[0][i];   // glTF COLOR_0 / FBX color set are linear; multiplied into albedo
                vertex.Color = Vec4(c.r, c.g, c.b, c.a);
            } else {
                vertex.Color = Vec4(1.0f);   // no color channel: neutral white (identity tint)
            }

            data.Vertices.push_back(vertex);
        }

        // Compute bind-pose AABB from vertex positions
        for (const auto& v : data.Vertices)
            data.BindPoseAABB.Expand(v.Position);

        AppendIndices(mesh, mirrored, data);

        return data;
    }

    // Skinned meshes bake the mesh node transform into vertices so they match the skeleton's coordinate space
    // (InverseBindPose is recomputed from the engine-side hierarchy).
    static MeshData ProcessSkinnedMesh(aiMesh* mesh, const aiScene* scene,
        const Skeleton& skeleton, const Mat4& meshTransform)
    {
        MeshData data;
        data.Name = mesh->mName.C_Str();
        data.MaterialIndex = mesh->mMaterialIndex;
        data.IsSkinned = true;

        Mat3 normalMatrix = ConvertToNormalMatrix(meshTransform);
        const bool mirrored = IsMirrored(meshTransform);

        data.SkinnedVertices.reserve(mesh->mNumVertices);
        for (unsigned int i = 0; i < mesh->mNumVertices; i++) {
            SkinnedVertex vertex;

            Vec4 pos = meshTransform * Vec4(AiVec3ToGLM(mesh->mVertices[i]), 1.0f);
            vertex.Position = Vec3(pos);

            if (mesh->HasNormals())
                vertex.Normal = Math::Normalize(normalMatrix * AiVec3ToGLM(mesh->mNormals[i]));
            else
                vertex.Normal = Vec3(0.0f);

            if (mesh->mTextureCoords[0])
                vertex.TexCoord0 = Vec2(mesh->mTextureCoords[0][i].x, mesh->mTextureCoords[0][i].y);
            else
                vertex.TexCoord0 = Vec2(0.0f);

            if (mesh->mTextureCoords[1])
                vertex.TexCoord1 = Vec2(mesh->mTextureCoords[1][i].x, mesh->mTextureCoords[1][i].y);
            else
                vertex.TexCoord1 = Vec2(0.0f);

            if (mesh->HasTangentsAndBitangents()) {
                Vec3 T = AiVec3ToGLM(mesh->mTangents[i]);
                Vec3 B = AiVec3ToGLM(mesh->mBitangents[i]);
                Vec3 Nn = mesh->HasNormals() ? AiVec3ToGLM(mesh->mNormals[i]) : Vec3(0.0f, 0.0f, 1.0f);
                // glTF-convention handedness: the shader rebuilds bitangent = cross(N, T) * w. Compute w from
                // the raw mesh basis so mirrored-UV islands (cross gives the wrong side) shade correctly.
                float sign = (Math::Dot(Math::Cross(Nn, T), B) < 0.0f) ? -1.0f : 1.0f;
                if (mirrored) sign = -sign;
                vertex.Tangent = Vec4(Math::Normalize(normalMatrix * T), sign);
            } else {
                vertex.Tangent = Vec4(0.0f, 0.0f, 0.0f, 1.0f);
            }
            if (mesh->HasVertexColors(0)) {
                const aiColor4D& c = mesh->mColors[0][i];   // glTF COLOR_0 / FBX color set are linear; multiplied into albedo
                vertex.Color = Vec4(c.r, c.g, c.b, c.a);
            } else {
                vertex.Color = Vec4(1.0f);   // no color channel: neutral white (identity tint)
            }

            // BoneIDs and BoneWeights initialized to defaults by SkinnedVertex constructor
            data.SkinnedVertices.push_back(vertex);
        }

        // Compute bind-pose AABB from vertex positions
        for (const auto& v : data.SkinnedVertices)
            data.BindPoseAABB.Expand(v.Position);

        AppendIndices(mesh, mirrored, data);

        if (mesh->HasBones()) {
            ExtractBoneWeights(mesh, data, skeleton);
        }

        return data;
    }

    static void ProcessNode(aiNode* node, const aiScene* scene, const Mat4& axisCorrection, const Mat4& parentWorld,
        std::vector<MeshData>& outMeshes, bool isSkinned, const Skeleton& skeleton)
    {
        const Mat4 world = parentWorld * AiMat4ToGLM(node->mTransformation);

        for (unsigned int i = 0; i < node->mNumMeshes; i++) {
            aiMesh* mesh = scene->mMeshes[node->mMeshes[i]];

            if (isSkinned && mesh->HasBones()) {
                outMeshes.push_back(ProcessSkinnedMesh(mesh, scene, skeleton, axisCorrection * SkinnedMeshSpace(scene, mesh, world)));
            } else {
                outMeshes.push_back(ProcessStaticMesh(mesh, scene, axisCorrection * world));
            }
        }

        for (unsigned int i = 0; i < node->mNumChildren; i++) {
            ProcessNode(node->mChildren[i], scene, axisCorrection, world, outMeshes, isSkinned, skeleton);
        }
    }

    // Static-model path: preserve the DCC node hierarchy as a topological node list, store meshes
    // un-baked (mesh-local; the entity tree composes world transforms), and extract cameras + lights.
    // Axis correction + scale factor fold onto the root node's transform (mirrors how the skinned path
    // applies axis correction to the root bone, so descendants inherit it through the hierarchy).
    static void BuildStaticSceneGraph(const aiScene* scene, const Mat4& rootCorrection,
        bool importCameras, bool importLights, bool isGltf, ModelAssetData& modelData)
    {
        // Every scene mesh processed once, un-baked. Node MeshIndices reference these by global index.
        modelData.Meshes.reserve(scene->mNumMeshes);
        for (unsigned int i = 0; i < scene->mNumMeshes; ++i)
            modelData.Meshes.push_back(ProcessStaticMesh(scene->mMeshes[i], scene, Mat4(1.0f)));

        // Cameras + lights -> defs, keyed by node name (Assimp links them to nodes by name).
        std::unordered_map<std::string, i32> cameraByName, lightByName;

        for (unsigned int i = 0; importCameras && i < scene->mNumCameras; ++i) {
            const aiCamera* cam = scene->mCameras[i];
            ModelCamera mc;
            mc.Aspect  = (cam->mAspect > 1e-4f) ? cam->mAspect : (16.0f / 9.0f);
            // mHorizontalFOV is the half horizontal angle (radians); convert to full vertical degrees.
            mc.FovYDeg = Math::Degrees(2.0f * std::atan(std::tan(cam->mHorizontalFOV) / mc.Aspect));
            mc.NearClip = cam->mClipPlaneNear;
            mc.FarClip  = cam->mClipPlaneFar;
            cameraByName[cam->mName.C_Str()] = (i32)modelData.Cameras.size();
            modelData.Cameras.push_back(mc);
        }

        for (unsigned int i = 0; importLights && i < scene->mNumLights; ++i) {
            const aiLight* light = scene->mLights[i];
            ModelLight ml;
            switch (light->mType) {
                case aiLightSource_DIRECTIONAL: ml.Type = 0; break;
                case aiLightSource_POINT:       ml.Type = 1; break;
                case aiLightSource_SPOT:
                    // Assimp cone angles are radians; treated as half-angles (glTF convention).
                    // The gatherer clamps to a sane range, so a full-angle source just imports wide.
                    ml.Type = 2;
                    ml.InnerConeAngleDeg = Math::Degrees(light->mAngleInnerCone);
                    ml.OuterConeAngleDeg = Math::Degrees(light->mAngleOuterCone);
                    break;
                default:
                    LH_LOG(Assets, warn, "ModelImporter: unsupported light type ('{}') skipped", light->mName.C_Str());
                    continue;
            }
            // Assimp folds intensity into the color magnitude; split it back out for a sane editor range.
            Vec3 color(light->mColorDiffuse.r, light->mColorDiffuse.g, light->mColorDiffuse.b);
            float maxc = std::max({ color.x, color.y, color.z });
            ml.Intensity = 1.0f;
            if (maxc > 1.0f) { ml.Intensity = maxc; color /= maxc; }
            // KHR_lights_punctual is photometric already (lux, candela). Other formats carry unitless
            // intensities, converted like v1 scenes. see PhotometricUnits.h
            if (!isGltf) ml.Intensity *= Units::kLegacyUnitScale;
            ml.Color = color;
            if (ml.Type != 0 && light->mAttenuationQuadratic > 1e-4f)   // point + spot
                ml.Range = std::clamp(std::sqrt(1.0f / (0.01f * light->mAttenuationQuadratic)), 1.0f, 10000.0f);
            lightByName[light->mName.C_Str()] = (i32)modelData.Lights.size();
            modelData.Lights.push_back(ml);
        }

        // Walk the hierarchy depth-first -> topological order (parent always precedes its children).
        std::function<void(const aiNode*, i32)> walk = [&](const aiNode* node, i32 parentIndex) {
            ModelNode mn;
            mn.Name = node->mName.C_Str();
            mn.ParentIndex = parentIndex;

            Mat4 local = AiMat4ToGLM(node->mTransformation);
            if (parentIndex < 0) local = rootCorrection * local;
            DecomposeTransform(local, mn.Translation, mn.Rotation, mn.Scale);

            for (unsigned int i = 0; i < node->mNumMeshes; ++i)
                mn.MeshIndices.push_back(node->mMeshes[i]);
            if (auto it = cameraByName.find(mn.Name); it != cameraByName.end()) mn.CameraIndex = it->second;
            if (auto it = lightByName.find(mn.Name);  it != lightByName.end())  mn.LightIndex  = it->second;

            i32 myIndex = (i32)modelData.Nodes.size();
            modelData.Nodes.push_back(std::move(mn));

            for (unsigned int i = 0; i < node->mNumChildren; ++i)
                walk(node->mChildren[i], myIndex);
        };
        walk(scene->mRootNode, -1);
    }

    // Lowercased filename stem, used to refine a texture's role beyond what the Assimp semantic type says.
    static std::string StemLower(const fs::path& p)
    {
        std::string s = p.stem().string();
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    static bool StemHasAny(const std::string& stem, std::initializer_list<const char*> needles)
    {
        for (const char* n : needles)
            if (stem.find(n) != std::string::npos) return true;
        return false;
    }

    // ORM / ARM / RMA packs carry occlusion in R, roughness in G, metallic in B, already canonical for the
    // decode, so they alias into both the occlusion and metalRough slots with no pixel transform.
    static bool IsOrmStem(const fs::path& p) { return StemHasAny(StemLower(p), { "_orm", "_arm", "_rma" }); }

    // DirectX normals (-Y green) need a flip; not reliably filename-detectable, so default to GL and let a
    // _dx suffix or the texture inspector override decide.
    // glTF factors are linear by spec; FBX / OBJ / Collada colours are display-referred sRGB.
    static bool IsGltfSource(const fs::path& p)
    {
        std::string ext = p.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return ext == ".gltf" || ext == ".glb";
    }

    static TextureRole InferNormalRole(const fs::path& p)
    {
        return StemHasAny(StemLower(p), { "_dx", "_directx" }) ? TextureRole::NormalDX : TextureRole::NormalGL;
    }

    // A metalRough/ORM-bound map is canonical unless its green channel is authored as glossiness.
    static TextureRole InferMetalRoughRole(const fs::path& p)
    {
        return StemHasAny(StemLower(p), { "_gloss", "_glossiness" })
             ? TextureRole::GlossToRoughness : TextureRole::LinearData;
    }

    // ---- Importer Logic ----

    // The id of an asset extracted from a model (AssetDatabase derives the same one for a file it meets first). The
    // same model always extracts to the same ids, so scenes keep their links when the extracted files are lost.
    static UUID DerivedUUID(const fs::path& modelPath, const std::string& clipName)
    {
        const UUID model = AssetDatabase::GetUUID(modelPath);
        if (!model.IsValid()) return UUID::Invalid();
        return MetaFile::Derive(model, clipName);
    }

    struct ImportContext {
        fs::path SourcePath;
        fs::path TextureDir;
        fs::path MaterialDir;
        const aiScene* Scene;
        GltfSource Gltf;                 // empty unless the source is glTF
        std::unordered_map<std::string, UUID> TexturePathToUUID;
        std::vector<UUID> MaterialUUIDs;
        bool AutoDetectRoles = true;
        bool ConventionAutoBind = true;
        bool RefreshMaterials = false;   // opt-in: regenerate existing .mat from source on reimport
        // Per-import, never shared across fibers: distinct source materials that sanitize to the same name must not collide on one .mat
        // path, and unresolved/degraded report entries accumulate here and then publish once (see s_ReportLock).
        std::unordered_set<std::string> UsedMaterialNames;
        ImportReport Report;
        // Project-wide texture lookup for widened resolution + convention auto-bind (built once per import).
        ProjectTextureIndex Index;
        std::optional<TextureAdopter> Adopter;   // for textures the project cannot reference where they are
        // Sampler each texture was first stamped with in this import: samplers live per image, so a second
        // reference with a different sampler is reported instead of flipping the image's sampler back and forth.
        std::unordered_map<UUID, u32, UUIDHash> SamplerByTexture;
    };

    // glTF sampler of one texture reference, in engine terms (TextureWrapMode / TextureFilterMode values).
    struct SourceSampler
    {
        int WrapU = 0, WrapV = 0, MinFilter = 0, MagFilter = 0;
        bool IsDefault() const { return WrapU == 0 && WrapV == 0 && MinFilter == 0 && MagFilter == 0; }
        u32  Key() const { return (u32)WrapU | ((u32)WrapV << 4) | ((u32)MinFilter << 8) | ((u32)MagFilter << 12); }
    };

    static int WrapFromAssimp(int mode)
    {
        switch (mode)
        {
            case aiTextureMapMode_Clamp:  return (int)TextureWrapMode::ClampToEdge;
            case aiTextureMapMode_Decal:  return (int)TextureWrapMode::ClampToEdge;   // no border mode; edge texels
            case aiTextureMapMode_Mirror: return (int)TextureWrapMode::MirroredRepeat;
            default:                      return (int)TextureWrapMode::Repeat;
        }
    }

    // glTF filter enums are the GL constants; any NEAREST variant (9728, 9984, 9986) samples nearest.
    static int FilterFromGltf(int gl)
    {
        return (gl == 9728 || gl == 9984 || gl == 9986) ? (int)TextureFilterMode::Nearest : (int)TextureFilterMode::Linear;
    }

    static SourceSampler ReadSampler(const aiMaterial* m, aiTextureType type)
    {
        SourceSampler s;
        int v = 0;
        if (m->Get(AI_MATKEY_MAPPINGMODE_U(type, 0), v) == AI_SUCCESS) s.WrapU = WrapFromAssimp(v);
        if (m->Get(AI_MATKEY_MAPPINGMODE_V(type, 0), v) == AI_SUCCESS) s.WrapV = WrapFromAssimp(v);
        if (m->Get(AI_MATKEY_GLTF_MAPPINGFILTER_MIN(type, 0), v) == AI_SUCCESS) s.MinFilter = FilterFromGltf(v);
        if (m->Get(AI_MATKEY_GLTF_MAPPINGFILTER_MAG(type, 0), v) == AI_SUCCESS) s.MagFilter = FilterFromGltf(v);
        return s;
    }

    static void ProcessTextures(ImportContext& ctx)
    {
        if (!ctx.Scene->HasTextures() && !ctx.Scene->HasMaterials()) return;

        const bool readOnly = AssetDatabase::SourcesReadOnly();
        if (!readOnly && !fs::exists(ctx.TextureDir))
            fs::create_directories(ctx.TextureDir);

        // Extract embedded textures
        for (unsigned int i = 0; i < ctx.Scene->mNumTextures; ++i)
        {
            aiTexture* texture = ctx.Scene->mTextures[i];
            std::string fileName = ctx.SourcePath.stem().string() + "_Tex_" + std::to_string(i) + ".png";
            
            // If hint is available, use it for extension
            if (texture->achFormatHint[0] != 0) {
                fileName = ctx.SourcePath.stem().string() + "_Tex_" + std::to_string(i) + "." + std::string(texture->achFormatHint);
            }

            fs::path destPath = ctx.TextureDir / fileName;

            if (!fs::exists(destPath)) {
                if (readOnly) { ++ctx.Report.Deferred; continue; }
                if (texture->mHeight == 0) {
                    // Compressed format (jpg/png), write directly
                    std::ofstream file(destPath, std::ios::binary);
                    file.write((const char*)texture->pcData, texture->mWidth);
                } else {
                    // Raw ARGB8888, would need encoding (skip for now or use stbi_write)
                    LH_LOG(Assets, warn, "Raw embedded textures not fully supported yet: {0}", fileName);
                    continue;
                }
            }

            UUID uuid = AssetDatabase::GetOrCreateUUID(destPath, AssetType::Texture);
            
            // Map "*0", "*1" to this UUID
            ctx.TexturePathToUUID["*" + std::to_string(i)] = uuid;
        }
    }

    // A number of a glTF JSON object, or `fallback` when the object, the key or the type is not there.
    static f32 JsonFloat(const nlohmann::json* obj, const char* key, f32 fallback)
    {
        if (!obj || !obj->is_object()) return fallback;
        const auto it = obj->find(key);
        return (it != obj->end() && it->is_number()) ? it->get<f32>() : fallback;
    }

    static Vec3 JsonVec3(const nlohmann::json* obj, const char* key, const Vec3& fallback)
    {
        if (!obj || !obj->is_object()) return fallback;
        const auto it = obj->find(key);
        if (it == obj->end() || !it->is_array() || it->size() != 3) return fallback;
        Vec3 v;
        for (int i = 0; i < 3; ++i)
        {
            if (!(*it)[i].is_number()) return fallback;
            v[i] = (*it)[i].get<f32>();
        }
        return v;
    }

    static UUID ProcessMaterial(ImportContext& ctx, aiMaterial* aiMat, int index)
    {
        aiString name;
        aiMat->Get(AI_MATKEY_NAME, name);
        std::string matName = name.C_Str();
        if (matName.empty()) matName = "Material_" + std::to_string(index);

        // Sanitize name
        std::replace(matName.begin(), matName.end(), ':', '_');
        std::replace(matName.begin(), matName.end(), '/', '_');
        std::replace(matName.begin(), matName.end(), '\\', '_');

        // Uniquify within this import: two source materials that sanitize to the same string must not share one .mat path, or the second
        // GetUUID-hits the first and silently aliases it, giving every mesh on the collided slot the wrong material. Assimp material order
        // is stable, so the suffixing stays deterministic across reimports.
        {
            std::string base = matName;
            int dup = 1;
            while (ctx.UsedMaterialNames.count(matName))
                matName = base + "_" + std::to_string(dup++);
            ctx.UsedMaterialNames.insert(matName);
        }

        fs::path matPath = ctx.MaterialDir / (matName + ".mat");

        // Non-fatal fidelity losses, one line each per material (two Assimp slots can name the same texture).
        std::unordered_set<std::string> degradedSeen;
        auto Degrade = [&](const std::string& reason) {
            if (!degradedSeen.insert(reason).second) return;
            LH_LOG(Assets, warn, "ModelImporter: '{0}' {1}", matName, reason);
            ctx.Report.Degraded.push_back({ matName, matPath, reason });
        };
        // Ahead of the early returns: a kept .mat lacks these as much as a new one.
        for (const std::string& ext : ctx.Gltf.UnsupportedMaterialExtensions(index))
            Degrade("uses " + ext + ", which is not imported");

        // Create-once by default: an existing .mat is reused verbatim so Material Editor edits survive a
        // reimport. Opt-in RefreshMaterials regenerates it from source (same UUID/meta kept; content rewritten).
        // The file decides, not the registry: during shutdown, or before the watcher has registered a dropped folder,
        // the database does not know a .mat that is there, and writing it again would lose the user's edits.
        const UUID derived = DerivedUUID(ctx.SourcePath, "material:" + matName);
        const bool onDisk = fs::exists(matPath);
        if (AssetDatabase::SourcesReadOnly())
        {
            if (!onDisk || ctx.RefreshMaterials) ++ctx.Report.Deferred;
            return onDisk ? AssetDatabase::GetOrCreateUUID(matPath, AssetType::Material, derived) : UUID::Invalid();
        }
        const UUID existingUUID = onDisk ? AssetDatabase::GetOrCreateUUID(matPath, AssetType::Material, derived)
                                         : AssetDatabase::GetUUID(matPath);
        if (onDisk && !ctx.RefreshMaterials) return existingUUID;

        // Create new Material
        nlohmann::json matJson;
        UUID pbrUUID = AssetDatabase::GetUUID(FileSystem::EngineAssetsPath("shaders/pbr_vert.slang"));
        matJson["version"] = 3;   // Material kMaterialVersion: linear factors, nits, factors multiply their maps
        matJson["shader"] = pbrUUID.IsValid() ? pbrUUID.ToString() : "";
        // Render mode (Opaque=0/Cutout=1/Transparent=2; Fade=3 is editor-only): glTF alphaMode wins,
        // else opacity<1 -> Transparent. The opacity>0.001 floor dodges the FBX "0 means default" quirk.
        int renderMode = 0;
        float opacity = 1.0f;
        aiMat->Get(AI_MATKEY_OPACITY, opacity);
        bool translucentOpacity = (opacity > 0.001f && opacity < 1.0f);

        aiString alphaMode;
        if (aiMat->Get(AI_MATKEY_GLTF_ALPHAMODE, alphaMode) == AI_SUCCESS) {
            std::string mode = alphaMode.C_Str();
            if (mode == "MASK")       renderMode = 1;
            else if (mode == "BLEND") renderMode = 2;
        }
        else if (translucentOpacity) {
            renderMode = 2;
        }
        matJson["render_mode"] = renderMode;

        float alphaCutoff;
        if (aiMat->Get(AI_MATKEY_GLTF_ALPHACUTOFF, alphaCutoff) == AI_SUCCESS)
            matJson["alpha_cutoff"] = alphaCutoff;

        // Two-sided -> CullMode::None (Back=0, Front=1, None=2). Leave the default (Back) otherwise.
        int twoSided = 0;
        if (aiMat->Get(AI_MATKEY_TWOSIDED, twoSided) == AI_SUCCESS && twoSided != 0)
            matJson["cull_mode"] = 2;

        // Material factors -> direct keys (color/metalness/roughness). The u_* uniform channel never
        // reached the GPU (no Set-1 block in pbr), so importing into it silently dropped the factors.
        aiColor4D color;
        if (aiMat->Get(AI_MATKEY_BASE_COLOR, color) == AI_SUCCESS ||
            aiMat->Get(AI_MATKEY_COLOR_DIFFUSE, color) == AI_SUCCESS) {
            // Fold a separate opacity scalar (FBX/OBJ) into base-color alpha when the source carries one.
            float a = translucentOpacity ? opacity : color.a;
            if (!IsGltfSource(ctx.SourcePath)) {
                color.r = Image::SrgbToLinear(color.r);
                color.g = Image::SrgbToLinear(color.g);
                color.b = Image::SrgbToLinear(color.b);
            }
            matJson["color"] = { color.r, color.g, color.b, a };
        }

        const bool gltf = IsGltfSource(ctx.SourcePath);
        float floatVal;
        if (aiMat->Get(AI_MATKEY_METALLIC_FACTOR, floatVal) == AI_SUCCESS)  matJson["metalness"] = floatVal;
        if (aiMat->Get(AI_MATKEY_ROUGHNESS_FACTOR, floatVal) == AI_SUCCESS) matJson["roughness"] = floatVal;

        // glTF extensions with a .mat key. Gated to glTF: Assimp fills the same keys from other formats with
        // conventions that differ (an OBJ Ni of 1 would read as IOR 1, no specular at all).
        if (gltf)
        {
            // KHR_materials_ior (Assimp leaves it 0 when absent).
            if (aiMat->Get(AI_MATKEY_REFRACTI, floatVal) == AI_SUCCESS && floatVal >= 1.0f)
                matJson["ior"] = floatVal;

            // KHR_materials_transmission + _volume. No volume (thickness 0) is the glTF thin-walled case.
            if (aiMat->Get(AI_MATKEY_TRANSMISSION_FACTOR, floatVal) == AI_SUCCESS && floatVal > 0.0f)
            {
                matJson["transmission"] = floatVal;
                float thick = 0.0f;
                aiMat->Get(AI_MATKEY_VOLUME_THICKNESS_FACTOR, thick);
                matJson["thinWalled"] = !(thick > 0.0f);
                if (thick > 0.0f) matJson["thickness"] = thick;
                float dist = 0.0f;
                aiColor3D att(1.0f, 1.0f, 1.0f);
                aiMat->Get(AI_MATKEY_VOLUME_ATTENUATION_COLOR, att);
                if (aiMat->Get(AI_MATKEY_VOLUME_ATTENUATION_DISTANCE, dist) == AI_SUCCESS && dist > 0.0f && std::isfinite(dist))
                    matJson["attenuation"] = { att.r, att.g, att.b, dist };
                if (aiMat->GetTextureCount(aiTextureType_TRANSMISSION) > 0)
                    Degrade("transmission/thickness texture ignored: factor only");
            }

            // KHR_materials_clearcoat.
            if (aiMat->Get(AI_MATKEY_CLEARCOAT_FACTOR, floatVal) == AI_SUCCESS && floatVal > 0.0f)
            {
                matJson["clearcoat"] = floatVal;
                if (aiMat->Get(AI_MATKEY_CLEARCOAT_ROUGHNESS_FACTOR, floatVal) == AI_SUCCESS)
                    matJson["clearcoat_roughness"] = floatVal;
                if (aiMat->GetTextureCount(aiTextureType_CLEARCOAT) > 0)
                    Degrade("clearcoat textures ignored: factors only");
            }

            // KHR_materials_specular: F0 = min(F0(ior) x colour, 1) x factor; the engine's scalar weight takes factor x
            // colour luminance (no specular colour or map slots), above 1 for a colour that lifts F0. The source wins:
            // Assimp drops the extension when the factor is 0.
            Vec3 sc(1.0f);
            f32 specFactor = 1.0f;
            aiColor3D aiSpec(1.0f, 1.0f, 1.0f);
            bool hasSpecular = aiMat->Get(AI_MATKEY_SPECULAR_FACTOR, specFactor) == AI_SUCCESS;
            if (hasSpecular && aiMat->Get(AI_MATKEY_COLOR_SPECULAR, aiSpec) == AI_SUCCESS) sc = Vec3(aiSpec.r, aiSpec.g, aiSpec.b);
            if (const nlohmann::json* ext = ctx.Gltf.Extension(index, "KHR_materials_specular"))
            {
                hasSpecular = true;
                specFactor = JsonFloat(ext, "specularFactor", 1.0f);
                sc = JsonVec3(ext, "specularColorFactor", Vec3(1.0f));
            }
            if (hasSpecular)
            {
                // Double: in float the rounding differs between build configs, and the .mat with it.
                const f64 ior = matJson.value("ior", 1.5f), root = (ior - 1.0) / (ior + 1.0);
                const f64 lum = 0.2126 * sc.r + 0.7152 * sc.g + 0.0722 * sc.b;
                matJson["specular"] = static_cast<f32>(std::max(specFactor * std::min(lum, 1.0 / std::max(root * root, 1e-4)), 0.0));
                if (sc.r != sc.g || sc.g != sc.b)
                    Degrade("specular colour reduced to its luminance");
            }

            // glTF normalTexture.scale and occlusionTexture.strength (Assimp keys the strength "$tex.file.strength").
            if (aiMat->Get(AI_MATKEY_GLTF_TEXTURE_SCALE(aiTextureType_NORMALS, 0), floatVal) == AI_SUCCESS
                && floatVal != 1.0f)
                matJson["normal_scale"] = floatVal;
            if ((aiMat->Get("$tex.file.strength", aiTextureType_LIGHTMAP, 0, floatVal) == AI_SUCCESS
                 || aiMat->Get(AI_MATKEY_GLTF_TEXTURE_STRENGTH(aiTextureType_LIGHTMAP, 0), floatVal) == AI_SUCCESS)
                && floatVal != 1.0f)
                matJson["occlusion_strength"] = floatVal;
        }

        // glTF KHR_materials_sheen (Assimp surfaces sheenColorFactor / sheenRoughnessFactor). Keys match
        // Material::Deserialize; absent => inert, so a non-sheen model imports with the lobe off.
        aiColor3D sheenColor;
        if (aiMat->Get(AI_MATKEY_SHEEN_COLOR_FACTOR, sheenColor) == AI_SUCCESS)
            matJson["sheenColor"] = { sheenColor.r, sheenColor.g, sheenColor.b };
        if (aiMat->Get(AI_MATKEY_SHEEN_ROUGHNESS_FACTOR, floatVal) == AI_SUCCESS)
            matJson["sheenRoughness"] = floatVal;

        // Textures: resolve each Assimp slot to a UUID + source path, classify a TextureRole, then route
        // into the bounded material slots. Packed layouts (ORM alias, separate metal+rough bake) land here
        // so material.slang's fixed-swizzle decode always reads canonical channels with no shader change.
        matJson["textures"] = nlohmann::json::array();

        struct Resolved { UUID uuid = UUID::Invalid(); fs::path path; int uv = 0; };

        // Source sampler -> the texture's .meta (wrap_mode = U, wrap_mode_v, filters), stamped once and marked
        // sampler_imported so a later inspector edit survives reimport (RefreshMaterials re-stamps). A default
        // sampler writes nothing, so a plain texture's .meta and artifact stay untouched. Samplers live per image,
        // so an image the source samples two ways gets a copy per extra sampler (<stem>_s<key>, beside the model's
        // textures): the first reference keeps the original.
        auto StampSampler = [&](Resolved t, const SourceSampler& s) -> Resolved {
            if (!t.uuid.IsValid() || t.path.empty()) return t;
            auto [it, first] = ctx.SamplerByTexture.try_emplace(t.uuid, s.Key());
            if (!first)
            {
                if (it->second == s.Key()) return t;
                char tag[16];
                std::snprintf(tag, sizeof(tag), "_s%04x", s.Key());
                const fs::path variant = ctx.TextureDir / (t.path.stem().string() + tag + t.path.extension().string());
                std::error_code ec;
                if (!fs::exists(variant) || fs::last_write_time(variant, ec) < fs::last_write_time(t.path, ec))
                {
                    fs::create_directories(ctx.TextureDir, ec);
                    fs::copy_file(t.path, variant, fs::copy_options::overwrite_existing, ec);
                    if (ec) { Degrade("'" + t.path.filename().string() + "' sampled two ways; copy failed, first sampler kept"); return t; }
                }
                // The copy inherits the original's role (the original's .meta may carry a stamped one).
                MetaFile src(t.uuid);
                const bool hasSrcMeta = src.Load(t.path.string() + ".meta");
                Resolved v;
                v.uuid = AssetDatabase::GetOrCreateUUID(variant, AssetType::Texture);
                v.path = variant;
                v.uv   = t.uv;
                if (hasSrcMeta && src.GetTypeSettings().contains("role"))
                {
                    MetaFile vm(v.uuid);
                    vm.Load(variant.string() + ".meta");
                    if (!vm.GetTypeSettings().contains("role"))
                    {
                        vm.GetTypeSettings()["role"] = src.GetTypeSettings()["role"];
                        vm.Save(variant.string() + ".meta");
                    }
                }
                LH_LOG(Assets, info, "ModelImporter: '{0}' sampled two ways; second sampler on copy {1}",
                    t.path.filename().string(), variant.filename().string());
                ctx.SamplerByTexture.try_emplace(v.uuid, s.Key());
                t = v;
            }
            if (s.IsDefault()) return t;
            fs::path metaPath = t.path.string() + ".meta";
            MetaFile meta(t.uuid);
            meta.Load(metaPath);
            auto& ts = meta.GetTypeSettings();
            if (ts.value("sampler_imported", false) && !ctx.RefreshMaterials) return t;
            if (ts.value("wrap_mode", 0) == s.WrapU && ts.value("wrap_mode_v", ts.value("wrap_mode", 0)) == s.WrapV
                && ts.value("filter_min", 0) == s.MinFilter && ts.value("filter_mag", 0) == s.MagFilter
                && ts.value("sampler_imported", false))
                return t;
            ts["wrap_mode"]   = s.WrapU;
            ts["wrap_mode_v"] = s.WrapV;
            ts["filter_min"]  = s.MinFilter;
            ts["filter_mag"]  = s.MagFilter;
            ts["sampler_imported"] = true;
            meta.Save(metaPath);
            fs::path artifact = AssetDatabase::GetArtifactPath(t.uuid);
            if (fs::exists(artifact)) fs::remove(artifact);
            AssetManager::RequestReload(t.uuid);
            return t;
        };

        // The project file for a texture the source names. A file outside the project, or in a format the scan does not
        // register, would have a dead id on the next launch: it is adopted. One that cannot be (not decodable) must not
        // hide a usable copy, so the search goes on by its file name, then by its stem as a .png.
        auto Locate = [&](const std::string& named) -> ResolveResult {
            const fs::path file(named);
            for (const std::string& name : { named, file.filename().string(), file.stem().string() + ".png" })
            {
                ResolveResult r = ResolveTexturePath(ctx.SourcePath.parent_path(), name, &ctx.Index);
                if (r.ResolvedPath.empty()) return {};
                if (r.Strategy != "external" && FileSystem::ClassifyFileType(r.ResolvedPath) == AssetType::Texture) return r;
                const fs::path original = r.ResolvedPath;
                r.ResolvedPath = ctx.Adopter->Adopt(original);
                if (r.ResolvedPath.empty()) continue;
                LH_LOG(Assets, info, "ModelImporter: '{0}' {1}: using {2}", original.string(),
                    r.Strategy == "external" ? "is outside the project" : "is in a format the project scan does not register",
                    r.ResolvedPath.string());
                return r;
            }
            return {};
        };

        auto ResolveSlot = [&](aiTextureType aiType, MapType reportType) -> Resolved {
            if (aiMat->GetTextureCount(aiType) == 0) return {};
            aiString path;
            if (aiMat->GetTexture(aiType, 0, &path) != AI_SUCCESS) return {};
            std::string pathStr = path.C_Str();

            Resolved t;
            if (ctx.TexturePathToUUID.count(pathStr)) {
                t.uuid = ctx.TexturePathToUUID[pathStr];           // embedded ("*0", "*1", ...)
                t.path = AssetDatabase::GetMetadata(t.uuid).Path;
            }
            else {
                const ResolveResult r = Locate(pathStr);
                if (r.ResolvedPath.empty()) {
                    ctx.Report.Unresolved.push_back({ matName, matPath, pathStr, reportType });
                    return {};
                }
                t.uuid = AssetDatabase::GetOrCreateUUID(r.ResolvedPath, AssetType::Texture);
                t.path = r.ResolvedPath;
                if (r.Strategy == "fuzzy")
                    LH_LOG(Assets, warn, "ModelImporter: fuzzy-matched '{0}' -> '{1}' (verify binding)",
                        pathStr, r.ResolvedPath.filename().string());
                else if (r.Strategy != "direct" && r.Strategy != "external")
                    LH_LOG(Assets, info, "ModelImporter: Found texture via '{0}' strategy: {1} -> {2}",
                        r.Strategy, pathStr, r.ResolvedPath.filename().string());
            }
            // UV set from the DCC; the engine carries two (TexCoord0/1), so clamp >0 to 1.
            int uvChannel = 0;
            aiMat->Get(AI_MATKEY_UVWSRC(aiType, 0), uvChannel);
            t.uv = (uvChannel <= 0) ? 0 : 1;
            if (uvChannel > 1) Degrade("UV set " + std::to_string(uvChannel) + " read as set 1 (two sets supported)");

            aiUVTransform xf;
            if (aiMat->Get(AI_MATKEY_UVTRANSFORM(aiType, 0), xf) == AI_SUCCESS
                && (xf.mScaling.x != 1.0f || xf.mScaling.y != 1.0f || xf.mRotation != 0.0f
                    || xf.mTranslation.x != 0.0f || xf.mTranslation.y != 0.0f))
                Degrade("texture transform ignored (KHR_texture_transform unsupported)");
            return StampSampler(t, ReadSampler(aiMat, aiType));
        };

        auto AddNode = [&](MapType luthType, const Resolved& t) {
            if (!t.uuid.IsValid()) return;
            for (const auto& existing : matJson["textures"])       // one texture per canonical slot
                if (existing["type"].get<int>() == (int)luthType) return;
            nlohmann::json node;
            node["type"] = (int)luthType;
            node["uuid"] = t.uuid.ToString();
            node["uv"] = t.uv;
            node["useTexture"] = true;
            matJson["textures"].push_back(node);
        };

        // Stamp the inferred role into the texture's .meta unless auto-detect is off or a role is already
        // set. On a fresh stamp, drop any stale artifact so the next load reimports with the transform.
        auto StampRole = [&](const Resolved& t, TextureRole role) {
            if (!ctx.AutoDetectRoles || !t.uuid.IsValid() || t.path.empty()) return;
            fs::path metaPath = t.path.string() + ".meta";
            MetaFile meta(t.uuid);
            meta.Load(metaPath);
            auto& ts = meta.GetTypeSettings();
            if (ts.contains("role") && !ts.value("role_inferred", false)) return;   // never clobber a chosen role
            if (ts.contains("role") && ts["role"].get<int>() == (int)role) return;
            ts["role"] = (int)role;
            ts.erase("role_inferred");
            meta.Save(metaPath);
            fs::path artifact = AssetDatabase::GetArtifactPath(t.uuid);
            if (fs::exists(artifact)) fs::remove(artifact);
            // A texture already in use re-cooks with its new role and swaps in (no-op when nothing loaded it).
            AssetManager::RequestReload(t.uuid);
        };

        // Base color / normal / emissive: straight one-to-one routing.
        Resolved diffuse = ResolveSlot(aiTextureType_BASE_COLOR, MapType::Diffuse);
        if (!diffuse.uuid.IsValid()) diffuse = ResolveSlot(aiTextureType_DIFFUSE, MapType::Diffuse);
        StampRole(diffuse, TextureRole::Color);
        AddNode(MapType::Diffuse, diffuse);

        Resolved normal = ResolveSlot(aiTextureType_NORMALS, MapType::Normal);
        if (!normal.uuid.IsValid()) normal = ResolveSlot(aiTextureType_NORMAL_CAMERA, MapType::Normal);
        // OBJ stores bump/normal maps under HEIGHT (Assimp maps map_Bump/bump there). Last resort only, so a real tangent-space normal
        // always wins; InferNormalRole still picks GL vs DX by suffix.
        if (!normal.uuid.IsValid()) normal = ResolveSlot(aiTextureType_HEIGHT, MapType::Normal);
        StampRole(normal, InferNormalRole(normal.path));
        AddNode(MapType::Normal, normal);

        Resolved emissive = ResolveSlot(aiTextureType_EMISSIVE, MapType::Emissive);
        StampRole(emissive, TextureRole::Color);
        AddNode(MapType::Emissive, emissive);

        // Occlusion: a dedicated AO map; an ORM metalRough may also alias into this slot below.
        Resolved occlusion = ResolveSlot(aiTextureType_AMBIENT_OCCLUSION, MapType::Occlusion);
        if (!occlusion.uuid.IsValid()) occlusion = ResolveSlot(aiTextureType_LIGHTMAP, MapType::Occlusion);
        StampRole(occlusion, TextureRole::LinearData);
        AddNode(MapType::Occlusion, occlusion);

        // Metal-rough: the crux. glTF reports the combined map under METALNESS and/or DIFFUSE_ROUGHNESS
        // (same file). Separate single-channel files are baked into one packed map; an ORM pack aliases
        // into the occlusion slot too (its R channel feeds the occlusion read).
        {
            Resolved metal = ResolveSlot(aiTextureType_METALNESS, MapType::Metalness);
            Resolved rough = ResolveSlot(aiTextureType_DIFFUSE_ROUGHNESS, MapType::Metalness);
            bool sameFile = metal.uuid.IsValid() && rough.uuid.IsValid() && metal.uuid == rough.uuid;

            auto routeCombined = [&](const Resolved& mr) {
                StampRole(mr, InferMetalRoughRole(mr.path));
                AddNode(MapType::Metalness, mr);
                if (!occlusion.uuid.IsValid() && IsOrmStem(mr.path))
                    AddNode(MapType::Occlusion, mr);
            };

            if (metal.uuid.IsValid() && (sameFile || !rough.uuid.IsValid()))
                routeCombined(metal);
            else if (rough.uuid.IsValid() && !metal.uuid.IsValid())
                routeCombined(rough);
            else if (metal.uuid.IsValid() && rough.uuid.IsValid())  // separate files -> bake one packed map
            {
                UUID baked = TextureBaker::BakeMetalRough(ctx.TextureDir, matName,
                                                          rough.path, rough.uuid, metal.path, metal.uuid);
                if (baked.IsValid()) {
                    Resolved t; t.uuid = baked; t.uv = rough.uv;
                    AddNode(MapType::Metalness, t);
                }
                else {
                    StampRole(rough, TextureRole::LinearData);
                    AddNode(MapType::Metalness, rough);
                    LH_LOG(Assets, warn, "ModelImporter: '{0}' metal+rough bake failed; routed roughness only", matName);
                    ctx.Report.Degraded.push_back({ matName, matPath,
                        "separate metal+rough bake failed: roughness routed, metallic from factor" });
                }
            }
        }

        bool hasMetalRough = false;
        for (const auto& t : matJson["textures"])
            if (t["type"].get<int>() == (int)MapType::Metalness) { hasMetalRough = true; break; }

        // The factors multiply the map (glTF). A glTF map keeps the source factors; a map from any other format, or
        // one baked from separate files, already holds the whole value, so its factors are 1 (also set after the
        // convention auto-bind below, which can add one).
        auto MapCarriesValue = [&]() { matJson["metalness"] = 1.0f; matJson["roughness"] = 1.0f; };

        // The same for a base colour map. glTF multiplies. FBX and Collada connect the map in the colour's place, so
        // the colour the file still carries (often black) is stale. An OBJ multiplies too, but exporters that write a
        // map also write Kd 0, which can only mean "see the map".
        const bool isObj = StemLower(fs::path(ctx.SourcePath.extension().string().substr(1))) == "obj";
        auto mapReplacesColor = [&](bool hasMap, const aiColor4D& c) {
            return hasMap && !gltf && (!isObj || (c.r <= 0.0f && c.g <= 0.0f && c.b <= 0.0f));
        };
        {
            aiColor4D dc(0.0f, 0.0f, 0.0f, 1.0f);
            aiMat->Get(AI_MATKEY_COLOR_DIFFUSE, dc);
            if (mapReplacesColor(diffuse.uuid.IsValid(), dc))
                matJson["color"] = { 1.0f, 1.0f, 1.0f, translucentOpacity ? opacity : 1.0f };
        }

        // Spec-gloss workflow, converted to metal-rough (+ baseColor) so the decode reads canonical channels. Only
        // for glTF KHR_materials_pbrSpecularGlossiness (Assimp sets the glossiness factor for it alone) or a map
        // named as gloss: any other specular map is a specular level or colour, and folding it into the base colour
        // would darken the albedo. Lossy by nature; see history.
        float glossFactor = 1.0f;
        const bool khrSpecGloss = gltf && aiMat->Get(AI_MATKEY_GLOSSINESS_FACTOR, glossFactor) == AI_SUCCESS;
        const bool hasSpecMap = aiMat->GetTextureCount(aiTextureType_SPECULAR) > 0;

        if (khrSpecGloss && !hasMetalRough && !hasSpecMap)
        {
            // Factor-only spec-gloss: the same solve on the constants (a diffuse map, if any, still multiplies).
            TextureBaker::SpecGlossInputs sgIn;
            aiColor4D dc;
            if (aiMat->Get(AI_MATKEY_COLOR_DIFFUSE, dc) == AI_SUCCESS) {
                sgIn.diffuseFactor[0] = dc.r; sgIn.diffuseFactor[1] = dc.g;
                sgIn.diffuseFactor[2] = dc.b; sgIn.diffuseFactor[3] = dc.a;
            }
            aiColor3D sc;
            if (aiMat->Get(AI_MATKEY_COLOR_SPECULAR, sc) == AI_SUCCESS) {
                sgIn.specularFactor[0] = sc.r; sgIn.specularFactor[1] = sc.g; sgIn.specularFactor[2] = sc.b;
            }
            sgIn.glossinessFactor = glossFactor;
            float base[4], metal = 0.0f, rough = 1.0f;
            TextureBaker::SolveSpecGlossFactors(sgIn, base, metal, rough);
            matJson["color"]     = { base[0], base[1], base[2], base[3] };
            matJson["metalness"] = metal;
            matJson["roughness"] = rough;
        }

        if (!hasMetalRough && hasSpecMap)
        {
            Resolved spec = ResolveSlot(aiTextureType_SPECULAR, MapType::Metalness);
            const bool specGloss = khrSpecGloss || (!gltf && StemHasAny(StemLower(spec.path), { "gloss" }));
            if (spec.uuid.IsValid() && !specGloss)
                Degrade(gltf ? "KHR_materials_specular texture ignored: scalar specular only"
                             : "specular map '" + spec.path.filename().string() + "' not used: no specular-map slot");
            else if (spec.uuid.IsValid())
            {
                TextureBaker::SpecGlossInputs sgIn;
                sgIn.specGlossSrc = spec.path; sgIn.specGlossUuid = spec.uuid;
                if (diffuse.uuid.IsValid()) { sgIn.diffuseSrc = diffuse.path; sgIn.diffuseUuid = diffuse.uuid; }

                aiColor4D dc;
                if (aiMat->Get(AI_MATKEY_COLOR_DIFFUSE, dc) == AI_SUCCESS && !mapReplacesColor(diffuse.uuid.IsValid(), dc)) {
                    sgIn.diffuseFactor[0] = dc.r; sgIn.diffuseFactor[1] = dc.g;
                    sgIn.diffuseFactor[2] = dc.b; sgIn.diffuseFactor[3] = dc.a;
                }
                aiColor3D sc;
                if (aiMat->Get(AI_MATKEY_COLOR_SPECULAR, sc) == AI_SUCCESS) {
                    sgIn.specularFactor[0] = sc.r; sgIn.specularFactor[1] = sc.g; sgIn.specularFactor[2] = sc.b;
                }
                aiMat->Get(AI_MATKEY_GLOSSINESS_FACTOR, sgIn.glossinessFactor);

                TextureBaker::SpecGlossResult res =
                    TextureBaker::BakeSpecGlossToMetalRough(ctx.TextureDir, matName, sgIn);
                if (res.metalRough.IsValid())
                {
                    Resolved mr; mr.uuid = res.metalRough; mr.uv = spec.uv;
                    AddNode(MapType::Metalness, mr);
                    MapCarriesValue();   // the bake folded the factors in

                    if (res.baseColor.IsValid())
                    {
                        // The converted baseColor folds the diffuse factor in, so swap the raw diffuse node
                        // for it and neutralize the scalar color (the decode multiplies color * baseColor).
                        auto& arr = matJson["textures"];
                        for (auto it = arr.begin(); it != arr.end(); ++it)
                            if ((*it)["type"].get<int>() == (int)MapType::Diffuse) { arr.erase(it); break; }
                        Resolved bc; bc.uuid = res.baseColor; bc.uv = diffuse.uv;
                        AddNode(MapType::Diffuse, bc);
                        matJson["color"] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    }
                    LH_LOG(Assets, info, "ModelImporter: '{0}' converted spec-gloss to metal-rough", matName);
                }
                else
                {
                    matJson["roughness"] = 1.0f - glossFactor;
                    LH_LOG(Assets, warn, "ModelImporter: '{0}' spec-gloss bake failed; roughness from gloss factor", matName);
                    ctx.Report.Degraded.push_back({ matName, matPath,
                        "spec-gloss bake failed: roughness from factor, metallic from factor" });
                }
            }
        }

        // Convention auto-bind: a material the DCC exported with NO texture bindings (common in FBX that ship only material slots) leaves
        // matJson["textures"] empty. Pair it with on-disk textures whose name carries the material's name plus a role suffix
        // (T_<Name>_<suffix>), routed through the same slots, roles, and baker as the Assimp path. Never for glTF, whose bindings are
        // explicit (an untextured glTF material is untextured on purpose), and the model's name only stands in for the material's when
        // the model has a single material. Fires only when nothing was bound, and every binding is reported.
        if (ctx.ConventionAutoBind && !gltf && matJson["textures"].empty() && !ctx.Index.Empty())
        {
            std::string nameLower = matName;
            std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const std::string modelStem = (ctx.Scene->mNumMaterials == 1) ? ctx.SourcePath.stem().string() : std::string();
            fs::path modelDir = ctx.SourcePath.parent_path();

            auto conv = [&](std::initializer_list<const char*> sufs) -> Resolved {
                std::string matched;
                fs::path p = ctx.Index.FindByConvention(nameLower, modelStem, sufs, modelDir, matched);
                if (!p.empty() && FileSystem::ClassifyFileType(p) != AssetType::Texture) p = ctx.Adopter->Adopt(p);
                Resolved t;
                if (!p.empty()) {
                    t.uuid = AssetDatabase::GetOrCreateUUID(p, AssetType::Texture);
                    t.path = p;
                }
                return t;
            };

            Resolved d = conv({ "bc","basecolor","albedo","diffuse","diff","d","col","color" });
            StampRole(d, TextureRole::Color);        AddNode(MapType::Diffuse, d);
            if (d.uuid.IsValid()) matJson["color"] = { 1.0f, 1.0f, 1.0f, translucentOpacity ? opacity : 1.0f };
            Resolved n = conv({ "n","nrm","normal","norm","nml" });
            StampRole(n, InferNormalRole(n.path));   AddNode(MapType::Normal, n);
            Resolved o = conv({ "ao","occ","occlusion" });
            StampRole(o, TextureRole::LinearData);   AddNode(MapType::Occlusion, o);
            Resolved em = conv({ "e","emissive","emission","emis","glow" });
            StampRole(em, TextureRole::Color);       AddNode(MapType::Emissive, em);

            // Metal-rough: a packed ORM/MR wins; else pack separate rough + metal (same bake as Assimp).
            Resolved orm = conv({ "orm","arm","rma","mr","metalrough","metallicroughness" });
            if (orm.uuid.IsValid()) {
                StampRole(orm, InferMetalRoughRole(orm.path));
                AddNode(MapType::Metalness, orm);
                if (!o.uuid.IsValid() && IsOrmStem(orm.path)) AddNode(MapType::Occlusion, orm);
            } else {
                Resolved rough = conv({ "r","rough","roughness","rgh" });
                Resolved metal = conv({ "m","metal","metallic","met" });
                if (rough.uuid.IsValid() && metal.uuid.IsValid()) {
                    UUID baked = TextureBaker::BakeMetalRough(ctx.TextureDir, matName,
                                                              rough.path, rough.uuid, metal.path, metal.uuid);
                    if (baked.IsValid()) { Resolved t; t.uuid = baked; AddNode(MapType::Metalness, t); }
                    else { StampRole(rough, TextureRole::LinearData); AddNode(MapType::Metalness, rough); }
                } else if (rough.uuid.IsValid()) {
                    StampRole(rough, TextureRole::LinearData); AddNode(MapType::Metalness, rough);
                } else if (metal.uuid.IsValid()) {
                    StampRole(metal, TextureRole::LinearData); AddNode(MapType::Metalness, metal);
                }
            }

            if (!matJson["textures"].empty())
            {
                LH_LOG(Assets, warn, "ModelImporter: '{0}' auto-bound {1} texture(s) by naming convention (verify)",
                    matName, matJson["textures"].size());
                for (const auto& node : matJson["textures"])
                {
                    const UUID id = UUID::FromString(node["uuid"].get<std::string>());
                    const fs::path p = AssetDatabase::GetMetadata(id).Path;
                    LH_LOG(Assets, info, "ModelImporter:   '{0}' <- {1}", matName, p.filename().string());
                    ctx.Report.AutoBound.push_back({ matName, matPath, p, (MapType)node["type"].get<int>() });
                }
            }
        }

        if (!gltf)
            for (const auto& t : matJson["textures"])
                if (t["type"].get<int>() == (int)MapType::Metalness) { MapCarriesValue(); break; }

        // Emissive factor -> the direct "emissive" key (rgb factor, a strength), NOT the dead u_*
        // uniform channel. glTF multiplies: a texture without a factor (default 0) emits nothing. Other formats
        // connect the map in the colour's place, so a resolved emissive texture alone emits at full.
        {
            aiColor3D emissive(0.0f, 0.0f, 0.0f);
            bool srcFactor = aiMat->Get(AI_MATKEY_COLOR_EMISSIVE, emissive) == AI_SUCCESS
                          && (emissive.r > 0.0f || emissive.g > 0.0f || emissive.b > 0.0f);
            bool hasEmissiveNode = false;
            for (const auto& t : matJson["textures"])
                if (t["type"].get<int>() == (int)MapType::Emissive) { hasEmissiveNode = true; break; }
            // Source emission is unitless (glTF's emissive_strength included): 1 maps to display white at the
            // reference exposure, the same convention the v1 -> v2 conversion uses. see PhotometricUnits.h
            float strength = 1.0f;
            aiMat->Get(AI_MATKEY_EMISSIVE_INTENSITY, strength);
            if (const nlohmann::json* ext = ctx.Gltf.Extension(index, "KHR_materials_emissive_strength"))
                strength = JsonFloat(ext, "emissiveStrength", 1.0f);   // Assimp reads a missing one as 0
            strength *= Units::kLegacyUnitScale;
            if (srcFactor && !gltf) {   // display-referred like the diffuse colour above
                emissive.r = Image::SrgbToLinear(emissive.r);
                emissive.g = Image::SrgbToLinear(emissive.g);
                emissive.b = Image::SrgbToLinear(emissive.b);
            }
            if (srcFactor)
                matJson["emissive"] = { emissive.r, emissive.g, emissive.b, strength };
            else if (hasEmissiveNode)
            {
                const f32 factor = gltf ? 0.0f : 1.0f;   // written out: the loader lights a textured .mat without the key
                matJson["emissive"] = { factor, factor, factor, strength };
            }
        }

        if (!fs::exists(ctx.MaterialDir)) fs::create_directories(ctx.MaterialDir);
        
        if (!FileSystem::WriteTextAtomic(matPath, matJson.dump(4)))
        {
            ++ctx.Report.Deferred;   // owed: the old file, if any, stays, and the next load imports the model again
            return onDisk ? existingUUID : UUID::Invalid();
        }

        // Refresh kept the original UUID + .meta so every reference stays valid; only the content was rewritten.
        // A genuinely new material mints its UUID + meta here.
        if (existingUUID.IsValid()) {
            AssetDatabase::RegisterAsset(matPath, existingUUID, AssetType::Material);
            return existingUUID;
        }
        return AssetDatabase::GetOrCreateUUID(matPath, AssetType::Material, derived);
    }

    bool ModelImporter::Import(const std::filesystem::path& source, const std::filesystem::path& destination)
    {
        LH_PROFILE_FUNCTION();

        // Load import settings from .meta file
        ModelImportSettings settings;
        {
            fs::path metaPath = source.string() + ".meta";
            MetaFile meta(UUID{});
            if (meta.Load(metaPath))
                settings = ModelImportSettings::FromJson(meta.GetTypeSettings());
        }

        ImportContext ctx;
        ctx.SourcePath = source;
        ctx.TextureDir = source.parent_path() / (source.stem().string() + "_Textures");
        ctx.MaterialDir = source.parent_path() / (source.stem().string() + "_Materials");
        ctx.AutoDetectRoles = settings.AutoDetectTextureRoles;
        ctx.ConventionAutoBind = settings.ConventionAutoBind;
        ctx.RefreshMaterials = settings.RefreshMaterialsOnReimport;
        ctx.Report.ModelPath = source;

        Assimp::Importer importer;
        importer.SetPropertyBool(AI_CONFIG_IMPORT_FBX_PRESERVE_PIVOTS, false);

        // Build Assimp post-process flags from settings
        u32 flags = aiProcess_Triangulate | aiProcess_FlipUVs
            | aiProcess_JoinIdenticalVertices | aiProcess_LimitBoneWeights;
        if (settings.RecalculateNormals)
        {
            // Force smooth regeneration: Gen*Normals / CalcTangentSpace both SKIP meshes that already carry the
            // attribute, so strip the source's baked normals AND tangents first. GenSmoothNormals then averages
            // face normals by position (not shared index, so split meshes smooth), keeping edges above the angle
            // hard; CalcTangentSpace (added below) rebuilds tangents from the fresh smooth normals.
            importer.SetPropertyInteger(AI_CONFIG_PP_RVC_FLAGS,
                                        aiComponent_NORMALS | aiComponent_TANGENTS_AND_BITANGENTS);
            importer.SetPropertyFloat(AI_CONFIG_PP_GSN_MAX_SMOOTHING_ANGLE, 60.0f);
            flags |= aiProcess_RemoveComponent | aiProcess_GenSmoothNormals;
        }
        else if (settings.ImportNormals) flags |= aiProcess_GenSmoothNormals;
        flags |= aiProcess_CalcTangentSpace;   // always: the vertex format now carries tangent.w (handedness sign)
        if (settings.OptimizeMesh)   flags |= aiProcess_OptimizeMeshes;

        const aiScene* scene;
        {
            LH_PROFILE_SCOPE("ParseScene");
            scene = importer.ReadFile(source.string(), flags);
        }

        if (!scene || scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode) {
            LH_LOG(Assets, error, "ModelImporter: Failed to load model {0} : {1}", source.string(), importer.GetErrorString());
            SpinLockGuard lock(s_ReportLock);
            PublishReport(ctx.Report);   // publish (empty) so a parse failure clears any stale report
            return false;
        }

        ctx.Scene = scene;
        if (IsGltfSource(source))
        {
            ctx.Gltf = GltfSource::Load(source, scene);
            for (const std::string& ext : ctx.Gltf.UnsupportedFileExtensions())
            {
                const std::string reason = "uses " + ext + ", which is not imported";
                LH_LOG(Assets, warn, "ModelImporter: '{0}' {1}", source.filename().string(), reason);
                ctx.Report.Degraded.push_back({ source.stem().string(), source, reason });
            }
        }

        ProcessTextures(ctx);

        // Build the project-wide texture index once (after embedded extraction, before materials resolve).
        ctx.Index.Build(source.parent_path());
        ctx.Adopter.emplace(ctx.TextureDir, &ctx.Index);

        {
            LH_PROFILE_SCOPE("ProcessMaterials");
            ctx.MaterialUUIDs.resize(scene->mNumMaterials);
            for (unsigned int i = 0; i < scene->mNumMaterials; i++) {
                ctx.MaterialUUIDs[i] = ProcessMaterial(ctx, scene->mMaterials[i], i);
            }
        }

        // Ids the materials name and no asset has: a kept .mat is never re-resolved, so nothing above saw them.
        for (const UUID& id : ctx.MaterialUUIDs)
        {
            const fs::path matPath = AssetDatabase::GetMetadata(id).Path;
            std::ifstream in(matPath);
            const nlohmann::json mat = nlohmann::json::parse(in, nullptr, /*allow_exceptions*/ false);
            if (!mat.is_object() || !mat.contains("textures") || !mat["textures"].is_array()) continue;
            for (const auto& t : mat["textures"])
            {
                const UUID tex = UUID::FromString(t.value("uuid", std::string()));
                if (!tex.IsValid() || AssetDatabase::Exists(tex)) continue;
                ctx.Report.Unresolved.push_back({ matPath.stem().string(), matPath, "missing asset " + tex.ToString(),
                                                  (MapType)t.value("type", 0), tex });
            }
        }

        if (ctx.Report.Deferred > 0)
        {
            // Still owed: without a saved key the next load imports the model again.
            AssetDatabase::ForgetArtifactKey(AssetDatabase::GetUUID(source));
            if (AssetDatabase::SourcesReadOnly())
                LH_LOG(Assets, warn, "ModelImporter: '{}' needs {} file(s) written, but the sources are read-only in this"
                    " run. Open the project in the editor, or run LuthShot once with --import.",
                    source.filename().string(), ctx.Report.Deferred);
            else
                LH_LOG(Assets, error, "ModelImporter: {} material file(s) of '{}' could not be written (open in another"
                    " program?). The next project load imports the model again.",
                    ctx.Report.Deferred, source.filename().string());
        }
        if (ctx.Report.HasUnresolved()) {
            LH_LOG(Assets, warn, "ModelImporter: {} texture(s) could not be resolved for '{}'."
                " Use the Texture Remap dialog to assign them.",
                ctx.Report.Unresolved.size(), source.filename().string());
        }

        // Publish this import's report to the single editor-visible slot. Concurrent imports each fill their own ctx.Report, so this lock
        // only serializes the final swap (last import to finish wins).
        {
            SpinLockGuard lock(s_ReportLock);
            PublishReport(ctx.Report);
        }

        // Extract skeleton if the model has bones
        ModelAssetData modelData;
        Mat4 axisCorrection = AxisCorrectionMatrix(scene);

        // Apply scale factor to axis correction
        if (std::abs(settings.ScaleFactor - 1.0f) > 1e-4f)
            axisCorrection = Math::Scale(axisCorrection, Vec3(settings.ScaleFactor));

        bool isSkinned = SceneHasBones(scene);
        modelData.IsSkinned = isSkinned;

        if (isSkinned) {
            // Mesh-space correction captures DCC-baked rotations on mesh nodes that mOffsetMatrix (mesh-local space) misses.
            Mat4 meshSpaceCorrection(1.0f);
            using Mode = ModelImportSettings::MeshTransformMode;
            if (settings.SkinMeshTransform == Mode::Bake) {
                meshSpaceCorrection = ComputeMeshSpaceCorrection(scene);
            } else if (settings.SkinMeshTransform == Mode::Auto) {
                Mat4 candidate = ComputeMeshSpaceCorrection(scene);
                if (!IsNearIdentity(candidate))
                    meshSpaceCorrection = candidate;
            }
            // Mode::Identity leaves it as mat4(1.0f) (legacy behavior)

            ExtractSkeleton(scene, modelData.SkeletonData, axisCorrection, meshSpaceCorrection);
            RecomputeInverseBindPoses(modelData.SkeletonData);

            std::vector<AnimationClip> extractedClips;
            ExtractAnimationClips(scene, modelData.SkeletonData, extractedClips);

            if (settings.ExtractClipsAsSeparateAssets && !extractedClips.empty())
            {
                fs::path animDir = source.parent_path() / (source.stem().string() + "_Animations");
                if (!AssetDatabase::SourcesReadOnly() && !fs::exists(animDir))
                    fs::create_directories(animDir);

                std::unordered_set<std::string> usedNames;
                modelData.AnimationClipUUIDs.reserve(extractedClips.size());

                u32 deferredClips = 0;
                for (const auto& clip : extractedClips)
                {
                    std::string clipName = clip.Name.empty() ? "Animation" : clip.Name;
                    std::replace(clipName.begin(), clipName.end(), ':',  '_');
                    std::replace(clipName.begin(), clipName.end(), '/',  '_');
                    std::replace(clipName.begin(), clipName.end(), '\\', '_');
                    std::replace(clipName.begin(), clipName.end(), '|',  '_');
                    std::replace(clipName.begin(), clipName.end(), '?',  '_');
                    std::replace(clipName.begin(), clipName.end(), '*',  '_');
                    std::replace(clipName.begin(), clipName.end(), '<',  '_');
                    std::replace(clipName.begin(), clipName.end(), '>',  '_');
                    std::replace(clipName.begin(), clipName.end(), '"',  '_');

                    // Uniquify within this import: duplicate clip names from a single FBX are rare but
                    // uniqueness is required for stable .anim file paths.
                    std::string finalName = clipName;
                    int counter = 1;
                    while (usedNames.count(finalName)) {
                        finalName = clipName + "_" + std::to_string(counter++);
                    }
                    usedNames.insert(finalName);

                    fs::path clipPath = animDir / (finalName + ".anim");

                    AnimationAssetData animData;
                    animData.Clip = clip;
                    if (AssetDatabase::SourcesReadOnly())
                    {
                        // Cooked beside the artifact to compare: a clip the source has moved past is owed too.
                        const fs::path fresh = destination.string() + ".clip";
                        const bool current = AssetSerializer::SerializeAnimation(fresh, animData)
                                          && FileSystem::SameContent(fresh, clipPath);
                        std::error_code ec;
                        fs::remove(fresh, ec);
                        if (!current) ++deferredClips;
                        if (!fs::exists(clipPath, ec)) continue;
                    }
                    else if (!AssetSerializer::SerializeAnimation(clipPath, animData)) {
                        LH_LOG(Assets, warn, "ModelImporter: Failed to write clip '{}'", clipPath.string());
                        continue;
                    }

                    // Get-or-create UUID; keep the existing one across re-imports so scene references stay stable when only the FBX changed.
                    // A first import derives it from the model's UUID and the clip name, so two fresh imports of
                    // the same model (a new clone, a cleared cache) agree on every clip's identity.
                    const UUID clipUUID = AssetDatabase::GetOrCreateUUID(clipPath, AssetType::Animation,
                                                                         DerivedUUID(source, finalName));

                    modelData.AnimationClipUUIDs.push_back(clipUUID);
                }
                if (deferredClips > 0)
                {
                    LH_LOG(Assets, warn, "ModelImporter: '{}': {} animation clip(s) missing or out of date, and the "
                           "sources are read-only in this run", source.filename().string(), deferredClips);
                    AssetDatabase::ForgetArtifactKey(AssetDatabase::GetUUID(source));
                    ctx.Report.Deferred += deferredClips;
                    SpinLockGuard lock(s_ReportLock);
                    s_LastImportReport.Deferred = ctx.Report.Deferred;
                }
            }
        }

        // Process geometry: skinned keeps the baked/flattened path (verts in skeleton space, bone-driven);
        // static reconstructs the node graph with un-baked meshes + cameras + lights.
        {
            LH_PROFILE_SCOPE("ProcessGeometry");
            if (isSkinned)
                ProcessNode(scene->mRootNode, scene, axisCorrection, Mat4(1.0f), modelData.Meshes, isSkinned, modelData.SkeletonData);
            else
                BuildStaticSceneGraph(scene, axisCorrection, settings.ImportCameras, settings.ImportLights,
                                      IsGltfSource(source), modelData);
        }

        // Wind-deformable opt-in applies to STATIC meshes only (skinned meshes deform via skinning).
        if (settings.MarkDeformable)
            for (auto& m : modelData.Meshes)
                if (!m.IsSkinned) m.IsDeformable = true;

        // After the deformable flag: deformable meshes keep LOD 0 (their BLAS is refit, not swapped).
        {
            LH_PROFILE_SCOPE("CookGeometry");
            u64 tris0 = 0, trisLod = 0; u32 withLods = 0;
            for (auto& m : modelData.Meshes)
            {
                GeometryCook::Cook(m);
                tris0 += m.Indices.size() / 3;
                trisLod += m.LodIndices.size() / 3;
                withLods += m.Lods.size() > 1 ? 1u : 0u;
            }
            LH_LOG(Assets, info, "GeometryCook: '{}' {} meshes, {} with LODs, {} tris at LOD 0, {} in coarser LODs",
                   source.filename().string(), modelData.Meshes.size(), withLods, tris0, trisLod);
        }

        modelData.Materials = ctx.MaterialUUIDs;

        {
            LH_PROFILE_SCOPE("SerializeModel");
            return AssetSerializer::SerializeModel(destination, modelData);
        }
    }
}