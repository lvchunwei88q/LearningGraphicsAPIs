// ---------------------------------------------------------------------------
// cubemap_skybox_sky.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// 天空盒 pass：无顶点缓冲的全屏三角形；像素着色器用每个屏幕像素对应的
// 相机视线射线对环境 cubemap 采样。
//   顶点输入 : 无（用 0..2 的 SV_VertexID 构造三角形）
//   常量 b0  : SkyData { float4 right; float4 up; float4 forward; float4 pad; } = 64 字节，
//               VERTEX 可见（D3D12 root constants 16 个 DWORD / Vulkan push constants）
//                 right   = cameraRight * tan(fovY/2) * aspect
//                 up      = cameraTrueUp * tan(fovY/2)
//                 forward = cameraForward（已归一化）
//               因此对 NDC (x, y)：ray = forward + right * x + up * y。
//   纹理 t0  : TextureCube<float4> gEnv  （与物体 pass 同一张 cubemap）
//   采样器 s0: LINEAR，U/V/W 上 CLAMP
//
// 全屏三角形布局与 render_to_texture_present.hlsl 相同的 SV_VertexID 技巧：
//   id 0 -> uv (0,0) -> NDC (-1, +1) 左上角
//   id 1 -> uv (2,0) -> NDC (+3, +1) 右侧，超出视口
//   id 2 -> uv (0,2) -> NDC (-1, -3) 下侧，超出视口
// 该 pipeline 先画，深度测试/写入关闭；随后物体 pass 用常规的 D32
// 深度测试把立方体画在上面。
// ---------------------------------------------------------------------------

struct VSOutput {
    float4 position : SV_Position;
    float3 rayDir   : TEXCOORD0;
};

struct SkyData {
    float4 right;   // xyz = cameraRight * tan(fovY/2) * aspect（按宽高比缩放的相机右向量）
    float4 up;      // xyz = cameraTrueUp * tan(fovY/2)（相机真实上方向）
    float4 forward; // xyz = cameraForward（相机朝前方向）
    float4 pad;     // 让整块保持 64 字节（16 个 DWORD），两端一致
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<SkyData> Sky : register(b0);
[[vk::binding(0, 0)]] TextureCube<float4> gEnv : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
ConstantBuffer<SkyData> Sky : register(b0);
TextureCube<float4> gEnv : register(t0);
SamplerState gSampler : register(s0);
#endif

VSOutput VSMain(uint vertexId : SV_VertexID) {
    // (0,0), (2,0), (0,2) —— 用 C 风格转换，因为 dxc 不接受 HLSL 里的 C++ 转换。
    const float2 uv = float2((float)((vertexId << 1) & 2u),
                             (float)(vertexId & 2u));
    // uv (0,0) 是屏幕左上角：clip (-1, +1)；uv (1,1) 是右下角：(+1, -1)。
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    VSOutput output;
    output.position = float4(ndc, 1.0f, 1.0f); // z = 1.0（远平面）；天空盒关闭深度测试
    output.rayDir = Sky.forward.xyz + Sky.right.xyz * ndc.x + Sky.up.xyz * ndc.y;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float3 dir = normalize(input.rayDir);
    const float4 env = gEnv.Sample(gSampler, dir);
    return float4(env.rgb, 1.0f);
}