// ---------------------------------------------------------------------------
// cubemap_skybox.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// 物体 pass：旋转的立方体用反射向量对环境 cubemap 采样。
//   顶点输入 : POSITION（float3，偏移 0）+ NORMAL（float3，偏移 12）—— 24 字节顶点
//   常量 b0  : TransformData { float4x4 mvp; float4x4 world; } = 128 字节，VERTEX 可见
//                 D3D12 : root constants（32 个 DWORD，SetGraphicsRoot32BitConstants）
//                 Vulkan: push constants（128 字节，vkCmdPushConstants）
//   纹理 t0  : TextureCube<float4> gEnv —— 6 个面，每面 64x64 RGBA8，面顺序 +X,-X,+Y,-Y,+Z,-Z
//                 D3D12 : 描述符表里 D3D12_SRV_DIMENSION_TEXTURECUBE 类型的 SRV
//                 Vulkan: set 0 binding 0 处 VK_IMAGE_VIEW_TYPE_CUBE 的 VkImageView
//   采样器 s0: min/mag/mip 均为 LINEAR，U/V/W 上 CLAMP（cubemap 每条棱按面内 clamp）
//                 D3D12 : 根签名中的静态采样器
//                 Vulkan: set 0 binding 1 处写入的 VkSampler
//
// 矩阵约定：与所有示例一致，CPU 原样上传 CommonMath 的 float4x4，shader 用
// 行向量乘法（mul(v, M)）；对 w = 0 的向量平移列会消掉，所以 worldPos 用
// w = 1，worldNormal 用 w = 0。
//
// 相机位置是编译期常量（两端取同一个值）：整个示例中相机固定在
// (2.6, 2.0, 3.4)，因此反射向量在世界空间中计算：
//   V = normalize(cameraPos - worldPos), N = normalize(worldNormal), R = reflect(-V, N)
// 这与屏幕中心处天空盒视线射线用的是完全相同的 V/N，所以立方体反射出的
// 正是相机背后那部分 cubemap。
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // float3，偏移 0
    float3 normal   : NORMAL;   // float3，偏移 12
};

struct VSOutput {
    float4 position    : SV_Position;
    float3 worldPos    : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
};

struct TransformData {
    float4x4 mvp;
    float4x4 world;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<TransformData> Transform : register(b0);
[[vk::binding(0, 0)]] TextureCube<float4> gEnv : register(t0);
[[vk::binding(1, 0)]] SamplerState gSampler : register(s0);
#else
ConstantBuffer<TransformData> Transform : register(b0);
TextureCube<float4> gEnv : register(t0);
SamplerState gSampler : register(s0);
#endif

static const float3 kCameraPos = float3(2.6f, 2.0f, 3.4f);

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.worldPos = mul(float4(input.position, 1.0f), Transform.world).xyz;
    output.worldNormal = mul(float4(input.normal, 0.0f), Transform.world).xyz;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    const float3 V = normalize(kCameraPos - input.worldPos); // 片元 -> 相机
    const float3 N = normalize(input.worldNormal);
    const float3 R = reflect(-V, N); // 以表面法线为轴反射视线向量
    const float4 env = gEnv.Sample(gSampler, R);
    return float4(env.rgb, 1.0f);
}