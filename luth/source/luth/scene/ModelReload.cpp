#include "luthpch.h"
#include "luth/scene/ModelReload.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"

#include <map>
#include <set>
#include <unordered_map>

namespace Luth::ModelReload
{
    using namespace Component;

    namespace
    {
        std::vector<std::string> MeshNames(const Model& m)
        {
            std::vector<std::string> names;
            for (const auto& info : m.GetCachedModelInfo().Meshes) names.push_back(info.Name);
            return names;
        }

        // A mesh's identity across a reload: its name and its rank among meshes of that name.
        std::vector<std::string> MeshKeys(const std::vector<std::string>& names)
        {
            std::unordered_map<std::string, u32> rank;
            std::vector<std::string> keys;
            for (const auto& n : names) keys.push_back(n + "#" + std::to_string(rank[n]++));
            return keys;
        }

        UUID DefaultMaterial(const Model& m, u32 mesh)
        {
            const auto& meshes = m.GetCachedModelInfo().Meshes;
            const auto& materials = m.GetMaterials();
            if (mesh >= meshes.size()) return UUID::Invalid();
            const u32 slot = meshes[mesh].MaterialIndex;
            return slot < materials.size() ? materials[slot] : UUID::Invalid();
        }

        // The content-less single-child root Scene::InstantiateModel folds away (no entity stands for it).
        i32 SkippedRoot(const std::vector<ModelNode>& nodes)
        {
            if (nodes.empty()) return -1;
            const ModelNode& root = nodes[0];
            if (!root.MeshIndices.empty() || root.CameraIndex >= 0 || root.LightIndex >= 0) return -1;
            i32 children = 0;
            for (const auto& n : nodes) if (n.ParentIndex == 0) ++children;
            return children == 1 ? 0 : -1;
        }

        std::string NodeName(const ModelNode& n) { return n.Name.empty() ? "Node" : n.Name; }

        // The node tree as InstantiateModel builds it. Per node: its parent among instantiated nodes (-1 at the
        // top), its rank among same-named sibling nodes, and its path from the top (names with ranks, so
        // same-named siblings stay apart). Every (node path, mesh key) pair, so a reload can tell which placements
        // are new.
        struct Tree
        {
            i32 skipped = -1;
            std::vector<i32> parent;
            std::vector<u32> rank;
            std::vector<std::string> path;
            std::vector<std::vector<i32>> children;
            std::set<std::string> placements;   // path + "|" + mesh key
        };

        Tree BuildTree(const Model& m, const std::vector<std::string>& meshKeys)
        {
            Tree t;
            const auto& nodes = m.GetNodes();
            t.skipped = SkippedRoot(nodes);
            t.parent.assign(nodes.size(), -1);
            t.rank.assign(nodes.size(), 0);
            t.path.assign(nodes.size(), {});
            t.children.assign(nodes.size(), {});
            std::map<std::pair<i32, std::string>, u32> seen;   // (parent, name) -> siblings so far
            for (size_t i = 0; i < nodes.size(); ++i)   // topological: a parent precedes its children
            {
                if ((i32)i == t.skipped) continue;
                const i32 p = nodes[i].ParentIndex;
                t.parent[i] = (p >= 0 && p != t.skipped) ? p : -1;
                if (t.parent[i] >= 0) t.children[t.parent[i]].push_back((i32)i);
                t.rank[i] = seen[{ t.parent[i], NodeName(nodes[i]) }]++;
                t.path[i] = (t.parent[i] >= 0 ? t.path[t.parent[i]] + "/" : std::string())
                          + NodeName(nodes[i]) + "#" + std::to_string(t.rank[i]);
                for (u32 mi : nodes[i].MeshIndices)
                    if (mi < meshKeys.size()) t.placements.insert(t.path[i] + "|" + meshKeys[mi]);
            }
            return t;
        }

        std::string TagOf(Entity e)
        {
            return e && e.HasComponent<Tag>() ? e.GetComponent<Tag>().Value : std::string();
        }

        bool IsEmptied(Entity e, UUID modelId)
        {
            if (!e || !e.HasComponent<MeshRenderer>()) return false;
            const auto& mr = e.GetComponent<MeshRenderer>();
            return mr.ModelUUID == modelId && mr.MeshIndex == k_NoMesh;
        }

        bool HoldsEmptied(Entity e, UUID modelId)
        {
            if (IsEmptied(e, modelId)) return true;
            for (Entity c : e.GetChildren()) if (HoldsEmptied(c, modelId)) return true;
            return false;
        }

