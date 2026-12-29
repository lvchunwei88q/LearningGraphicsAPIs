// ---------------------------------------------------------------------------
// resource_states_compute.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// Optional UAV step of the resource_states example: a compute shader writes the offscreen
// R8G8B8A8_UNORM texture in place through a UAV after the texture was transitioned to
// UNORDERED_ACCESS. Each thread handles one texel and applies a deterministic warm tint:
//   out.rgb = in.rgb * 0.8 + (0.10, 0.04, 0.00);  out.a = 1
// Reading and writing the same texel in one thread is race-free; a D3D12 UAV barrier is issued
// after Dispatch before the texture is transitioned back to PIXEL_SHADER_RESOURCE.
//
// Bindings (fixed contract for both backends):
//   u0 / set 0 binding 0 : gTarget RWTexture2D<float4> (R8G8B8A8_UNORM UAV)
//   b0                   : ComputeParams { uint width; uint height; } — 8 bytes
//                          D3D12 : root constants (2 DWORDs)
//                          Vulkan: push constants (8 bytes, VK_SHADER_STAGE_COMPUTE_BIT)
// Thread group size: [numthreads(8, 8, 1)]; CPU dispatches ceil(width/8) x ceil(height/8) x 1
// (1280x720 -> 160x90x1); the bounds check keeps the shader correct for any window size.
// ---------------------------------------------------------------------------

struct ComputeParams {
    uint width;
    uint height;
};

#if defined(SPIRV_PUSH_CONSTANTS)
// [[vk::image_format("rgba8")]] is REQUIRED for Vulkan (same as compute_plasma.hlsl): without it
// dxc's SPIR-V backend types RWTexture2D<float4> as Rgba32f, which does not match the
// R8G8B8A8_UNORM storage image view the Vulkan host creates (validation error, undefined values).
// The D3D12 branch below is unaffected (its UAV is created as R8G8B8A8_UNORM).
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> gTarget : register(u0);
[[vk::push_constant]] ConstantBuffer<ComputeParams> Params : register(b0);
#else
RWTexture2D<float4> gTarget : register(u0);
ConstantBuffer<ComputeParams> Params : register(b0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    if (dispatchThreadId.x >= Params.width || dispatchThreadId.y >= Params.height) {
        return;
    }
    const int2 texel = int2((int)dispatchThreadId.x, (int)dispatchThreadId.y);
    const float4 color = gTarget[texel];
    gTarget[texel] = float4(color.rgb * 0.8f + float3(0.10f, 0.04f, 0.0f), 1.0f);
}