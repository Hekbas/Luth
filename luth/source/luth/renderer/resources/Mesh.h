#pragma once

#include "luth/renderer/resources/Buffer.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/MeshLod.h"

#include <memory>
#include <vector>

namespace Luth
{
    class VKAccelerationStructure;

    // Draw parameters for one LOD of a pooled mesh: absolute firstIndex into the bound index chunk, and the
    // vertexOffset of the bound vertex chunk (0 for deformed meshes, whose shaders read their own per-mesh
    // deformed buffer by vertex index).
    struct MeshDrawRange
    {
        u32 indexCount   = 0;
        u32 firstIndex   = 0;
        i32 vertexOffset = 0;
    };

    // Vertex and index buffer pair, owned by a Model. Each importer mesh primitive becomes one
    // Mesh. Sharing the same Mesh across MeshRenderer components avoids duplicating GPU buffers
    // for identical geometry. The optional BLAS (built at import on RT-capable backends) is
    // referenced by per-frame TLAS instance entries.
    class Mesh
    {
    public:
        Mesh(const std::shared_ptr<VertexBuffer>& vb,
             const std::shared_ptr<IndexBuffer>& ib,
             uint32_t vertexCount,
             bool isSkinned)
            : m_VertexBuffer(vb), m_IndexBuffer(ib),
              m_VertexCount(vertexCount), m_IsSkinned(isSkinned) {}
        ~Mesh();

        const std::shared_ptr<VertexBuffer>& GetVertexBuffer() const { return m_VertexBuffer; }
        const std::shared_ptr<IndexBuffer>&  GetIndexBuffer()  const { return m_IndexBuffer; }
        const std::shared_ptr<VKAccelerationStructure>& GetBlas() const { return m_Blas; }
        void SetBlas(const std::shared_ptr<VKAccelerationStructure>& blas) { m_Blas = blas; }
        // BLAS of a LOD (LOD 0 = GetBlas()); null when the LOD has none (deformed meshes keep LOD 0 only).
        const VKAccelerationStructure* GetLodBlas(u32 lod) const
            { return lod == 0 ? m_Blas.get() : (lod < m_LodBlas.size() ? m_LodBlas[lod].get() : nullptr); }
        void SetLodBlas(std::vector<std::shared_ptr<VKAccelerationStructure>> blas) { m_LodBlas = std::move(blas); }
        uint32_t GetVertexCount() const { return m_VertexCount; }
        bool     IsSkinned()      const { return m_IsSkinned; }

        // LOD table (always >= 1 entry once the model is processed). Ranges are mesh-relative.
        void SetLods(std::vector<MeshLod> lods, bool deformed) { m_Lods = std::move(lods); m_IsDeformed = deformed; }
        u32            GetLodCount() const { return static_cast<u32>(m_Lods.size()); }
        const MeshLod& GetLod(u32 lod) const { return m_Lods[lod < m_Lods.size() ? lod : m_Lods.size() - 1]; }
        bool           IsDeformed() const { return m_IsDeformed; }
        MeshDrawRange  GetDrawRange(u32 lod) const;

        static std::shared_ptr<Mesh> Create(
            const std::shared_ptr<VertexBuffer>& vb,
            const std::shared_ptr<IndexBuffer>& ib,
            uint32_t vertexCount,
            bool isSkinned = false);

    private:
        std::shared_ptr<VertexBuffer> m_VertexBuffer;
        std::shared_ptr<IndexBuffer>  m_IndexBuffer;
        std::shared_ptr<VKAccelerationStructure> m_Blas;
        std::vector<std::shared_ptr<VKAccelerationStructure>> m_LodBlas;   // [0] unused (m_Blas)
        uint32_t m_VertexCount = 0;
        bool     m_IsSkinned   = false;
        bool     m_IsDeformed  = false;
        std::vector<MeshLod> m_Lods;
    };
}
