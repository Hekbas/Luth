#pragma once

#include "luth/core/HarnessSpec.h"
#include "luth/core/types/LuthMath.h"

#include <filesystem>
#include <memory>
#include <vector>

#include <vulkan/vulkan.h>

namespace Luth
{
    struct CameraParams;
    class Texture;

    // Offscreen capture driver for LuthShot.
    //
    // Drives the PRIMARY view rather than queueing a second one. RenderingSystem::Update runs the
    // per-frame lighting once, against the primary view's camera, so a queued view
    // with an unrelated camera renders against shared state fit to somebody else's frustum. With no
    // editor there is no competing viewport, so the primary view is simply ours.
    class ScreenshotHarness
    {
    public:
        explicit ScreenshotHarness(const HarnessSpec& spec) : m_Spec(spec) {}

        // Call before RenderingSystem::SetCameraParams. Returns false while the scene is still streaming,
        // in which case the caller should leave the camera alone and try again next frame.
        bool ResolveCamera(CameraParams& out);

        // Call post-render on the main thread, alongside the PickingSystem readback: both consume render
        // targets the render stage just wrote. Returns true once the capture is done and the app should stop.
        bool CaptureIfReady();

        bool Failed() const { return m_Failed; }

        // True once the camera resolved and the view was resized to the requested size. FrameBenchmark
        // gates its measurement window on this so it never times frames rendered at the wrong size.
        bool IsResolved() const { return m_Resolved; }
        bool LinksChecked();   // runs the check once the scene has loaded
        bool SawDeadLinks() const { return m_SawDeadLinks; }   // names assets that do not exist, or cannot load

        // Reads of the primary view's targets, shared with the editor control channel. Call where
        // CaptureIfReady runs (render stage done). HDR is pre-exposed linear RGBA32F; divide by preExposure
        // for absolute nits.
        static bool ReadLdrTarget(std::vector<u8>& rgba8, u32& w, u32& h);
        static bool ReadHdrTarget(std::vector<f32>& rgba32f, u32& w, u32& h, f32& preExposure, bool postTaa = false);
        static bool WriteHdrFile(const std::filesystem::path& path, const f32* rgba32f, u32 w, u32 h);   // .pfm or .hdr

        // Limit on frames without a camera or geometry to frame. A frame with a load in flight does not count: a fast
        // build renders hundreds of frames while a model's first import still runs.
        struct CameraWait
        {
            static constexpr u32 k_MaxFrames = 600;
            u32 frames = 0;

            // Call once per unresolved frame. Stays true once the limit is passed, so a benchmark that fell back to the
            // default camera keeps it.
            bool Expired(bool loading)
            {
                if (frames <= k_MaxFrames && !loading) ++frames;
                return frames > k_MaxFrames;
            }
        };

    private:
        bool BuildCamera(CameraParams& out);
        bool AutoFrame(CameraParams& out);
        bool DefaultCamera(CameraParams& out);
        bool WritePng();
        bool ReadLdr();
        bool WriteLdrMetrics();
        bool ReadHdr();
        bool WriteHdr();
        bool StepAccumulate();    // one --accumulate frame; done once m_AccN == accumulate
        bool StepSequence();      // one sequence frame; sets m_SeqDone once seqFrames are scored
        bool WriteSequence();
        void ApplySequenceEvent(const std::string& kind);
        bool RunMetrics();
        bool WriteDumps();

        // Shared GPU->CPU path for every writer. `srcLayout` is the layout the target actually ends the
        // frame in -- SHADER_READ_ONLY_OPTIMAL for the LDR/scene-colour attachments, GENERAL for the
        // path tracer's storage accumulator -- and the layout is handed back untouched, because the
        // render graph's barrier solver knows nothing about this copy and a leak desyncs later frames.
        static bool Readback(const std::shared_ptr<Texture>& tex, u32 bytesPerPixel, VkImageLayout srcLayout,
                      std::vector<u8>& out, u32& outW, u32& outH, bool depth = false);

        // Linear RGBA32F of the last HDR readback, kept so scoring does not re-read the GPU or round-trip
        // through the lossy RGBE file it just wrote.
        std::vector<f32> m_HdrLinear;
        std::vector<u8>  m_Ldr;   // RGBA8 display output, read once for both the PNG and its metrics
        u32 m_LdrW = 0, m_LdrH = 0;
        u32  m_SettleFrames = 0;        // frames since streaming and bindless binds settled
        f32  m_HdrPreExposure = 1.0f;   // exposure the capture was rendered at
        u32 m_HdrW = 0, m_HdrH = 0;

        // Models stream in on worker fibers, so the scene is empty for the first frames and its bounds
        // keep growing after that. Giving up on frame 0 would capture nothing; instead the warmup counter
        // restarts whenever the bounds move, and only a scene that never resolves is an error.
        CameraWait m_CameraWait;

        // Sequence state. Per-pixel luminance moments over the static window (frames before the first
        // event) give temporal noise; per-frame means give the event response.
        std::vector<f64> m_SeqMean, m_SeqM2;
        std::vector<f64> m_SeqSumRgb;   // per-pixel RGB sum over the static window (--hdr = its time average)
        std::vector<f64> m_SeqFrameLum;
        u32  m_SeqFrame = 0, m_SeqStaticN = 0;

        // Light-slot audit of the gathered light records: renames (slot changes light while occupied) and early
        // reuse (new light inside the quarantine) break the identity ReSTIR history keys on. see LightSlotTable.h
        struct SlotSeen { u32 entity = ~0u; i64 lastStep = -1; i64 freedStep = -1; };
        std::vector<SlotSeen> m_SlotSeen;
        u32  m_SlotRenames = 0, m_SlotEarlyReuse = 0;
        u64  m_SlotEpoch = ~u64(0);
        u32  m_SeqStatW = 0, m_SeqStatH = 0;
        void AuditLightSlots();

        // History-event state. A cut rides the next frame's CameraParams (the same carrier the editor uses), so a
        // cut and an in-place reset reach the renderer on the same render.
        bool m_PendingCut = false;
        bool m_InSequence = false;   // past warmup: streaming or a re-frame no longer restarts it
        bool m_StreamOk   = false;   // "stream-ok" event: lifetime-stress sequences reload assets on purpose
        std::vector<std::array<f32, 3>> m_SeqExposure;   // EV100 per frame: adapted, target, pre-exposure
        std::vector<u32> m_SeqResets;    // primary view's ViewHistory reasons per sequence frame
        std::vector<i32> m_SeqProbeRun;  // scene probe: frames in the contiguous stamp run ending at the newest
        std::vector<u32> m_SeqPtSamples;
        bool LoadSceneForSequence(const std::string& path);
        bool m_SawDeadLinks = false;
        bool m_LinksChecked = false;
        i32  ReadSceneProbeRun();
        static bool ReadbackBuffer(VkBuffer buffer, u64 offset, u64 size, std::vector<u8>& out);
        bool m_SeqDone  = false;
        // --accumulate: running sum of pre-exposed scene colour, and frames summed.
        std::vector<f64> m_AccSum;
        u32  m_AccN     = 0;


        HarnessSpec m_Spec;
        AABB m_LastBounds;
        bool m_Failed     = false;
        bool m_Resolved   = false;
        u32  m_Rendered   = 0;
    };
}
