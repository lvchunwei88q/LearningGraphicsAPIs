// ---------------------------------------------------------------------------
// deferred_mrt_lighting.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// deferred_mrt 示例的 pass 2：全屏三角形（SV_VertexID，无顶点缓冲）
// 把 G-buffer 纹理 + 深度作为 SRV 读入，并把光照结果写到后备缓冲。
//
// G-buffer 的 SRV 绑定（两端固定契约）：
//   t0 / set 0 binding 0 : gAlbedo   R8G8B8A8_UNORM      pass 1 的 SV_Target0
//   t1 / set 0 binding 1 : gNormal   R16G16B16A16_FLOAT  pass 1 的 SV_Target1（n * 0.5 + 0.5）
//   t2 / set 0 binding 2 : gDepth    对 pass 1 的 D32_FLOAT 深度建 R32_FLOAT SRV 视图
//   s0 / set 0 binding 3 : gSampler  POINT 过滤，CLAMP 寻址
// D3D12 把 s0 作为根签名里的静态采样器绑定；Vulkan 在描述符集里放一个采样器对象。
// POINT + CLAMP 让 1280x720 的全屏 pass 实现 1:1 的 texel 查找。
//
// 输出布局（固定契约）：
//   uv.x < 0.50  ：对 G-buffer 法线与 albedo 做平行光照
//   uv.x >= 0.50 ：深度可视化（线性化深度映射到 蓝 -> 暖色 的渐变）
// 右半边是直观证据，证明深度确实从 DEPTH_WRITE -> PIXEL_SHADER_RESOURCE 迁移
// 并作为 SRV 被采样；左半边展示由另外两个 G-buffer 附件重建出的光照。
//
// 光照常量（保持字面量，让 DXIL 与 SPIR-V 折叠出完全相同的数值）：
//   光照方向  = normalized (0.6, 0.7, 0.4) = (0.597022, 0.696526, 0.398015)
//   ndl       = saturate(dot(normal, lightDir))
//   lit       = albedo * (0.20 + 0.80 * ndl)
// 深度线性化（右手系，D3D 深度范围 0..1，near = 0.1，far = 100）：
//   linearDepth = (near * far) / (far - rawDepth * (far - near))
//   depthT      = saturate(linearDepth / 8.0)
//   depthColor  = lerp(float3(0.05, 0.10, 0.22), float3(0.70, 0.62, 0.38), depthT)
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::binding(0, 0)]] Texture2D<float4> gAlbedo : register(t0);
[[vk::binding(1, 0)]] Texture2D<float4> gNormal : register(t1);
[[vk::binding(2, 0)]] Texture2D<float>  gDepth  : register(t2);
[[vk::binding(3, 0)]] SamplerState      gSampler : register(s0);
#else
Texture2D<float4> gAlbedo : register(t0);
Texture2D<float4> gNormal : register(t1);
Texture2D<float>  gDepth  : register(t2);
SamplerState      gSampler : register(s0);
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
    const float3 albedo = gAlbedo.SampleLevel(gSampler, input.uv, 0.0f).rgb;
    const float3 encodedNormal = gNormal.SampleLevel(gSampler, input.uv, 0.0f).rgb;
    const float rawDepth = gDepth.SampleLevel(gSampler, input.uv, 0.0f);

    // 解码以 n * 0.5 + 0.5 形式存放在 FP16 G-buffer 附件里的世界空间法线。
    const float3 normal = encodedNormal * 2.0f - 1.0f;
    const float3 lightDir = float3(0.597022f, 0.696526f, 0.398015f);
    const float ndl = saturate(dot(normal, lightDir));
    const float3 litColor = albedo * (0.20f + 0.80f * ndl);

    // 右手系 D3D 透视深度（0 = 近，1 = 远）-> 到相机的线性距离。
    const float kNear = 0.1f;
    const float kFar = 100.0f;
    const float linearDepth = (kNear * kFar) / (kFar - rawDepth * (kFar - kNear));
    const float depthT = saturate(linearDepth / 8.0f);
    const float3 depthColor = lerp(float3(0.05f, 0.10f, 0.22f),
                                   float3(0.70f, 0.62f, 0.38f), depthT);

    const float3 finalColor = (input.uv.x < 0.50f) ? litColor : depthColor;
    return float4(finalColor, 1.0f);
}