        // A mesh child InstantiateModel made for a node with several meshes (named after the mesh, no children of
        // its own), as opposed to a child node's entity.
        bool IsMeshChild(Entity c, UUID modelId, const ModelNode& node, const std::vector<std::string>& meshNames)
        {
            if (node.MeshIndices.size() == 1 || !c.HasComponent<MeshRenderer>() || !c.GetChildren().empty())
                return false;
            if (c.GetComponent<MeshRenderer>().ModelUUID != modelId) return false;
            for (u32 mi : node.MeshIndices)
                if (mi < meshNames.size() && meshNames[mi] == TagOf(c)) return true;
            return false;
        }

        // One instance of the model in the scene: its top entity, and the entity standing for each node path.
        struct Instance
        {
            Entity root;
            std::unordered_map<std::string, Entity> byPath;
            std::set<entt::entity> mapped;
        };

        // Maps every node of the previous tree below `node` to the entity standing for it: the k-th child of that
        // name, mesh children left out.
        void MapSubtree(Instance& in, const Tree& t, const Model& m, const std::vector<std::string>& meshNames,
                        UUID modelId, i32 node, Entity e)
        {
            const auto& nodes = m.GetNodes();
            in.byPath.emplace(t.path[node], e);
            in.mapped.insert(entt::entity(e));
            for (i32 c : t.children[node])
            {
                u32 k = t.rank[c];
                for (Entity ce : e.GetChildren())
                {
                    if (TagOf(ce) != NodeName(nodes[c])) continue;
                    if (IsMeshChild(ce, modelId, nodes[node], meshNames)) continue;
                    if (k-- == 0) { MapSubtree(in, t, m, meshNames, modelId, c, ce); break; }
                }
            }
        }

        void SetMesh(MeshRenderer& mr, UUID modelId, const Model& next, u32 mesh)
        {
            mr.ModelUUID    = modelId;
            mr.MeshIndex    = mesh;
            mr.isSkinned    = next.IsSkinned();
            mr.MaterialUUID = DefaultMaterial(next, mesh);
            if (mr.MaterialUUID.IsValid()) AssetManager::LoadAsync(mr.MaterialUUID);
        }

        // Puts mesh `mesh` on the child of `parent` named for it if an earlier reload emptied one (the mesh came
        // back), else on a new child named as InstantiateModel names mesh children.
        void AddMeshChild(Scene& scene, Entity parent, UUID modelId, const Model& next, u32 mesh,
                          const std::string& name)
        {
            for (Entity c : parent.GetChildren())
                if (TagOf(c) == name && IsEmptied(c, modelId))
                {
                    SetMesh(c.GetComponent<MeshRenderer>(), modelId, next, mesh);
                    return;
                }
            Entity child = scene.CreateEntity(name);
            child.SetParent(parent);
            SetMesh(child.AddComponent<MeshRenderer>(), modelId, next, mesh);
        }

        // Local TRS of a new node's entity, folding in the skipped root as InstantiateModel does.
        void PlaceNode(Entity e, const std::vector<ModelNode>& nodes, i32 node, i32 skipped)
        {
            const ModelNode& n = nodes[node];
            auto& t = e.GetComponent<Transform>();
            if (skipped >= 0 && n.ParentIndex == skipped)
            {
                auto local = [](const ModelNode& m) {
                    return Math::Translate(Mat4(1.0f), m.Translation) * Math::ToMat4(m.Rotation)
                         * Math::Scale(Mat4(1.0f), m.Scale);
                };
                Quat q;
                DecomposeTransform(local(nodes[skipped]) * local(n), t.Position, q, t.Scale);
                t.Rotation = Math::Degrees(Math::EulerAngles(q));
            }
            else
            {
                t.Position = n.Translation;
                t.Rotation = Math::Degrees(Math::EulerAngles(n.Rotation));
                t.Scale    = n.Scale;
            }
            t.IsDirty = true;
        }

        Entity HierarchyTop(Entity e)
        {
            while (Entity p = e.GetParent()) e = p;
            return e;
        }
    }

