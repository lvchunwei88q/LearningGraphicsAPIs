// ---------------------------------------------------------------------------
// depth_test.hlsl —— D3D12 与 Vulkan 共用（同一份源码分别编译成 DXIL 和 SPIR-V）。
//
// 本例在平面三角形的基础上新增三样东西，用来画一个旋转的 3D 立方体：
//   1. 顶点缓冲 + 索引缓冲（8 个顶点、36 个 uint16 索引），不再用 SV_VertexID。
//   2. 一个 MVP 矩阵（模型 × 视图 × 投影），把立方体投影到裁剪空间。
//   3. 一张 D32_FLOAT 深度缓冲，让 GPU 每个像素只保留最近的片元（深度测试 + 深度写入）。
//
// 常量：
//   b0 "Transform" 里是 { float4x4 mvp }（64 字节）。
//     D3D12 ：根常量（SetGraphicsRoot32BitConstants，16 个 DWORD；不需要 CBV 描述符）
//     Vulkan：推送常量块（vkCmdPushConstants，64 字节；SPIRV_PUSH_CONSTANTS 负责加上该属性）
//   SPIRV_PUSH_CONSTANTS 只在编译 SPIR-V 那一遍时定义，和 resource_binding.hlsl 一样，
//   因为 [[vk::push_constant]] 是 Vulkan 专属属性，DXIL 编译器不认识它。
//
// 矩阵约定：CPU 侧（CommonMath.h）以行主序保存 float4x4，并把同样的 64 字节原样上传给两端。
// HLSL 默认按列主序解读，等于把它转置着读；所以把行向量乘在左边——
// mul(float4(pos, 1), mvp)——才等价于 CPU 侧的列向量写法 M * v。
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // 由 VertexPCInputLayout（D3D12）/ VertexPCAttributes（Vulkan）匹配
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
    // 行向量乘法：约定见本文件顶部的矩阵约定说明。
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 目前没有光照也没有贴图：逐顶点的 RGB 颜色原样传出去。
    return float4(input.color, 1.0f);
}
