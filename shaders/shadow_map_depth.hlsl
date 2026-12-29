// ---------------------------------------------------------------------------
// shadow_map_depth.hlsl —— 阴影 pass（仅深度），D3D12 与 Vulkan 共用。
//
// shadow_map 示例的 PASS 1 从光源视角渲染场景：
//   * 完全没有颜色目标；唯一输出是深度，存入 1024x1024 D32_FLOAT
//     阴影贴图，清屏为 1.0（最远）；
//   * VSMain 用 lightViewProj * world 把物体空间顶点投影到光源裁剪空间
//     （两个矩阵都来自下面的 b0 常量块）；
//   * 深度测试 LESS + 深度写入开启，逐 texel 保留离光源最近的片元深度
//     —— 主 pass 比较的就是这个存下来的深度；
//   * PSMain 永远不会绑定到 PSO：它存在只是因为本项目的 add_shader_set()
//     会把每个 HLSL 文件编译成一对 vs/ps（D3D12 用仅 VS 的 PSO，PS = null；
//     Vulkan 用仅顶点阶段的 pipeline）。
//
// 常量（与 shadow_map.hlsl 完全一致）：
//   b0 "ShadowConstants" = 192 字节 = 3 个 float4x4 矩阵
//     viewProj      : 相机 view * projection       （这里不用，主 pass 的 VS 用）
//     lightViewProj : 光源 view * orthographic      （这里使用）
//     world         : 每个物体的模型矩阵             （这里使用）
//   D3D12 : root constants，SetGraphicsRoot32BitConstants(0, 48, &constants, 0)
//   Vulkan: push constant 块，192 字节，VK_SHADER_STAGE_VERTEX_BIT
//
// 矩阵约定：与项目里每个 demo 相同（CommonMath.h）：CPU 按行主序存储
// float4x4 并原样上传字节；HLSL 默认列主序布局会按转置读取，因此行向量
// 乘法 mul(float4(pos, 1), M) 等价于 CPU 的列向量 M * pos。
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // ShadowVertex.position（偏移 0）
    float3 color    : COLOR;    // 这里不用；保留以便阴影与主 PSO 共用同一输入布局
    float3 normal   : NORMAL;   // 这里不用
};

struct ShadowConstants {
    float4x4 viewProj;
    float4x4 lightViewProj;
    float4x4 world;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<ShadowConstants> Constants : register(b0);
#else
ConstantBuffer<ShadowConstants> Constants : register(b0);
#endif

float4 VSMain(VSInput input) : SV_Position {
    // 光源裁剪坐标 = lightViewProj * world * position（行向量形式：mul(v, M)）。
    const float4 worldPos = mul(float4(input.position, 1.0f), Constants.world);
    return mul(worldPos, Constants.lightViewProj);
}

float4 PSMain() : SV_Target {
    // 永远不会绑定（阴影 PSO 没有像素着色器）。占位返回，让 dxc 能编译 ps profile。
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}