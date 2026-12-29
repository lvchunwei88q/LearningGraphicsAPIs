// ---------------------------------------------------------------------------
// resource_states_scene.hlsl — shared by both D3D12 and Vulkan (compiled into DXIL and SPIR-V).
//
// PASS 1 of the resource_states example: draw the depth_test rotating cube into the offscreen
// RGBA8_UNORM texture (the texture whose state cycle this demo demonstrates).
//
// Vertex input : POSITION float3 + COLOR float3 (common::VertexPC, stride 24)
// Constants b0 : Transform { float4x4 mvp } — 64 bytes, VERTEX stage
//                D3D12 : root constants (16 DWORDs)
//                Vulkan: push constants (64 bytes, VK_SHADER_STAGE_VERTEX_BIT)
// Output       : SV_Target0 = vertex color (alpha 1), rendered into R8G8B8A8_UNORM
//
// Matrix convention (same as every other example): CPU uploads CommonMath's row-major matrix
// unchanged; HLSL's default column-major cbuffer reads it transposed, so mul(rowVec, mvp) equals
// the CPU's column-vector M * v.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // common::VertexPC, offset 0
    float3 color    : COLOR;    // common::VertexPC, offset 12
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
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    return float4(input.color, 1.0f);
}