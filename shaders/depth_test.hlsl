// ---------------------------------------------------------------------------
// depth_test.hlsl —— D3D12 与 Vulkan 共用（一次编译为 DXIL，一次编译为 SPIR-V）。
//
// 本示例增加了绘制旋转 3D 立方体（而非平面三角形）所需的三样东西：
//   1. 顶点缓冲 + 索引缓冲（8 个顶点、36 个 uint16 索引），不再用 SV_VertexID。
//   2. MVP 矩阵（model * view * projection），把立方体投影到裁剪空间。
//   3. D32_FLOAT 深度缓冲，使 GPU 每像素保留最近片元（深度测试 + 写入）。
//
// 常量：
//   b0 "Transform" 保存 { float4x4 mvp }（64 字节）。
//     D3D12 : 根常量（SetGraphicsRoot32BitConstants，16 个 DWORD；不需要 CBV 描述符）
//     Vulkan: push constant 块（vkCmdPushConstants，64 字节；SPIRV_PUSH_CONSTANTS 添加属性）
//   SPIRV_PUSH_CONSTANTS 只为 SPIR-V 编译定义，与 resource_binding.hlsl 一致，
//   因为 [[vk::push_constant]] 是 Vulkan 专用属性，DXIL 编译器不认识。
//
// 矩阵约定：CPU（CommonMath.h）按行主序存储 float4x4，并把同样的 64 字节上传给两个后端。
// HLSL 默认列主序布局会转置读取，因此左乘行向量 —— mul(float4(pos, 1), mvp) ——
// 等价于 CPU 的列向量 M * v。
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
    // 行向量相乘：见文件顶部的矩阵约定说明。
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 暂不支持光照或纹理：逐顶点 RGB 颜色直接透传。
    return float4(input.color, 1.0f);
}