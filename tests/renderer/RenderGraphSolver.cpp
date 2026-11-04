// Headless regression tests for the RenderGraph barrier solver (see arch/rendering-pipeline.md).
// Compile() runs with no live VkDevice, so the solve logic is asserted on the CPU with no GPU.
// SetHasSideEffect keeps a test pass alive without faking an attachment (isolates solve from culling).

#include <doctest/doctest.h>

#include "luth/renderer/rendergraph/RenderGraph.h"
#include "luth/memory/LinearAllocator.h"

#include <set>

using namespace Luth;
using namespace Luth::RG;

namespace
{
    struct PassData {};

    TextureDesc ColorDesc(const char* name)
    {
        TextureDesc d; d.name = name; d.width = 16; d.height = 16; d.format = TextureFormat::RGBA16_Float;
        return d;
    }

    // Count barriers in `barriers` matching a before->after transition.
    template <typename Vec>
    int CountTransition(const Vec& barriers, ResourceState before, ResourceState after)
    {
        int n = 0;
        for (const auto& b : barriers)
            if (b.before == before && b.after == after) ++n;
        return n;
    }
}

TEST_CASE("RGSolver: RAW write->read emits ColorAttachment->ShaderResource [rendergraph]")
{
    Memory::LinearAllocator alloc(64 * 1024);
    RenderGraph rg(alloc);

    ResourceHandle tex = rg.RegisterResource(ColorDesc("T"));

    // Producer writes T as a color attachment (color attachment keeps the pass alive).
    rg.AddPass<PassData>("Producer",
        [&](PassData&, RenderPassBuilder& b) { b.Write(tex); },
        [](PassData&, RenderPassContext&) {});

    // Consumer reads T as a sampled image; side-effect keeps it alive without an attachment.
    rg.AddPass<PassData>("Consumer",
        [&](PassData&, RenderPassBuilder& b) { b.SetHasSideEffect(); b.Read(tex); },
        [](PassData&, RenderPassContext&) {});

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 2);
    CHECK_FALSE(passes[0].culled);
    CHECK_FALSE(passes[1].culled);

    // The read transitions the producer's ColorAttachment output to ShaderResource.
    CHECK(CountTransition(passes[1].preBarriers, ResourceState::ColorAttachment, ResourceState::ShaderResource) == 1);
    // A transient with no external finalState gets no post-barrier.
    CHECK(passes[0].postBarriers.empty());
}

TEST_CASE("RGSolver: WAW same-state write still emits exactly one barrier [rendergraph]")
{
    Memory::LinearAllocator alloc(64 * 1024);
    RenderGraph rg(alloc);

    ResourceHandle tex = rg.RegisterResource(ColorDesc("T"));

    rg.AddPass<PassData>("WriteA",
        [&](PassData&, RenderPassBuilder& b) { b.Write(tex); },
        [](PassData&, RenderPassContext&) {});
    rg.AddPass<PassData>("WriteB",
        [&](PassData&, RenderPassBuilder& b) { b.Write(tex); },
        [](PassData&, RenderPassContext&) {});

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 2);
    // Consecutive same-state writes still need one execution barrier (Vulkan ordering rule).
    CHECK(CountTransition(passes[1].preBarriers, ResourceState::ColorAttachment, ResourceState::ColorAttachment) == 1);
}

TEST_CASE("RGSolver: cross-queue producer flags crossQueueSrc on the reader [rendergraph]")
{
    Memory::LinearAllocator alloc(64 * 1024);
    RenderGraph rg(alloc);

    ResourceHandle img = rg.RegisterResource(ColorDesc("Img"));

    // Async-compute pass writes the image; a graphics pass then reads it.
    rg.AddComputePass<PassData>("ComputeWrite", QueueFamily::AsyncCompute,
        [&](PassData&, RenderPassBuilder& b) { b.WriteStorageImage(img); },
        [](PassData&, RenderPassContext&) {});
    rg.AddPass<PassData>("GfxRead",
        [&](PassData&, RenderPassBuilder& b) { b.SetHasSideEffect(); b.Read(img); },
        [](PassData&, RenderPassContext&) {});

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 2);
    REQUIRE(passes[1].preBarriers.size() == 1);
    // The reader runs on graphics, the writer on compute: the pre-barrier src must be cross-queue
    // so Execute substitutes TOP_OF_PIPE (the submit-time semaphore carries the memory dependency).
    CHECK(passes[1].preBarriers[0].crossQueueSrc == true);
}

