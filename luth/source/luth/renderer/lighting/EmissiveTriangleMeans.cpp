#include "luthpch.h"
#include "luth/renderer/lighting/EmissiveTriangleMeans.h"
#include "luth/renderer/lighting/EmissiveLightGatherer.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/Image.h"
#include "luth/jobs/IOThread.h"
#include "luth/jobs/JobSystem.h"
#include "luth/jobs/SpinLock.h"
#include "luth/memory/Memory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <unordered_map>

namespace Luth
{
    namespace
    {
        i64 WrapTexel(i64 i, i64 n, TextureWrapMode mode)
        {
            if (i >= 0 && i < n) return i;   // nearly every lookup: skip the divisions
            if (mode == TextureWrapMode::ClampToEdge) return std::clamp<i64>(i, 0, n - 1);
            if (mode == TextureWrapMode::MirroredRepeat)
            {
                const i64 m = ((i % (2 * n)) + 2 * n) % (2 * n);
                return m < n ? m : 2 * n - 1 - m;
            }
            return ((i % n) + n) % n;
        }
    }

    EmissiveTexels::EmissiveTexels(std::vector<u8> rgba, u32 width, u32 height, bool srgb)
        : m_Rgba(std::move(rgba))
    {
        for (int v = 0; v < 256; ++v) m_Lut[v] = srgb ? Image::SrgbToLinear(v / 255.0f) : v / 255.0f;
        m_Mean = MeanTexelRgb(m_Rgba.data(), size_t(width) * height, srgb);
        m_Levels.push_back({ width, height, {} });
        constexpr auto k_Clamp = TextureWrapMode::ClampToEdge;
        while (m_Levels.back().width > 1 || m_Levels.back().height > 1)
        {
            const u32 src = static_cast<u32>(m_Levels.size()) - 1;
            Level next{ std::max(1u, m_Levels[src].width / 2), std::max(1u, m_Levels[src].height / 2), {} };
            next.texels.reserve(size_t(next.width) * next.height);
            for (i64 y = 0; y < next.height; ++y)
                for (i64 x = 0; x < next.width; ++x)
                    next.texels.push_back(0.25f * (Texel(src, 2 * x, 2 * y, k_Clamp, k_Clamp)
                                                 + Texel(src, 2 * x + 1, 2 * y, k_Clamp, k_Clamp)
                                                 + Texel(src, 2 * x, 2 * y + 1, k_Clamp, k_Clamp)
                                                 + Texel(src, 2 * x + 1, 2 * y + 1, k_Clamp, k_Clamp)));
            m_Levels.push_back(std::move(next));
        }
    }

    Vec3 EmissiveTexels::Texel(u32 level, i64 x, i64 y, TextureWrapMode wrapU, TextureWrapMode wrapV) const
    {
        const Level& l = m_Levels[level];
        const size_t i = size_t(WrapTexel(y, l.height, wrapV)) * l.width + size_t(WrapTexel(x, l.width, wrapU));
        if (level > 0) return l.texels[i];
        return Vec3(m_Lut[m_Rgba[i * 4]], m_Lut[m_Rgba[i * 4 + 1]], m_Lut[m_Rgba[i * 4 + 2]]);
    }

    Vec3 EmissiveTexels::Bilinear(u32 level, Vec2 uv, TextureWrapMode wrapU, TextureWrapMode wrapV) const
    {
        const f64 x = f64(uv.x) * m_Levels[level].width - 0.5, y = f64(uv.y) * m_Levels[level].height - 0.5;
        const f64 fx = std::floor(x), fy = std::floor(y);
        const i64 ix = static_cast<i64>(fx), iy = static_cast<i64>(fy);
        const f32 tx = static_cast<f32>(x - fx), ty = static_cast<f32>(y - fy);
        const Vec3 top = Texel(level, ix, iy, wrapU, wrapV) * (1.0f - tx) + Texel(level, ix + 1, iy, wrapU, wrapV) * tx;
        const Vec3 bot = Texel(level, ix, iy + 1, wrapU, wrapV) * (1.0f - tx) + Texel(level, ix + 1, iy + 1, wrapU, wrapV) * tx;
        return top * (1.0f - ty) + bot * ty;
    }

