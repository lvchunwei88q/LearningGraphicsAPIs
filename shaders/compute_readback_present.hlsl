// ---------------------------------------------------------------------------
// compute_readback_present.hlsl —— D3D12 与 Vulkan 共享（编译为 DXIL 与 SPIR-V）。
//
// compute_buffer_readback 的呈现部分。计算 pass 运行并验证一次，之后每帧这个
// 全屏三角形把 1024 元素输出缓冲画成 32x32 色块网格。它故意很简单：
// demo 的重点是 GPU -> CPU 回读和数值比较，而不是画面，但 --screenshot /
// --self-test 仍需要真实像素。
//
//   * 没有顶点缓冲、没有索引缓冲、没有输入布局：VSMain 使用 SV_VertexID (0..2) 构建
//     一个全屏三角形，与 render_to_texture_present.hlsl 完全一样。
//   * 绑定：t0 gOutput —— 同一个输出缓冲的 StructuredBuffer<float4> 只读视图，
//     计算着色器曾通过 u0 写入它（D3D12：同一 shader 可见 CBV_SRV_UAV 堆中的
//     第二个 SRV 描述符；Vulkan 约定：set 0 binding 0 只读存储缓冲）。
//   * 没有常量，没有采样器：网格固定 32x32 格，每格映射到一个元素
//     index = cell.y * 32 + cell.x。
//   * 仅用于显示的通道映射：saturate(v.rgb * 0.08 + 0.45)。验证比较的是
//     原始 float4 值，绝不是这些显示颜色。
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::binding(0, 0)]] StructuredBuffer<float4> gOutput : register(t0);
#else
StructuredBuffer<float4> gOutput : register(t0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // 全屏三角形：id 0 -> uv(0,0)，id 1 -> uv(2,0)，id 2 -> uv(0,2)。
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));
    VSOutput output;
    output.uv = uv;
    // uv (0,0) 是左上角：clip (-1, +1)；uv (1,1) 是右下角：clip (+1, -1)。
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 32 x 32 格 = 1024 个元素。min() 把下/右边缘（以及屏幕外三角形顶点的
    // uv > 1）钳制到最后一格，使 index 永远不离开 [0, 1023]。
    const uint2 cell = min((uint2)(input.uv * 32.0f), uint2(31u, 31u));
    const uint index = cell.y * 32u + cell.x;
    const float4 value = gOutput[index];

    // 仅用于显示的映射：把计算值（大约 -4..9）映射到 0..1。
    const float3 color = saturate(value.rgb * 0.08f + 0.45f);
    return float4(color, 1.0f);
}