TEST_CASE("RGSolver: external finalState emits a Present post-barrier on the last writer [rendergraph]")
{
    Memory::LinearAllocator alloc(64 * 1024);
    RenderGraph rg(alloc);

    TextureDesc desc = ColorDesc("Swapchain");
    // Imported external image: starts in ColorAttachment, must end in Present (swapchain handoff).
    ResourceHandle ext = rg.ImportResource(desc, (void*)0x1, (void*)0x2,
                                           ResourceState::ColorAttachment, ResourceState::Present);

    rg.AddPass<PassData>("WriteExt",
        [&](PassData&, RenderPassBuilder& b) { b.Write(ext, VK_ATTACHMENT_LOAD_OP_LOAD); },
        [](PassData&, RenderPassContext&) {});

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 1);
    CHECK_FALSE(passes[0].culled);
    // finalState drives a post-barrier ColorAttachment -> Present, tagged FINAL.
    int finals = 0;
    for (const auto& b : passes[0].postBarriers)
        if (b.after == ResourceState::Present && b.reason == BarrierReason::Final) ++finals;
    CHECK(finals == 1);
}

TEST_CASE("RGSolver: graphics passes split into gA and gB at the first async pass [rendergraph]")
{
    Memory::LinearAllocator alloc(64 * 1024);
    RenderGraph rg(alloc);

    auto graphics = [&](const char* name)
    {
        rg.AddPass<PassData>(name, [](PassData&, RenderPassBuilder& b) { b.SetHasSideEffect(); },
            [](PassData&, RenderPassContext&) {});
    };
    graphics("Before");
    rg.AddComputePass<PassData>("Async", QueueFamily::AsyncCompute,
        [](PassData&, RenderPassBuilder& b) { b.SetHasSideEffect(); },
        [](PassData&, RenderPassContext&) {});
    graphics("After");

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 3);
    CHECK(passes[0].stream == QueueStream::GraphicsA);
    CHECK(passes[1].stream == QueueStream::Compute);
    CHECK(passes[2].stream == QueueStream::GraphicsB);
}

TEST_CASE("RGSolver: the presenting pass records into gB without async work [rendergraph]")
{
    // Only gB waits the swapchain acquire, so a graph with no AsyncCompute pass (no open view, frozen frame
    // debugger) must still keep its swapchain transition out of gA.
    Memory::LinearAllocator alloc(64 * 1024);
    RenderGraph rg(alloc);

    ResourceHandle tex = rg.RegisterResource(ColorDesc("T"));
    ResourceHandle ext = rg.ImportResource(ColorDesc("Swapchain"), (void*)0x1, (void*)0x2,
                                           ResourceState::Undefined, ResourceState::Present);

    rg.AddPass<PassData>("Scene",
        [&](PassData&, RenderPassBuilder& b) { b.Write(tex); },
        [](PassData&, RenderPassContext&) {});
    // The first swapchain writer carries the UNDEFINED transition, so the split sits there, not at the last one.
    for (const char* name : { "Blit", "ImGui" })
        rg.AddPass<PassData>(name,
            [&](PassData&, RenderPassBuilder& b) { b.Write(ext); b.Read(tex); },
            [](PassData&, RenderPassContext&) {});

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 3);
    CHECK(passes[0].stream == QueueStream::GraphicsA);
    CHECK(passes[1].stream == QueueStream::GraphicsB);
    CHECK(passes[2].stream == QueueStream::GraphicsB);
}

