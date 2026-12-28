// ---------------------------------------------------------------------------
// compute_plasma.hlsl — shared compute shader for D3D12 and Vulkan (cs_6_0 / SPIR-V compute).
//
// One [numthreads(8,8,1)] compute shader fills an RGBA8_UNORM 1280x720 UAV texture with an
// animated plasma pattern plus coordinate rulers; the existing fullscreen present pass
// (shaders/render_to_texture_present.hlsl) then samples that same texture as an SRV and draws it
// to the back buffer. There is no vertex buffer, no rasterizer input and no viewport in the
// compute pass itself.
//
// Interface:
//   Constants b0 ComputeParams (16 bytes, compute stage):
//       float time     offset 0  : seconds (same FrameInfo::time as every other demo; --freeze-time pins it)
//       float width    offset 4  : texture width in pixels  (1280)
//       float height   offset 8  : texture height in pixels (720)
//       float padding  offset 12 : unused (keeps the block a clean 4 floats)
//     D3D12 : root constants (SetComputeRoot32BitConstants, 4 DWORDs)
//     Vulkan: push constants (vkCmdPushConstants, 16 bytes, VK_SHADER_STAGE_COMPUTE_BIT)
//   Output u0 gOutput : RWTexture2D<float4>, RGBA8_UNORM 1280x720
//     D3D12 : UAV descriptor in a descriptor table (root parameter 1)
//     Vulkan: descriptor set 0, binding 0 (STORAGE_IMAGE)
//   Why RGBA8_UNORM: it is the same format as render_to_texture's offscreen color target, so the
//   unmodified POINT/CLAMP present shader samples it with no format changes; stores are clamped
//   to [0,1] automatically (no manual float clamp), and 8-bit quantization is invisible on smooth
//   plasma gradients. A half-float target (R16G16B16A16_FLOAT) would only add bandwidth.
//
// Dispatch geometry: 1280 / 8 = 160 and 720 / 8 = 90 are both exact (720 = 8 * 90, no partial
// group row), so Dispatch(160, 90, 1) launches exactly 160*90*64 = 921,600 threads = 1280*720
// pixels and every thread is in range; there is NO out-of-bounds row for 1280x720.
// The bounds guard below is purely defensive for other window sizes: Dispatch GroupsX/GroupsY in
// C++ use ceil(size / 8), so a size not divisible by 8 would launch extra threads; those threads
// return immediately and do NOT write (skip, not clamp — no pixel outside the texture is ever
// addressed). For the fixed 1280x720 window the guard never triggers.
// Pixel mapping: dispatchThreadId.xy is the integer texel coordinate (0,0) = top-left, x right,
// y down. The coordinate rulers (bright ticks along the top and left edges + white origin square
// at pixel (0,0)) make a flipped or swapped gid->pixel mapping obvious in a screenshot.
// ---------------------------------------------------------------------------

struct ComputeParams {
    float time;
    float width;
    float height;
    float padding;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<ComputeParams> Params : register(b0);
// Explicit set/binding for Vulkan: storage image at set 0 binding 0.
// [[vk::image_format("rgba8")]] is REQUIRED here: without it dxc's SPIR-V backend types an
// RWTexture2D<float4> as Rgba32f, which does not match the RGBA8_UNORM storage image view the
// host creates. With it the SPIR-V image format is Rgba8 (VK_FORMAT_R8G8B8A8_UNORM).
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> gOutput : register(u0);
#else
ConstantBuffer<ComputeParams> Params : register(b0);
RWTexture2D<float4> gOutput : register(u0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint2 pixel = dispatchThreadId.xy;
    const uint width = (uint)Params.width;
    const uint height = (uint)Params.height;
    if (pixel.x >= width || pixel.y >= height) {
        return; // out-of-range threads for non-multiple-of-8 sizes
    }

    // Pixel-center UV: (0.5/width, 0.5/height) at top-left, v grows downward.
    const float2 uv = (float2(pixel) + 0.5f) / float2(Params.width, Params.height);
    const float aspect = Params.width / Params.height;
    // Aspect-corrected position centered on the screen: |p.y| <= 0.5, |p.x| <= 0.5 * aspect.
    const float2 p = float2((uv.x - 0.5f) * aspect, uv.y - 0.5f);
    const float r = length(p);
    const float angle = atan2(p.y, p.x);
    const float t = Params.time;

    // Plasma: concentric rings (r * 36) warped by a four-lobe angular term; time moves the rings
    // inward/outward (-t * 2.5) and slowly rotates the lobes (+t * 0.7). Three cosine phases 120
    // degrees apart cycle through rainbow colors; 0.5 + 0.5*cos stays inside [0, 1].
    const float v = r * 36.0f - t * 2.5f + 3.0f * sin(angle * 4.0f + t * 0.7f);
    float3 color = 0.5f + 0.5f * cos(v + float3(0.0f, 2.0943951f, 4.1887902f));

    // Coordinate reference rulers (integer math, identical on both backends):
    //   * top edge   : 3 px wide x 12 px tall yellow ticks every 64 px in x
    //   * left edge  : 12 px wide x 3 px tall yellow ticks every 64 px in y
    //   * origin     : 16 x 16 white square at pixel (0,0) = top-left
    // They double as a pixel coordinate scale in the frozen screenshot.
    const bool topTick = (pixel.y < 12u) && ((pixel.x % 64u) < 3u);
    const bool leftTick = (pixel.x < 12u) && ((pixel.y % 64u) < 3u);
    const bool origin = (pixel.x < 16u) && (pixel.y < 16u);
    if (origin) {
        color = float3(1.0f, 1.0f, 1.0f); // white origin marker
    } else if (topTick || leftTick) {
        color = float3(1.0f, 0.90f, 0.20f); // warm yellow ticks
    }

    gOutput[pixel] = float4(saturate(color), 1.0f);
}