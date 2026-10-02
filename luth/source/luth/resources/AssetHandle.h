#pragma once

#include "luth/resources/AssetManager.h"

#include <memory>

namespace Luth
{
    // A typed, persistent reference to an asset: the UUID is the identity, the resolved instance is cached. Get()
    // costs no lock while the cached instance is current; after a reload published a replacement (the old one is
    // marked superseded) or when nothing is resident, it re-resolves through AssetManager and asks for a load. The
    // handle holds the instance, so a handle-held asset is never trimmed. Not thread-safe per handle: one owner.
    template<typename T>
    class AssetHandle
    {
    public:
        AssetHandle() = default;
        explicit AssetHandle(UUID id) : m_Id(id) {}

        // Points the handle at another UUID (no-op when unchanged).
        void Reset(UUID id)
        {
            if (id == m_Id) return;
            m_Id = id;
            m_Cached.reset();
            m_RetryIn = 0;
        }

        std::shared_ptr<T> Get()
        {
            if (m_Cached && !m_Cached->IsSuperseded()) return m_Cached;
            if (!m_Id.IsValid()) return nullptr;
            m_Cached = AssetManager::GetAsset<T>(m_Id);
            // Ask again once a request ended without a result (a failed load, a fixed source later), throttled so a
            // broken asset is not re-imported every frame.
            if (!m_Cached && (m_RetryIn == 0 || --m_RetryIn == 0) && !AssetManager::IsLoading(m_Id))
            {
                AssetManager::LoadAsync(m_Id);
                m_RetryIn = k_RetryCalls;
            }
            return m_Cached;
        }

        UUID Id() const { return m_Id; }

        // The instance the last Get() resolved; compare across frames to notice that a reload landed.
        const T* Instance() const { return m_Cached.get(); }

    private:
        UUID m_Id = UUID::Invalid();
        static constexpr u32 k_RetryCalls = 120;
        std::shared_ptr<T> m_Cached;
        u32 m_RetryIn = 0;   // Get calls until the next load request while nothing is resident (0 = ask now)
    };
}
