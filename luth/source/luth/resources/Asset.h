#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/UUID.h"
#include <atomic>
#include <string>

namespace Luth
{
    // Base type for every UUID-addressable resource (Texture, Model, Material, Shader, Font, Scene,
    // AnimationClip). Loaded through AssetManager and tracked in AssetDatabase. AssetType enum
    // order is on-disk-stable; new types must be appended, never inserted mid-enum.
    enum class AssetType
    {
        None = 0,
        Texture,
        Model,
        Material,
        Shader,
        Font,
        Scene,
        Animation,       // appended; inserting mid-enum would shift on-disk AssetHeader.Type ints
        PhysicsMaterial, // appended; see comment above
        Environment      // .hdr sky; no importer, loaded raw by the IBL bake (SceneEnvironment.sky.hdri)
    };

    enum class AssetFlag { None = 0, Missing = 1, Invalid = 2, Loading = 4 };

    class Asset
    {
    public:
        Asset() = default;
        virtual ~Asset() = default;
        // Copying an asset copies its data, never its superseded state (an in-place reload assigns a fresh load
        // into the live instance).
        Asset(const Asset& o) : Handle(o.Handle), Flags(o.Flags), LastAccessedTime(o.LastAccessedTime) {}
        Asset& operator=(const Asset& o)
        {
            Handle = o.Handle; Flags = o.Flags; LastAccessedTime = o.LastAccessedTime;
            return *this;
        }

        UUID Handle;
        AssetFlag Flags = AssetFlag::None;
        f32 LastAccessedTime = 0.0f;
        
        virtual AssetType GetType() const = 0;
        bool IsValid() const { return !((int)Flags & (int)AssetFlag::Invalid); }
        bool IsLoaded() const { return !((int)Flags & (int)AssetFlag::Loading); }

        // Set once a reload published a replacement under the same UUID. AssetHandle re-resolves on it; the instance
        // itself stays valid until its last holder lets go (AssetManager keeps it a few frames past the swap).
        bool IsSuperseded() const { return m_Superseded.load(std::memory_order_acquire); }
        void MarkSuperseded() { m_Superseded.store(true, std::memory_order_release); }

        // Reloads this UUID has been through: a published replacement carries its predecessor's count + 1 and an
        // in-place reload bumps it. Render rows capture it, so a row captured against the previous instance is not
        // drawn with the replacement (its mesh index may name another mesh there).
        u32 Generation() const { return m_Generation.load(std::memory_order_acquire); }
        void SetGeneration(u32 g) { m_Generation.store(g, std::memory_order_release); }

        std::string GetName() const;

    private:
        std::atomic<bool> m_Superseded{ false };
        std::atomic<u32>  m_Generation{ 0 };   // not copied: an in-place reload keeps the live instance's count
    };
}