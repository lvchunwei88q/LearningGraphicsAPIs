// ---------------------------------------------------------------------------
// render_to_texture_present.hlsl —— D3D12 与 Vulkan 共用（编译为 DXIL 和 SPIR-V）。
//
// render_to_texture 示例的 PASS 2：一个全屏三角形，采样离屏颜色纹理并写入后台缓冲。
//
//   * 没有顶点缓冲、没有索引缓冲、没有输入布局：VSMain 接收范围为 0..2 的 SV_VertexID，
//     即时计算裁剪位置和 UV（D3D12 DrawInstanced(3, 1, 0, 0) <->
//     Vulkan vkCmdDraw(3, 1, 0, 0)）。
//        id 0 -> uv (0, 0) -> clip (-1,  1)  左上
//        id 1 -> uv (2, 0) -> clip ( 3,  1)  右边缘，位于视口外
//        id 2 -> uv (0, 2) -> clip (-1, -3)  下边缘，位于视口外
//     一个三角形覆盖整个视口（不会出现两三角形四边形可能产生的对角接缝），
//     屏幕下方区域的 UV 仍被钳制到纹理边缘。
//     UV 原点在左上角、v 向下增长，匹配离屏 RGBA8 渲染目标。
//   * 常量：无。该 pass 所需的一切都在资源绑定和 vertex id 中。
//   * 纹理：t0 gOffscreen —— RGBA8_UNORM 1280x720，pass 1 的渲染目标
//               D3D12 ：shader-visible 描述符表（根参数 0）中的 SRV
//               Vulkan：描述符 set 0，binding 0（SAMPLED_IMAGE）
//   * 采样器：s0 gSampler —— POINT 过滤，U/V 上 CLAMP 寻址
//               D3D12 ：烘焙进根签名的静态采样器（没有采样器堆）
//               Vulkan：描述符 set 0，binding 1（SAMPLER）
//     为什么用 POINT + CLAMP：离屏纹理和后台缓冲都是 1280x720，因此
//     present pass 是 1:1 拷贝（每个屏幕像素映射到一个纹素中心）。最近邻过滤
//     逐字复现渲染出的纹素而不混合邻居，CLAMP 则让屏幕外三角形顶点的 uv > 1
//     保持在边界而不是回绕。（缩放 UI 的 blit 才会选择 LINEAR。）
// ---------------------------------------------------------------------------
//     would choose LINEAR instead.)
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
// 为 Vulkan 显式指定描述符集 / 绑定（布局与 texture_sampling.hlsl 相同）：
// 离屏颜色在 set 0 binding 0（SAMPLED_IMAGE），采样器在 set 0 binding 1（SAMPLER）。
[[vk::binding(0, 0)]] Texture2D<float4> gOffscreen : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
Texture2D<float4> gOffscreen : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // 全屏三角形的 vertex-id 技巧：
    //   id 0 -> (0, 0), id 1 -> (2, 0), id 2 -> (0, 2)。
    // （C 风格转换：dxc 不接受 HLSL 中的 C++ static_cast。）
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));

    VSOutput output;
    output.uv = uv;
    // uv (0,0) 是屏幕左上角：clip (-1, +1)；uv (1,1) 是右下角：(+1, -1)。
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float4 texel = gOffscreen.Sample(gSampler, input.uv);
    // 像 texture_sampling.hlsl 一样强制 alpha 为 1；本 PSO 关闭混合。
    return float4(texel.rgb, 1.0f);
}