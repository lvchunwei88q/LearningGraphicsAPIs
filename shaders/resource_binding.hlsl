// ---------------------------------------------------------------------------
// 资源绑定测试用的着色器（与 triangle.hlsl 完全独立）
//
// 与最小三角形版本的区别：顶点不再来自 SV_VertexID，而是从顶点缓冲读取；
// 并且有两个常量入口——这正是「资源绑定」要验证的内容。
//
//   b0 gFrame : 每帧变化的 offset/scale
//               D3D12 ：根常量（SetGraphicsRoot32BitConstants）
//               Vulkan：push constant（vkCmdPushConstants）
//   b1 gScene : 固定的着色色调（tint）
//               D3D12 : CBV 描述符表（描述符堆里的一个 CBV）
//               Vulkan: uniform buffer（描述符集，binding 1）
//
// SPIRV_PUSH_CONSTANTS 只在 SPIR-V 编译时定义：push constant 是 Vulkan 独有的概念，
// 用 [[vk::push_constant]] 标记，DXIL 编译器不认识它。
// ---------------------------------------------------------------------------

struct VSInput {
    float2 position : POSITION; // 语义名，D3D12 的 InputLayout 按它匹配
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

// dxc 会把 register(bN) 映射为 SPIR-V 的 binding N，所以 Vulkan 描述符用的是 binding 1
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