    Vec3 EmissiveTexels::TriangleMean(Vec2 a, Vec2 b, Vec2 c, TextureWrapMode wrapU, TextureWrapMode wrapV, u32 maxSteps) const
    {
        const Vec2 size(static_cast<f32>(m_Levels[0].width), static_cast<f32>(m_Levels[0].height));
        f32 edge = std::max({ Math::Length((b - a) * size), Math::Length((c - a) * size), Math::Length((c - b) * size) });
        // Broken or absurd coordinates (the texel index must stay an integer): the whole map's mean.
        // A sum, not a max: it keeps a NaN.
        const f32 reach = std::abs(a.x) + std::abs(a.y) + std::abs(b.x) + std::abs(b.y) + std::abs(c.x) + std::abs(c.y);
        if (!(reach < 1.0e9f)) return m_Mean;

        u32 level = 0;
        for (; edge > static_cast<f32>(maxSteps) && level + 1 < m_Levels.size(); ++level) edge *= 0.5f;
        const u32 n = std::clamp(static_cast<u32>(std::ceil(std::min(edge, 65536.0f))), 2u, std::max(2u, maxSteps));

        const Vec2 du = (b - a) / static_cast<f32>(n), dv = (c - a) / static_cast<f32>(n);
        Vec3 sum(0.0f);
        for (u32 i = 0; i < n; ++i)
        {
            Vec3 row(0.0f);   // per row, so a large triangle does not lose small terms
            for (u32 j = 0; i + j < n; ++j)
            {
                const Vec2 p = a + du * static_cast<f32>(i) + dv * static_cast<f32>(j);
                row += Bilinear(level, p + (du + dv) * (1.0f / 3.0f), wrapU, wrapV);
                if (i + j + 1 < n) row += Bilinear(level, p + (du + dv) * (2.0f / 3.0f), wrapU, wrapV);
            }
            sum += row;
        }
        return sum / (static_cast<f32>(n) * static_cast<f32>(n));
    }

    TriangleMeans ComputeTriangleMeans(const MeshData& mesh, const EmissiveTexels& texels, u32 uvIndex,
                                       TextureWrapMode wrapU, TextureWrapMode wrapV)
    {
        LH_PROFILE_FUNCTION();
        const auto& V = mesh.Vertices;
        const auto& I = mesh.Indices;
        const size_t count = I.size() / 3;
        // Bounds one mesh to about 2^26 samples whatever its tiling: fewer per triangle where there are many.
        const u32 maxSteps = std::clamp(static_cast<u32>(std::sqrt(f64(1u << 26) / f64(std::max<size_t>(count, 1)))), 16u, 128u);
        TriangleMeans out(count, Vec3(0.0f));
        for (size_t t = 0; t < count; ++t)
        {
            const u32 i0 = I[t * 3], i1 = I[t * 3 + 1], i2 = I[t * 3 + 2];
            if (i0 >= V.size() || i1 >= V.size() || i2 >= V.size()) continue;
            auto uv = [&](u32 i) { return uvIndex == 0 ? V[i].TexCoord0 : V[i].TexCoord1; };   // material.slang SelectUV
            out[t] = texels.TriangleMean(uv(i0), uv(i1), uv(i2), wrapU, wrapV, maxSteps);
        }
        return out;
    }

    namespace EmissiveMeans
    {
        namespace
        {
            using Clock = std::chrono::steady_clock;

            struct Key
            {
                UUID map, model;
                u32  mesh = 0, uvIndex = 0;
                bool operator==(const Key& o) const { return map == o.map && model == o.model && mesh == o.mesh && uvIndex == o.uvIndex; }
            };
            struct KeyHash
            {
                size_t operator()(const Key& k) const
                {
                    const size_t a = UUIDHash{}(k.map), b = UUIDHash{}(k.model);
                    return (a * 0x9E3779B97F4A7C15ull) ^ (b + (size_t(k.mesh) << 2) + k.uvIndex);
                }
            };

