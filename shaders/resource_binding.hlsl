// ---------------------------------------------------------------------------
// 资源绑定测试用的着色器（和 triangle.hlsl 完全独立，互不影响）
//
// 和最小三角形版的区别：顶点不再靠 SV_VertexID 现算，而是从顶点缓冲读，
// 并且多了两个常量入口 —— 这就是"资源绑定"要验证的东西。
//
//   b0 gFrame : 每帧可变的 offset/scale
//               D3D12 : 根常量（SetGraphicsRoot32BitConstants）
//               Vulkan: push constant（vkCmdPushConstants）
//   b1 gScene : 固定着色 tint
//               D3D12 : CBV 描述符表（描述符堆里一个 CBV）
//               Vulkan: uniform buffer（descriptor set, binding 1）
//
// SPIRV_PUSH_CONSTANTS 只在编 SPIR-V 那趟定义：push constant 是 Vulkan 独有概念，
// 用 [[vk::push_constant]] 标注，DXIL 编译不认这个属性。
// ---------------------------------------------------------------------------

struct VSInput {
    float2 position : POSITION; // 语义名，D3D12 的 InputLayout 靠它匹配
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

// dxc 把 register(bN) 映射成 SPIR-V 的 binding N，所以 Vulkan 那边描述符用 binding 1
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
