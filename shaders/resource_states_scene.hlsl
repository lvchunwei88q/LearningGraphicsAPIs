// ---------------------------------------------------------------------------
// resource_states_scene.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// resource_states 示例的 PASS 1：把 depth_test 的旋转立方体画进离屏
// RGBA8_UNORM 纹理（本示例演示状态循环的那张纹理）。
//
// 顶点输入 : POSITION float3 + COLOR float3（common::VertexPC，步长 24）
// 常量 b0  : Transform { float4x4 mvp } —— 64 字节，VERTEX 阶段
//             D3D12 : root constants（16 个 DWORD）
//             Vulkan: push constants（64 字节，VK_SHADER_STAGE_VERTEX_BIT）
// 输出      : SV_Target0 = 顶点颜色（alpha 1），渲染到 R8G8B8A8_UNORM
//
// 矩阵约定（与其他示例相同）：CPU 原样上传 CommonMath 的行主序矩阵；
// HLSL 默认列主序 cbuffer 会把它转置读出，所以 mul(rowVec, mvp) 等于
// CPU 的列向量 M * v。
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // common::VertexPC，偏移 0
    float3 color    : COLOR;    // common::VertexPC，偏移 12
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