            // What a result depends on besides its key: the texture instance as sampled, and the model instance.
            struct Source
            {
                u32                  generation = 0;   // the texture's Asset::Generation
                bool                 srgb = true;
                TextureWrapMode      wrapU = TextureWrapMode::Repeat, wrapV = TextureWrapMode::Repeat;
                std::weak_ptr<Model> model;
                bool SameModel(const std::shared_ptr<Model>& m) const { return model.lock() == m; }
                bool SameMap(const Source& o) const
                { return generation == o.generation && srgb == o.srgb && wrapU == o.wrapU && wrapV == o.wrapV; }
            };
            struct Entry { Source source; Result result; Clock::time_point used; };
            struct Job   { u64 id = 0; Key key; Source source; };
            struct Read  { u64 id = 0; u32 generation = 0; bool srgb = true; std::vector<Job> jobs; };

            struct State
            {
                SpinLock                                 lock;
                std::unordered_map<Key, Entry, KeyHash>  entries;
                std::unordered_map<UUID, Read, UUIDHash> reads;     // one per map being read; its meshes share the decode
                std::unordered_map<UUID, Vec3, UUIDHash> mapMeans;   // last known mean of each whole map
                u64                                      nextId = 0;   // reads, jobs and result serials
                std::atomic<u32>                         pending{ 0 };   // == reads.size()
            };
            State& S() { static State s; return s; }

            struct Decode { UUID map; u64 id = 0; std::vector<u8> bytes; };

            // The source file of one map: decode once, then serve every mesh that asked, also those that ask meanwhile.
            void Run(const Decode& in)
            {
                LH_PROFILE_FUNCTION();
                State& s = S();
                bool srgb = true;
                {
                    SpinLockGuard g(s.lock);
                    auto it = s.reads.find(in.map);
                    if (it == s.reads.end() || it->second.id != in.id) return;   // superseded by a reload
                    srgb = it->second.srgb;
                }
                Image::LoadResult8 img = Image::LoadFromMemory(in.bytes.data(), in.bytes.size());
                std::unique_ptr<EmissiveTexels> texels;
                if (img.valid && img.width > 0 && img.height > 0)
                    texels = std::make_unique<EmissiveTexels>(std::move(img.pixels), img.width, img.height, srgb);
                const Vec3 mapMean = texels ? texels->Mean() : Vec3(1.0f);

                std::vector<Job> jobs;
                std::vector<std::shared_ptr<const TriangleMeans>> means;
                for (;;)
                {
                    {
                        // Results land together: each landing rebuilds the light list and drops ReSTIR DI history.
                        SpinLockGuard g(s.lock);
                        auto it = s.reads.find(in.map);
                        if (it == s.reads.end() || it->second.id != in.id) return;
                        auto& listed = it->second.jobs;
                        s.mapMeans[in.map] = mapMean;
                        const u64 serial = ++s.nextId;
                        for (size_t i = 0; i < jobs.size(); ++i)
                        {
                            // A job that was replaced meanwhile (its model reloaded) is no longer listed.
                            if (std::erase_if(listed, [&](const Job& j) { return j.id == jobs[i].id; }) == 0) continue;
                            s.entries[jobs[i].key] = { jobs[i].source, { std::move(means[i]), mapMean, serial }, Clock::now() };
                        }
                        if (listed.empty())
                        {
                            s.reads.erase(it);
                            s.pending.fetch_sub(1, std::memory_order_release);
                            return;
                        }
                        jobs = listed;   // they stay listed while they run, so Get does not queue them again
                    }
                    means.assign(jobs.size(), nullptr);
                    for (size_t i = 0; i < jobs.size() && !JobSystem::IsQuiescing(); ++i)
                        if (const auto model = jobs[i].source.model.lock(); model && texels)
                            means[i] = std::make_shared<const TriangleMeans>(ComputeTriangleMeans(
                                model->GetMeshesData()[jobs[i].key.mesh], *texels, jobs[i].key.uvIndex,
                                jobs[i].source.wrapU, jobs[i].source.wrapV));
                    if (JobSystem::IsQuiescing())   // a project switch waits for this job: give up, a later Get asks again
                    {
                        SpinLockGuard g(s.lock);
                        if (auto it = s.reads.find(in.map); it != s.reads.end() && it->second.id == in.id)
                        {
                            s.reads.erase(it);
                            s.pending.fetch_sub(1, std::memory_order_release);
                        }
                        return;
                    }
                }
            }