TEST_CASE("RGSolver: attachment states carry READ access so loadOp LOAD is covered [rendergraph]")
{
    // Pins the loadOp LOAD fix: the attachment barrier must make the prior write visible to the
    // attachment READ that vkCmdBeginRendering performs for LOAD_OP_LOAD.
    auto [cStage, cAccess] = RenderGraph::GetStateInfo(ResourceState::ColorAttachment);
    CHECK((cAccess & VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT)  != 0);
    CHECK((cAccess & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) != 0);

    auto [dStage, dAccess] = RenderGraph::GetStateInfo(ResourceState::DepthStencilAttachment);
    CHECK((dAccess & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT)  != 0);
    CHECK((dAccess & VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) != 0);
}

TEST_CASE("RGSolver: a pass with 40 image and 40 buffer barriers emits them all [rendergraph]")
{
    // Execute once held 16 barriers per kind in a stack array guarded by an assert that Release compiled
    // out; the 17th overflowed. Emission now sizes per pass, so every count must round-trip intact.
    constexpr u32 N = 40;
    Memory::LinearAllocator alloc(256 * 1024);
    RenderGraph rg(alloc);

    std::vector<ResourceHandle> imgs;
    std::vector<BufferHandle>   bufs;
    for (u32 i = 0; i < N; ++i)
    {
        imgs.push_back(rg.RegisterResource(ColorDesc("Img")));
        bufs.push_back(rg.RegisterBuffer(BufferDesc{ "Buf", 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT }));
    }

    rg.AddComputePass<PassData>("Writer", QueueFamily::Graphics,
        [&](PassData&, RenderPassBuilder& b) {
            for (u32 i = 0; i < N; ++i) { b.WriteStorageImage(imgs[i]); b.WriteBuffer(bufs[i]); }
        },
        [](PassData&, RenderPassContext&) {});
    rg.AddPass<PassData>("Reader",
        [&](PassData&, RenderPassBuilder& b) {
            b.SetHasSideEffect();
            for (u32 i = 0; i < N; ++i) { b.Read(imgs[i]); b.ReadBuffer(bufs[i]); }
        },
        [](PassData&, RenderPassContext&) {});

    rg.Compile();

    const auto& passes = rg.GetPasses();
    REQUIRE(passes.size() == 2);
    REQUIRE(passes[1].preBarriers.size() == N);
    REQUIRE(passes[1].bufferPreBarriers.size() == N);

    // Distinct fake handles so each emitted struct can be traced back to its node.
    auto& res = rg.GetResources();
    auto& buf = rg.GetBuffers();
    for (size_t i = 0; i < res.size(); ++i) res[i].image  = reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x1000 + i));
    for (size_t i = 0; i < buf.size(); ++i) buf[i].buffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x2000 + i));

    // Guard entries past the end catch an overrun.
    std::vector<VkImageMemoryBarrier2>  outImg(N + 1);
    std::vector<VkBufferMemoryBarrier2> outBuf(N + 1);
    outImg[N].sType = VK_STRUCTURE_TYPE_MAX_ENUM;
    outBuf[N].sType = VK_STRUCTURE_TYPE_MAX_ENUM;
    RenderGraph::FillImageBarriers(passes[1].preBarriers, res, outImg.data());
    RenderGraph::FillBufferBarriers(passes[1].bufferPreBarriers, buf, outBuf.data());
    CHECK(outImg[N].sType == VK_STRUCTURE_TYPE_MAX_ENUM);
    CHECK(outBuf[N].sType == VK_STRUCTURE_TYPE_MAX_ENUM);

    std::set<uintptr_t> seenImg, seenBuf;
    for (u32 i = 0; i < N; ++i)
    {
        const auto& ib = outImg[i];
        CHECK(ib.sType == VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
        CHECK(ib.oldLayout == RenderGraph::GetLayout(ResourceState::ComputeWrite));
        CHECK(ib.newLayout == RenderGraph::GetLayout(ResourceState::ShaderResource));
        CHECK(ib.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
        CHECK(ib.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
        seenImg.insert(reinterpret_cast<uintptr_t>(ib.image));

        const auto& bb = outBuf[i];
        CHECK(bb.sType == VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2);
        CHECK(bb.size == VK_WHOLE_SIZE);
        seenBuf.insert(reinterpret_cast<uintptr_t>(bb.buffer));
    }
    CHECK(seenImg.size() == N);
    CHECK(seenBuf.size() == N);
}
