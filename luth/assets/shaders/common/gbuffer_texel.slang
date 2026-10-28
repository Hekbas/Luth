// The full-resolution G-buffer texel a working-resolution pixel stands for. Every pass that runs at DI / GI / reflection
// resolution, and the upscale that reads its result, goes through here.
// invariant: integer arithmetic. At half size a pixel centre lands exactly on a texel boundary ((p + 0.5) * 2), so a
// float uv * full picks the texel by the last bit of a division (2.5 ulp in Vulkan, and free to change when the driver
// recompiles a pipeline). Two passes that disagree resample a reservoir against another surface, and its W blows up.

// scale: full / working extent, 1 or 2. The texel just past the pixel centre; the identity at scale 1. No division: the
// denoiser calls this for every tap.
public int2 GbufferTexel(int2 p, int scale, int2 full)
{
    return clamp(p * scale + (scale >> 1), int2(0), full - int2(1));
}
