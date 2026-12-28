// ---------------------------------------------------------------------------
// Shader for the resource binding test (completely independent of triangle.hlsl)
//
// Difference from the minimal triangle version: vertices no longer come from SV_VertexID,
// but are read from a vertex buffer, and there are two constant entry points —
// which is exactly what "resource binding" is meant to verify.
//
//   b0 gFrame : per-frame variable offset/scale
//               D3D12 : root constants (SetGraphicsRoot32BitConstants)
//               Vulkan: push constant (vkCmdPushConstants)
//   b1 gScene : fixed shading tint
//               D3D12 : CBV descriptor table (one CBV in a descriptor heap)
//               Vulkan: uniform buffer (descriptor set, binding 1)
//
// SPIRV_PUSH_CONSTANTS is only defined for the SPIR-V pass: push constants are a Vulkan-only
// concept, marked with [[vk::push_constant]], which the DXIL compiler does not understand.
// ---------------------------------------------------------------------------

struct VSInput {
    float2 position : POSITION; // semantic name, matched by the D3D12 InputLayout
    float3 color    : COLOR;
};

struct VSOutput {
    float4 position : SV_Position;
    float3 color    : COLOR;
};

struct FrameData {
    float2 offset;
    float2 scale;
};

struct SceneData {
    float4 tint;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]] ConstantBuffer<FrameData> gFrame : register(b0);
#else
ConstantBuffer<FrameData> gFrame : register(b0);
#endif

// dxc maps register(bN) to SPIR-V binding N, so the Vulkan descriptor uses binding 1
ConstantBuffer<SceneData> gScene : register(b1);

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = float4(input.position * gFrame.scale + gFrame.offset, 0.0f, 1.0f);
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    return float4(input.color * gScene.tint.rgb, 1.0f);
}