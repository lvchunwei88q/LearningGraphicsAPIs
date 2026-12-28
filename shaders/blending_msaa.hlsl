// ---------------------------------------------------------------------------
// blending_msaa.hlsl —— D3D12 与 Vulkan 共用（编译为 DXIL 和 SPIR-V）。
//
// 一对着色器（VSMain / PSMain）同时用于 blending + MSAA 示例的两个 pass：
//   pass 1（不透明）    ：旋转立方体，alpha = 1.0，PSO 关闭混合并开启深度写入
//   pass 2（透明）      ：四个面向视图的半透明四边形，alpha < 1，PSO 开启
//                          SRC_ALPHA/INV_SRC_ALPHA 混合并关闭深度写入
// 为什么是一个 HLSL 文件而不是分开的不透明/透明着色器：混合与深度写入是
// 固定功能管线状态（PSO / VkPipelineColorBlendAttachmentState），不是着色器逻辑。
// VS 只用 MVP 变换位置并传出 RGBA 颜色；PS 只返回该颜色。两个 pass 因此共享
// 这段代码、VertexPCA 布局（POSITION + COLOR float4）和 b0 mvp 常量。绘制时
// 唯一的区别是绑定哪个 PSO 以及 CPU 上传哪个 mvp（立方体 = P*V*R*S，四边形 = P*V，
// 因为它们的顶点已在世界空间）。
//
// 常量：
//   b0 "Transform" 保存 { float4x4 mvp }（64 字节）。
//     D3D12 ：根常量（SetGraphicsRoot32BitConstants，16 个 DWORD）
//     Vulkan：push constant 块（vkCmdPushConstants，64 字节，VK_SHADER_STAGE_VERTEX_BIT）
//   SPIRV_PUSH_CONSTANTS 只在 SPIR-V 编译时定义（Vulkan 专用属性）。
//
// 矩阵约定（同 depth_test.hlsl）：CPU 上传行主序 float4x4；HLSL 默认列主序
// 读出转置形式，因此 mul(float4(pos, 1), mvp) 等于 CPU 的 M * v。
//
// Alpha 与 MSAA：
//   PSMain 输出 float4(color.rgb, color.a)。混合单元把源颜色乘以源 alpha（SRC_ALPHA），
//   把目标乘以 (1 - SRC_ALPHA)，因此被多个四边形覆盖的像素按绘制顺序（远 -> 近）累积。
//   4x MSAA 下颜色目标每像素有 4 个采样：光栅化器为每个三角形生成覆盖掩码（对角边
//   只有部分覆盖），PS 每像素运行一次（无 SV_SampleIndex），最后 resolve 平均 4 个采样。
//   混合按被覆盖的采样应用；PSO 中 alpha-to-coverage 关闭，因此 alpha 只驱动混合方程
//   （A2C 会把 alpha 变成额外覆盖而不是用于混合，那是另一个特性）。
// ---------------------------------------------------------------------------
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
    // 直通（非预乘）alpha 输出：混合状态期望 SRC_ALPHA / INV_SRC_ALPHA。
    return input.color;
}