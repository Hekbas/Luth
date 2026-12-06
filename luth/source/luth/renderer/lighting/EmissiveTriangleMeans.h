#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/renderer/resources/Texture.h"

#include <memory>
#include <vector>

namespace Luth
{
    class Model;
    struct MeshData;
    struct MapInfo;

    // An emissive map decoded to linear RGB as the GPU samples it, with a box-filtered mip chain so a triangle covering
    // many texels integrates in bounded time.
    class EmissiveTexels
    {
    public:
        // Takes RGBA8 texels, top-left origin. srgb = the resident texture's format decodes sRGB.
        EmissiveTexels(std::vector<u8> rgba, u32 width, u32 height, bool srgb);

        // Mean radiance over the triangle (a, b, c) in UV space: bilinear samples at the centroids of a regular
        // subdivision, about one per texel up to maxSteps along the longest edge, coarser mips beyond that.
        Vec3 TriangleMean(Vec2 a, Vec2 b, Vec2 c, TextureWrapMode wrapU, TextureWrapMode wrapV, u32 maxSteps) const;

        Vec3 Mean() const { return m_Mean; }   // of the whole map

    private:
        struct Level { u32 width, height; std::vector<Vec3> texels; };   // texels empty on level 0 (read from m_Rgba)
        Vec3 Texel(u32 level, i64 x, i64 y, TextureWrapMode wrapU, TextureWrapMode wrapV) const;
        Vec3 Bilinear(u32 level, Vec2 uv, TextureWrapMode wrapU, TextureWrapMode wrapV) const;

        std::vector<u8>    m_Rgba;
        std::vector<Level> m_Levels;
        f32                m_Lut[256];
        Vec3               m_Mean = Vec3(1.0f);
    };

    using TriangleMeans = std::vector<Vec3>;   // one per index triple of MeshData::Indices

    TriangleMeans ComputeTriangleMeans(const MeshData& mesh, const EmissiveTexels& texels, u32 uvIndex,
                                       TextureWrapMode wrapU, TextureWrapMode wrapV);

    // Per-triangle means of the emissive maps in use, computed once per (map, model mesh, UV set) off the stages.
    namespace EmissiveMeans
    {
        struct Result
        {
            std::shared_ptr<const TriangleMeans> means;   // null: not known (yet), use mapMean
            Vec3 mapMean = Vec3(1.0f);                    // of the whole map; 1 until it was read once
            u64  serial = 0;                              // changes whenever `means` does; folds into the emitter hash
        };

        // Never blocks. A first call, and the first after the texture or the model reloaded, queues the source read;
        // until it lands the previous means of the same model instance are returned, else the map's last known mean.
        Result Get(const MapInfo& map, const UUID& modelId, const std::shared_ptr<Model>& model, u32 meshIndex);

        // Drops means nobody asked for lately (scene or material changes). Call on a light-list rebuild.
        void Prune();

        // Maps still being read or integrated.
        u32 Pending();
    }
}
