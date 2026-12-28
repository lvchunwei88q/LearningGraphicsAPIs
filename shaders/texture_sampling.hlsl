// ---------------------------------------------------------------------------
// texture_sampling.hlsl —— D3D12 与 Vulkan 共用（编译为 DXIL 和 SPIR-V）。
//
// 本示例加入此前纯缓冲 demo 从未接触的两样东西：
//   1. 用 UV 坐标采样的 Texture2D（顶点为 position + uv，没有顶点色）。
//   2. 控制纹素过滤与寻址方式的 SamplerState：
//      LINEAR + WRAP，对应 Vulkan 中独立的 sampler 对象。
//
// 接口：
//   顶点输入 : POSITION（float3）+ TEXCOORD（float2）—— 步长 20，common::VertexPT
//   常量     : b0 Transform { float4x4 mvp }（64 字节，VERTEX）
//                D3D12 : 根常量（SetGraphicsRoot32BitConstants，16 个 DWORD）
//                Vulkan: push constants（vkCmdPushConstants，64 字节，偏移 0）
//   纹理     : t0 gTexture —— RGBA8_UNORM 64x64，UV 原点在左上，v 向下
//                D3D12 : shader-visible 描述符表中的 SRV（根参数 1）
//                Vulkan: descriptor set 0，binding 0（SAMPLED_IMAGE）
//   采样器   : s0 gSampler —— LINEAR 过滤，U/V 上为 WRAP 寻址
//                D3D12 : 烘焙进根签名的静态采样器（无堆、无绑定调用）
//                Vulkan: descriptor set 0，binding 1（SAMPLER）
//
// SPIRV_PUSH_CONSTANTS 只为 SPIR-V 编译定义（见 CMakeLists.txt）：push constants
// 和显式 [[vk::binding]] 修饰是 Vulkan 专用概念，dxc 的 DXIL 编译会拒绝。
// 显式的 set 0 绑定让 SPIR-V 接口可预测：t0 -> binding 0，
// s0 -> binding 1，因此 Vulkan 可以创建两个独立描述符绑定（image + sampler），
// 而不依赖 dxc 默认的寄存器到 binding 映射。
//
// 矩阵约定：CPU 原样上传 CommonMath 的 float4x4（64 字节）。HLSL 默认
// 列主序布局会转置读取字节，因此行向量乘法
// mul(float4(pos, 1), mvp) 等价于 CPU 的列向量 M * v（同 depth_test.hlsl）。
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
// Vulkan 显式描述符集 / 绑定：纹理在 set 0 binding 0，采样器在 set 0 binding 1。
[[vk::binding(0, 0)]] Texture2D<float4> gTexture : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
Texture2D<float4> gTexture : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(VSInput input) {
    VSOutput output;
    // 行向量相乘：见文件顶部的矩阵约定说明。
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.uv = input.uv; // passed straight through to the pixel shader
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // Texture.Sample(sampler, uv)：LINEAR 过滤混合最近四个纹素（64x64 放大到立方体
    // 表面后单元格边界平滑）；WRAP 在 0..1 边界外重复。
    const float4 texel = gTexture.Sample(gSampler, input.uv);
    // 程序纹理是不透明的；强制 alpha 为 1，使结果不依赖
    // 纹理的 alpha 通道或混合状态（与其它 demo 一样保持关闭）。
    return float4(texel.rgb, 1.0f);
}