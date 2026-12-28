// ---------------------------------------------------------------------------
// blending_msaa.hlsl — shared by both D3D12 and Vulkan (compiled once into DXIL and SPIR-V).
//
// One shader pair (VSMain / PSMain) is used by BOTH passes of the blending + MSAA example:
//   pass 1 (opaque)      : rotating cube, alpha = 1.0, PSO has blending OFF and depth-write ON
//   pass 2 (transparent) : four view-aligned semi-transparent quads, alpha < 1, PSO has
//                          SRC_ALPHA/INV_SRC_ALPHA blending ON and depth-write OFF
// Why one HLSL file instead of separate opaque/transparent shaders: blending and depth-write are
// fixed-function pipeline state (PSO / VkPipelineColorBlendAttachmentState), not shader logic. The
// VS only transforms position by the MVP and forwards an RGBA color; the PS only returns that
// color. Both passes therefore share this code, the VertexPCA layout (POSITION + COLOR float4) and
// the b0 mvp constant. The only difference at draw time is which PSO is bound and which mvp the
// CPU uploads (cube = P*V*R*S, quads = P*V because their vertices are already in world space).
//
// Constants:
//   b0 "Transform" holds { float4x4 mvp } (64 bytes).
//     D3D12 : root constants (SetGraphicsRoot32BitConstants, 16 DWORDs)
//     Vulkan: push constant block (vkCmdPushConstants, 64 bytes, VK_SHADER_STAGE_VERTEX_BIT)
//   SPIRV_PUSH_CONSTANTS is defined only for the SPIR-V pass (Vulkan-only attribute).
//
// Matrix convention (same as depth_test.hlsl): the CPU uploads a row-major float4x4; HLSL's
// default column-major reads it transposed, so mul(float4(pos, 1), mvp) is the CPU's M * v.
//
// Alpha and MSAA:
//   PSMain outputs float4(color.rgb, color.a). The blend unit multiplies the source color by the
//   source alpha (SRC_ALPHA) and scales the destination by (1 - SRC_ALPHA), so a pixel covered by
//   several quads accumulates them in draw order (far -> near). With 4x MSAA the color target has
//   4 samples per pixel: the rasterizer produces a coverage mask for each triangle (diagonal edges
//   are covered only partially), the PS runs once per pixel (no SV_SampleIndex), and resolve
//   averages the 4 samples at the end. Blending is applied per covered sample; alpha-to-coverage
//   is OFF in the PSO, so alpha only drives the blend equation (A2C would turn alpha into extra
//   coverage instead of using it in the blend, which is a different feature).
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // VertexPCA.position: float3
    float4 color    : COLOR;    // VertexPCA.color: float4 RGBA (alpha = 1 for opaque geometry)
};

struct VSOutput {
    float4 position : SV_Position;
    float4 color    : COLOR;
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

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // Straight (non-premultiplied) alpha out: the blend state expects SRC_ALPHA / INV_SRC_ALPHA.
    return input.color;
}