            void RunJob(JobSystem::JobArgs args)
            {
                Decode* in = static_cast<Decode*>(args.data);
                Run(*in);
                LH_DELETE(Memory::Category::Rendering, in);
            }
        }

        Result Get(const MapInfo& map, const UUID& modelId, const std::shared_ptr<Model>& model, u32 meshIndex)
        {
            if (!model || meshIndex >= model->GetMeshesData().size()) return {};
            State& s = S();
            const Key key{ map.Uuid, modelId, meshIndex, map.uvIndex };
            Source src;
            src.model = model;
            // Not resident yet: assume a repeating Color map, the usual emissive one; any other is read again once it is.
            if (const auto tex = AssetManager::GetAsset<Texture>(map.Uuid))
            {
                src.generation = tex->Generation();
                src.srgb  = IsSrgbFormat(tex->GetFormat());
                src.wrapU = tex->GetWrapMode();
                src.wrapV = tex->GetWrapModeV();
            }

            Result known;
            u64 readId = 0;
            {
                SpinLockGuard g(s.lock);
                if (auto it = s.mapMeans.find(map.Uuid); it != s.mapMeans.end()) known.mapMean = it->second;
                if (auto it = s.entries.find(key); it != s.entries.end() && it->second.source.SameModel(model))
                {
                    it->second.used = Clock::now();
                    known = it->second.result;
                    if (it->second.source.SameMap(src)) return known;
                }
                auto [it, first] = s.reads.try_emplace(map.Uuid);
                Read& read = it->second;
                if (first) s.pending.fetch_add(1, std::memory_order_relaxed);
                if (first || read.generation != src.generation || read.srgb != src.srgb)
                {
                    read = { ++s.nextId, src.generation, src.srgb, {} };
                    readId = read.id;
                }
                auto job = std::find_if(read.jobs.begin(), read.jobs.end(), [&](const Job& j) {
                    return j.key == key && j.source.SameMap(src) && j.source.SameModel(model); });
                if (job == read.jobs.end())
                {
                    std::erase_if(read.jobs, [&](const Job& j) { return j.key == key; });   // for an older model or map
                    read.jobs.push_back({ ++s.nextId, key, src });
                }
            }
            if (readId == 0) return known;   // in flight

            // Decoding and integrating can take a while: never ahead of a frame stage. A source that cannot be read has no
            // bytes and publishes "unknown", the untextured power.
            const std::filesystem::path path = AssetDatabase::Exists(map.Uuid) ? AssetDatabase::GetMetadata(map.Uuid).Path
                                                                               : std::filesystem::path{};
            auto run = [id = map.Uuid, readId](std::vector<u8> bytes) {
                Decode* in = LH_NEW(Memory::Category::Rendering, Decode);
                *in = { id, readId, std::move(bytes) };
                JobSystem::Execute(RunJob, in, nullptr, "EmissiveMeans", JobSystem::Priority::Low);
            };
            std::error_code ec;
            if (path.empty() || !std::filesystem::exists(path, ec)) run({});
            else                                                    IOThread::ReadFile(path.string(), run);
            return known;
        }

        void Prune()
        {
            constexpr auto k_Keep = std::chrono::seconds(10);
            State& s = S();
            const auto now = Clock::now();
            SpinLockGuard g(s.lock);
            std::erase_if(s.entries, [&](const auto& e) { return now - e.second.used > k_Keep; });
        }

        u32 Pending() { return S().pending.load(std::memory_order_acquire); }
    }
}
