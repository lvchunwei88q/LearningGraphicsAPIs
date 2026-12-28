// ---------------------------------------------------------------------------
// texture_sampling.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// This example adds the two pieces buffer-only demos never touch:
//   1. A Texture2D sampled with UV coordinates (position + uv vertex, no vertex color).
//   2. A SamplerState that controls how texels are filtered and addressed:
//        LINEAR + WRAP, matching a free-standing sampler object in Vulkan.
//
// Interface:
//   Vertex input : POSITION (float3) + TEXCOORD (float2) — stride 20, common::VertexPT
//   Constants    : b0 Transform { float4x4 mvp } (64 bytes, VERTEX)
//                    D3D12 : root constants (SetGraphicsRoot32BitConstants, 16 DWORDs)
//                    Vulkan: push constants (vkCmdPushConstants, 64 bytes, offset 0)
//   Texture      : t0 gTexture — RGBA8_UNORM 64x64, UV origin top-left, v pointing down
//                    D3D12 : SRV in a shader-visible descriptor table (root param 1)
//                    Vulkan: descriptor set 0, binding 0 (SAMPLED_IMAGE)
//   Sampler      : s0 gSampler — LINEAR filtering, WRAP addressing on U and V
//                    D3D12 : static sampler baked into the root signature (no heap, no bind call)
//                    Vulkan: descriptor set 0, binding 1 (SAMPLER)
//
// SPIRV_PUSH_CONSTANTS is only defined for the SPIR-V pass (see CMakeLists.txt): push constants
// and explicit [[vk::binding]] decorations are Vulkan-only concepts dxc's DXIL pass rejects.
// The explicit set 0 bindings keep the SPIR-V interface predictable: t0 -> binding 0,
// s0 -> binding 1, so Vulkan can create two separate descriptor bindings (image + sampler)
// instead of relying on dxc's default register-to-binding mapping.
//
// Matrix convention: the CPU uploads CommonMath's float4x4 unchanged (64 bytes). HLSL's default
// column-major layout reads the bytes transposed, so the row-vector multiply
// mul(float4(pos, 1), mvp) equals the CPU's column-vector M * v (same as depth_test.hlsl).
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // float3, offset 0  (common::VertexPT)
    float2 uv       : TEXCOORD; // float2, offset 12 (common::VertexPT)
};

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD;
};

struct TransformData {
    float4x4 mvp;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<TransformData> Transform : register(b0);
#else
ConstantBuffer<TransformData> Transform : register(b0);
#endif

#if defined(SPIRV_PUSH_CONSTANTS)
// Explicit descriptor set / binding for Vulkan: texture at set 0 binding 0, sampler at set 0 binding 1.
[[vk::binding(0, 0)]] Texture2D<float4> gTexture : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
Texture2D<float4> gTexture : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(VSInput input) {
    VSOutput output;
    // Row-vector multiply: see the matrix convention note at the top of this file.
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.uv = input.uv; // passed straight through to the pixel shader
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // Texture.Sample(sampler, uv): LINEAR filter blends the four nearest texels (64x64 magnified
    // onto a cube face gives smooth cell borders); WRAP repeats across the 0..1 boundary.
    const float4 texel = gTexture.Sample(gSampler, input.uv);
    // The procedural texture is opaque; force alpha to 1 so the result does not depend on the
    // texture's alpha channel or on the blend state (which stays disabled, like the other demos).
    return float4(texel.rgb, 1.0f);
}