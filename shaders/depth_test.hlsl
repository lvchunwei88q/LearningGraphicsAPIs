// ---------------------------------------------------------------------------
// depth_test.hlsl — shared by both D3D12 and Vulkan (compiled once into DXIL and SPIR-V).
//
// This example adds the three things needed to draw a rotating 3D cube instead of a flat triangle:
//   1. A vertex buffer + index buffer (8 vertices, 36 uint16 indices) instead of SV_VertexID.
//   2. An MVP matrix (model * view * projection) so the cube is projected into clip space.
//   3. A D32_FLOAT depth buffer so the GPU keeps the nearest fragment per pixel (depth test + write).
//
// Constants:
//   b0 "Transform" holds { float4x4 mvp } (64 bytes).
//     D3D12 : root constants (SetGraphicsRoot32BitConstants, 16 DWORDs; no CBV descriptor needed)
//     Vulkan: push constant block (vkCmdPushConstants, 64 bytes; SPIRV_PUSH_CONSTANTS adds the attribute)
//   SPIRV_PUSH_CONSTANTS is defined only for the SPIR-V pass, exactly like resource_binding.hlsl,
//   because [[vk::push_constant]] is a Vulkan-only attribute the DXIL compiler does not understand.
//
// Matrix convention: the CPU (CommonMath.h) stores float4x4 row-major and uploads the same 64 bytes
// to both backends. HLSL's default column-major layout reads them transposed, so multiplying the row
// vector on the left — mul(float4(pos, 1), mvp) — equals the CPU's column-vector M * v.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // matched by VertexPCInputLayout (D3D12) / VertexPCAttributes (Vulkan)
    float3 color    : COLOR;
};

struct VSOutput {
    float4 position : SV_Position;
    float3 color    : COLOR;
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
    // Row-vector multiply: see the matrix convention note at the top of this file.
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // No lighting or texturing yet: the per-vertex RGB color simply passes through.
    return float4(input.color, 1.0f);
}