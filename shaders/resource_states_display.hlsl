// ---------------------------------------------------------------------------
// resource_states_display.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// resource_states 示例的 PASS 2（以及计算 pass 之后的最终显示）：
// 全屏 SV_VertexID 三角形把离屏 RGBA8_UNORM 纹理作为 SRV 采样，
// 并输出简单的逐通道取反到后备缓冲。
//
// 绑定（两端固定契约）：
//   t0 / set 0 binding 0 : gSource  R8G8B8A8_UNORM 纹理（pass 1 的渲染目标，之后是 SRV）
//   s0 / set 0 binding 1 : gSampler POINT 过滤，CLAMP 寻址
// D3D12 把 s0 作为静态采样器烘焙进根签名；Vulkan 在描述符集里放一个采样器对象。
// 全屏 pass 是 1:1 的（1280x720 -> 1280x720），没有任何常量。
//
// 处理：out.rgb = 1 - texel.rgb（alpha 强制为 1）。这样在抓取的帧里，
// 第一次显示（copy/UAV/compute 循环之前）与最终显示（计算着色器
// 原地给离屏纹理上色之后）之间的差别一目了然。
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::binding(0, 0)]] Texture2D<float4> gSource : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
Texture2D<float4> gSource : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // 由顶点 id 生成全屏三角形（与 render_to_texture_present.hlsl 相同的技巧）：
    // id 0 -> uv (0,0)，id 1 -> uv (2,0)，id 2 -> uv (0,2)；uv 原点在左上角。
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));
    VSOutput output;
    output.uv = uv;
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float3 texel = gSource.SampleLevel(gSampler, input.uv, 0.0f).rgb;
    return float4(1.0f - texel, 1.0f);
}