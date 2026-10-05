#include "luthpch.h"

#include "luth/renderer/resources/Mesh.h"
#include "luth/renderer/backend/vulkan/VulkanAccelerationStructure.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/RenderBackend.h"

namespace Luth
{
    // Out-of-line for m_Blas (shared_ptr<VKAccelerationStructure> with incomplete type at header).
    Mesh::~Mesh() = default;

    MeshDrawRange Mesh::GetDrawRange(u32 lod) const
    {
        MeshDrawRange r;
        const auto* ib = static_cast<const VKIndexBuffer*>(m_IndexBuffer.get());
        if (!ib) return r;
        if (m_Lods.empty()) { r.indexCount = ib->GetCount(); r.firstIndex = ib->GetBaseIndex(); }
        else
        {
            const MeshLod& l = GetLod(lod);
            r.indexCount = l.IndexCount;
            r.firstIndex = ib->GetBaseIndex() + l.FirstIndex;
        }
        if (!m_IsDeformed && m_VertexBuffer)
            r.vertexOffset = static_cast<i32>(static_cast<const VKVertexBuffer*>(m_VertexBuffer.get())->GetBaseVertex());
        return r;
    }

    std::shared_ptr<Mesh> Mesh::Create(
        const std::shared_ptr<VertexBuffer>& vb,
        const std::shared_ptr<IndexBuffer>& ib,
        uint32_t vertexCount,
        bool isSkinned)
    {
        // BLAS construction happens at Model::ProcessMeshData where the CPU SkinnedVertex source
        // data is available; keeps static + skinned paths uniform at one call site.
        return std::make_shared<Mesh>(vb, ib, vertexCount, isSkinned);
    }
}
