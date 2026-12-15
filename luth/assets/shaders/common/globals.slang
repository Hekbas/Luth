// GlobalUniforms (Set 0 binding 0). Twin of common/globals.glsl + the C++ RenderingSystem.h struct;
// the std140 layout must stay byte-identical across all three; MaterialLayoutGuard cross-checks at init.
// see arch/rendering-pipeline.md
public struct GlobalUniforms
{
    public float4x4 viewProjRel;               // the four *Rel matrices are camera-relative: only WorldToClip & co. below read them
    public float4x4 prevViewProjRel;
    public float4x4 view;
    public float4x4 projection;
    public float3   cameraPos;
    public float    time;
    public float    iblIntensity;
    public float    skyboxIntensity;
    public float    _pad0;
    public float    _pad1;
    public float2   viewportSize;
    public float    nearZ;
    public float    farZ;
    public float4   fogMedium;                 // x = extinction (1/m), y = baseHeight, z = falloff, w = 1 when active (media.slang)
    public float4   fogAlbedoG;                // rgb = single-scattering albedo, w = HG anisotropy g
    public float4   fogGrid;                   // x = near, y = far, z = log(far / near), w = slice count (froxel.slang)
    public float4   prevFogGrid;               // last render's fogGrid, for the froxel history reprojection
    public float4   fogFrame;                  // xyz = froxel jitter (cells, zero-mean), w = temporal alpha (1 = no history)
    public float4   volNoiseParams;            // x = noiseScale, y = noiseStrength
    public float4   volNoiseWind;              // xyz = wind dir x speed (m/s)
    public float4   fogScatter;                // x = in-scatter scale, y = composite dither on, z = dither offset, w = sky scale
    public float4   fogBounds;                 // x = medium top height (m)
    public float4   fogSun;                    // rgb = pre-exposed sun illuminance (0 = no sun), w = its volumetric scale
    public float4   specAaParams;              // x = specularAaEnabled, y = specularAaSigma (Tokuyoshi 2019)
    public float4   taaParams;                 // x = taaEnabled, y = temporalAlpha, zw = currentJitter (px)
    public float4   prevJitter;                // xy = prevJitter (px); source-side de-jitter
    public float4   rtShadowParams;            // x = 1 when the sun casts shadows, y = originEps, z = normalEps
    public float4   restirParams;              // x = ReSTIR DI enabled, y = ReSTIR GI enabled, z = DI-specular
    public float4   pathTraceParams;           // x = enabled, y = samplesPerFrame, z = maxBounces, w = accumCount
    public float4   reflParams;                // x = RT reflections enabled, y = roughFadeStart, z = roughFadeEnd
    public float4x4 invViewProjRel;            // depth -> camera-relative world. APPENDED; never insert mid-struct (inline-prefix shaders desync)
    public float4x4 prevInvViewProjRel;        // prev depth -> world relative to prevCameraPos; DI temporal BASIC reprojects the previous surface
    public float4   prevCameraPos;             // xyz = last frame's camera pos; DI temporal domain view vector
    public float4   exposureParams;            // x = preExposure (in every emitter), y = history rescale, z = exposure, w = EV100
    public float4   skyParams;                 // x = cos(yaw), y = sin(yaw), z = cos(sun angular radius), w = env cube bound
    public float4   sunDisk;                   // xyz = pre-exposed sun disk radiance (camera rays only), w = 1 if a sun exists
    public float4   sunToward;                 // xyz = unit direction toward the sun
    public uint4    geomTable;                 // xy = RT geometry-table address (lo, hi; 0 before a TLAS); z = seed frame
    public uint4    cacheTable;                // radiance cache: xy = keys, zw = resolved entries (addresses lo, hi)
    public uint4    cacheParams;               // x = capacity (0 = off), y = CACHE_* flags, z = level bias (int), w = min samples
    public float4   cacheAnchor;               // xyz = anchor camera of the frame's update, w = scene scale (voxels per metre)
    public uint4    envTable;                  // xy = environment importance table address, zw = its equirect size
    public float4   internalSize;              // xy = render extent (= viewportSize), zw = 1 / xy
    public float4   outputSize;                // xy = display extent (post chain, overlays), zw = 1 / xy
    public float4   upscaleParams;             // raster texture mip bias: x = default, y = materials without sharp mips (RasterMipBias)
}

[[vk::binding(0, 0)]] public ConstantBuffer<GlobalUniforms> ubo;

// invariant: every world <-> clip conversion subtracts the camera position first. With the translation inside a float32
// matrix, depth and unprojection are off by centimetres 75 m from the world origin (the error grows with |camera| / near),
// and a ray starts behind its own wall. Every raster pass shares WorldToClip because they compare depth.
// see arch/rendering-pipeline.md
public float4 WorldToClip(float3 x)     { return mul(ubo.viewProjRel,     float4(x - ubo.cameraPos,         1.0)); }
public float4 PrevWorldToClip(float3 x) { return mul(ubo.prevViewProjRel, float4(x - ubo.prevCameraPos.xyz, 1.0)); }

public float3 ClipToWorldRel(float4x4 invRel, float3 ndc)
{
    const float4 h = mul(invRel, float4(ndc, 1.0));
    return h.xyz / h.w;
}
public float3 ClipToWorld(float3 ndc)     { return ubo.cameraPos         + ClipToWorldRel(ubo.invViewProjRel,     ndc); }
public float3 PrevClipToWorld(float3 ndc) { return ubo.prevCameraPos.xyz + ClipToWorldRel(ubo.prevInvViewProjRel, ndc); }

// Unit view ray through a screen position (ndc.xy).
public float3 CameraRayDir(float2 ndc) { return normalize(ClipToWorldRel(ubo.invViewProjRel, float3(ndc, 1.0))); }

// Remove TAA sub-pixel jitter from a world-reconstruction UV: the jittered depth samples a wobbling
// sub-pixel point each frame, and feeding that wobble into ReSTIR reservoir reuse + ray origins is what
// flickers under TAA. Reconstructing on the un-jittered pixel centre makes a static scene map to the same
// world point every frame. Raster stays jittered (edge AA); the RT lighting is low-frequency + denoised +
// remodulated at the jittered shading point, so this costs no AA. jitterPx = ubo.taaParams.zw (current) or
// ubo.prevJitter.xy (previous). Zero jitter (TAA off / PathTrace) -> passthrough. see arch/rendering-pipeline.md
public float2 DejitterReconUV(float2 uv, float2 jitterPx)
{
    return (ubo.viewportSize.x > 0.0) ? (uv - jitterPx / ubo.viewportSize) : uv;
}

// Every sky lookup takes a world direction through the scene sky's yaw (SceneEnvironment.sky.rotationDeg), so a
// rotation needs no re-bake. The extracted sun is placed at the inverse rotation (RenderSnapshot.cpp).
public float3 SkyDir(float3 w)
{
    const float c = ubo.skyParams.x, s = ubo.skyParams.y;
    return float3(c * w.x + s * w.z, w.y, -s * w.x + c * w.z);
}

// The visible sun disk, for camera rays only: lighting takes the sun as the analytic directional light.
public float3 SunDisk(float3 w)
{
    return (ubo.sunDisk.w > 0.0 && dot(w, ubo.sunToward.xyz) >= ubo.skyParams.z) ? ubo.sunDisk.xyz : float3(0.0);
}