    std::vector<i32> MapMeshes(const std::vector<std::string>& prev, const std::vector<std::string>& next)
    {
        std::unordered_map<std::string, i32> slots;   // mesh key -> next index
        const auto nextKeys = MeshKeys(next);
        for (size_t j = 0; j < nextKeys.size(); ++j) slots[nextKeys[j]] = (i32)j;
        const auto prevKeys = MeshKeys(prev);
        std::vector<i32> map(prev.size(), -1);
        for (size_t i = 0; i < prevKeys.size(); ++i)
            if (auto it = slots.find(prevKeys[i]); it != slots.end()) map[i] = it->second;
        return map;
    }

    bool ChangesMeshes(const Model& prev, const Model& next) { return MeshNames(prev) != MeshNames(next); }

    Result Apply(Scene& scene, UUID modelId, const Model& prev, const Model& next)
    {
        Result r;
        const auto prevNames = MeshNames(prev);
        const auto nextNames = MeshNames(next);
        if (prevNames == nextNames) return r;

        const std::vector<i32> map = MapMeshes(prevNames, nextNames);
        std::vector<bool> kept(nextNames.size(), false);
        for (i32 j : map) if (j >= 0) kept[j] = true;

        // Placements are reconciled by node path in a node-tree model and under the instance root in one without;
        // a model that gained or lost its tree has no common frame to place anything in.
        const bool tree   = prev.HasNodeTree() && next.HasNodeTree();
        const bool noTree = !prev.HasNodeTree() && !next.HasNodeTree();
        const Tree prevTree = BuildTree(prev, MeshKeys(prevNames));
        const auto& prevNodes = prev.GetNodes();

        std::vector<Instance> instances;
        std::set<entt::entity> lost;   // hierarchy tops holding this model's renderers but no recognised instance
        auto addInstance = [&](Entity root, i32 top) {
            for (auto& in : instances) if (in.root == root) return;
            Instance in{ root, {}, {} };
            if (top >= 0) MapSubtree(in, prevTree, prev, prevNames, modelId, top, root);
            instances.push_back(std::move(in));
        };

        // Walks up from `start` while names follow the previous node tree from `node`; the top node's entity is
        // the instance root.
        auto findInstance = [&](Entity start, i32 node) {
            for (Entity cur = start; cur && TagOf(cur) == NodeName(prevNodes[node]); cur = cur.GetParent())
            {
                if (prevTree.parent[node] < 0) { addInstance(cur, node); return true; }
                node = prevTree.parent[node];
            }
            return false;
        };

        auto& reg = scene.Registry();
        std::vector<entt::entity> renderers;
        for (auto [e, mr] : reg.view<MeshRenderer>().each())
            if (mr.ModelUUID == modelId) renderers.push_back(e);

        std::vector<std::string> removedNames;
        for (entt::entity handle : renderers)
        {
            Entity e(handle, &scene);
            auto& mr = e.GetComponent<MeshRenderer>();
            const bool valid = mr.MeshIndex < map.size();

            bool found = false;
            if (tree && valid)
            {
                // The node holding the mesh: the renderer's own entity, or its parent for a mesh child.
                for (size_t n = 0; n < prevNodes.size() && !found; ++n)
                {
                    if ((i32)n == prevTree.skipped) continue;
                    const auto& m = prevNodes[n].MeshIndices;
                    if (std::find(m.begin(), m.end(), mr.MeshIndex) == m.end()) continue;
                    found = findInstance(e, (i32)n) || findInstance(e.GetParent(), (i32)n);
                }
            }
            else if (noTree)
            {
                // The flat layout: mesh children under a root named for the model (or carrying its Animation).
                Entity root = e.GetParent();
                const bool animated = root && root.HasComponent<Animation>()
                                   && root.GetComponent<Animation>().ModelUUID == modelId;
                found = root && (animated || TagOf(root) == prev.GetName());
                if (found) addInstance(root, -1);
            }
            if (!found) lost.insert(entt::entity(HierarchyTop(e)));
            if (!valid) continue;   // already drew nothing

            // The renderer keeps its material: it was chosen for this mesh, which keeps its identity.
            const u32 old = mr.MeshIndex;
            const i32 to = map[old];
            if (to < 0)
            {
                mr.MeshIndex = k_NoMesh;
                ++r.removed;
                removedNames.push_back(prevNames[old]);
                continue;
            }
            if ((u32)to != old) ++r.remapped;
            mr.MeshIndex = (u32)to;
            mr.isSkinned = next.IsSkinned();
        }
        for (const Instance& in : instances) lost.erase(entt::entity(HierarchyTop(in.root)));

        // Placements new in this import join every instance: (node, mesh) pairs in a node-tree model, new meshes
        // in a flat one.
        u32 newPlacements = 0;
        if (noTree)
        {
            for (u32 j = 0; j < nextNames.size(); ++j)
            {
                if (kept[j]) continue;
                ++newPlacements;
                for (Instance& in : instances)
                {
                    AddMeshChild(scene, in.root, modelId, next, j, nextNames[j]);
                    ++r.added;
                }
            }
        }
        else if (tree)
        {
            const auto nextKeys = MeshKeys(nextNames);
            const Tree nextTree = BuildTree(next, nextKeys);
            const auto& nodes = next.GetNodes();
            for (size_t node = 0; node < nodes.size(); ++node)
            {
                if ((i32)node == nextTree.skipped) continue;
                for (u32 j : nodes[node].MeshIndices)
                {
                    if (j >= nextNames.size()) continue;
                    if (prevTree.placements.contains(nextTree.path[node] + "|" + nextKeys[j])) continue;
                    ++newPlacements;
                    u32 placed = 0;
                    for (Instance& in : instances)
                    {
                        // Walk up to the nearest node the instance has, then make the missing ones down to this
                        // one.
                        std::vector<i32> missing;
                        i32 n = (i32)node;
                        while (n >= 0 && !in.byPath.contains(nextTree.path[n]))
                        {
                            missing.push_back(n);
                            n = nextTree.parent[n];
                        }
                        if (n < 0) continue;   // under another top node: another instance's (or none)
                        Entity at = in.byPath[nextTree.path[n]];
                        for (auto it = missing.rbegin(); it != missing.rend(); ++it)
                        {
                            // A node the previous model lacked keeps its entity if an earlier reload emptied it.
                            Entity e;
                            for (Entity c : at.GetChildren())
                                if (TagOf(c) == NodeName(nodes[*it]) && !in.mapped.contains(entt::entity(c))
                                    && HoldsEmptied(c, modelId)) { e = c; break; }
                            if (!e)
                            {
                                e = scene.CreateEntity(NodeName(nodes[*it]));
                                e.SetParent(at);
                                PlaceNode(e, nodes, *it, nextTree.skipped);
                            }
                            in.byPath[nextTree.path[*it]] = e;
                            in.mapped.insert(entt::entity(e));
                            at = e;
                        }
                        // One mesh rides on its node entity; others become identity-local children
                        // (InstantiateModel's rule). A renderer an earlier reload emptied takes its mesh back.
                        const bool free = !at.HasComponent<MeshRenderer>() || IsEmptied(at, modelId);
                        if (nodes[node].MeshIndices.size() == 1 && free)
                        {
                            if (!at.HasComponent<MeshRenderer>()) at.AddComponent<MeshRenderer>();
                            SetMesh(at.GetComponent<MeshRenderer>(), modelId, next, j);
                        }
                        else
                            AddMeshChild(scene, at, modelId, next, j, nextNames[j]);
                        ++placed;
                    }
                    r.added += placed;
                    if (placed == 0 && !instances.empty()) ++r.unplaced;   // no instance has its top node
                }
            }
        }
        else
        {
            for (bool k : kept) if (!k) ++newPlacements;
            r.unplaced += newPlacements * static_cast<u32>(instances.size());
        }
        // Renderers whose instance was not recognised (renamed or regrouped by hand, or only emptied renderers
        // left) took nothing new.
        r.unplaced += static_cast<u32>(lost.size()) * newPlacements;

        if (r.remapped || r.removed || r.added)
        {
            scene.IncrementHierarchyVersion();
            LH_LOG(Scene, info, "Model {} reloaded: {} renderer(s) remapped, {} emptied, {} added",
                   modelId.ToString(), r.remapped, r.removed, r.added);
        }
        if (!removedNames.empty())
        {
            std::set<std::string> unique(removedNames.begin(), removedNames.end());
            std::string list;
            for (const auto& n : unique) list += (list.empty() ? "'" : ", '") + n + "'";
            LH_LOG(Scene, warn, "Model {} reloaded without mesh(es) {}: {} renderer(s) now draw nothing",
                   modelId.ToString(), list, r.removed);
        }
        if (r.unplaced)
            LH_LOG(Scene, warn, "Model {} reloaded: {} new mesh placement(s) skipped (an instance's hierarchy no "
                   "longer matches the model); re-instantiate to get them", modelId.ToString(), r.unplaced);
        return r;
    }
}
