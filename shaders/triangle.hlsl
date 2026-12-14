// ---------------------------------------------------------------------------
// 一份 HLSL，两个编译目标（由 CMake 在构建时用 dxc 编两次）：
//
//   D3D12 : dxc -T vs_6_0 -E VSMain  triangle.hlsl -Fo triangle.vs.cso   （DXIL 字节码）
//   Vulkan: dxc -T vs_6_0 -E VSMain -spirv triangle.hlsl -Fo triangle.vs.spv （SPIR-V）
//
// 说明：
//   * 顶点位置由 SV_VertexID 直接算出来，所以两个后端都不需要顶点缓冲、
//     不需要输入布局（D3D12 的 InputLayout 为空，Vulkan 的 VertexInput 全零）。
//   * SV_Position / COLOR0 这些语义 dxc 会自动映射成 SPIR-V 的 BuiltIn/Location，
//     所以同一份源码在 Vulkan 里也能跑，不需要改写成 GLSL。
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position; // 裁剪空间坐标
    float4 color    : COLOR0;      // 顶点色，插值后交给 PS
};

// 三个顶点（NDC 空间，Y 向上）
static const float2 kPositions[3] = {
    float2( 0.0f,  0.7f),   // 上
    float2( 0.7f, -0.6f),   // 右下
    float2(-0.7f, -0.6f),   // 左下
};

static const float3 kColors[3] = {
    float3(0.85f, 0.55f, 1.00f),  // 浅紫
    float3(0.35f, 0.85f, 1.00f),  // 青蓝
    float3(1.00f, 0.45f, 0.70f),  // 粉红
};

VSOutput VSMain(uint vertexID : SV_VertexID) {
    VSOutput output;
    output.position = float4(kPositions[vertexID], 0.0f, 1.0f);
    output.color = float4(kColors[vertexID], 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    return input.color;
}
