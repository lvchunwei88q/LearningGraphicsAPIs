// ---------------------------------------------------------------------------
// shadow_map.hlsl —— 主 pass，D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// 绘制带光照的场景以及阴影 pass（shaders/shadow_map_depth.hlsl）投下的阴影：
//
//   VSMain:
//     worldPos    = world * position                 （物体 -> 世界）
//     SV_Position = viewProj * worldPos              （相机裁剪坐标）
//     lightClip   = lightViewProj * worldPos         （正交光源裁剪坐标；w == 1）
//     worldNormal = world * normal                   （这里的 world 矩阵是刚性的：旋转 + 平移）
//   PSMain:
//   * shadowCoord：lightClip.xyz 已经是 NDC（正交投影：w == 1）
//       uv       = ( lightClip.x * 0.5 + 0.5,  0.5 - lightClip.y * 0.5 )   NDC y 向上 -> texel v 向下
//       refDepth = lightClip.z - (kShadowBias + kShadowSlopeBias * tan(theta))，tan(theta) 来自 N.L
//     PCF：uv 周围固定 3x3 采样点；每个采样点 SampleCmpLevelZero(s0, tapUv, refDepth)
//          -> refDepth <= storedDepth 时 1.0（受光），被遮挡时 0.0。
//          9 个结果按固定顺序求和再除以 9。
//     光照：用 kLightDir 做 Lambert N.L，阴影中保留环境光：
//          color = baseColor * (kAmbient + (1 - kAmbient) * saturate(N.L) * shadow)
//
// 常量（与 shadow_map_depth.hlsl 相同的 192 字节块）：
//   b0 { float4x4 viewProj; float4x4 lightViewProj; float4x4 world; }
//   D3D12 : root constants（48 个 DWORD）
//   Vulkan: push constant 块（192 字节，VK_SHADER_STAGE_VERTEX_BIT）
//
// 资源（仅主 pass 使用）：
//   t0 gShadowMap     : 1024x1024 D32_FLOAT 阴影贴图
//                       D3D12 : shader 可见描述符表里的 SRV（R32_FLOAT 视图，root 参数 1）
//                       Vulkan: 描述符 set 0、binding 0（SAMPLED_IMAGE）
//   s0 gShadowSampler : 比较采样器，LESS_EQUAL，POINT（不滤波），U/V/W 上 CLAMP
//                       D3D12 : 烘焙进 root signature 的静态采样器
//                       Vulkan: VkSampler compareEnable = VK_TRUE，compareOp = LESS_OR_EQUAL，
//                               filter NEAREST，addressMode CLAMP_TO_EDGE（set 0、binding 1）
//   比较方向（两个 API 必须完全一致）：
//     "refDepth compareOp storedDepth" -> 当片元离光源至少与阴影贴图中存储的
//     最近遮挡物一样近时返回 1.0。
//
// 跨后端确定性（这里的数值是刻意写死的——不要让驱动自己决定）：
//   * kShadowBias / kShadowSlopeBias : 从片元光源深度里减去的深度偏移
//                     （常量部分 + 斜率缩放部分，见下面的常量）。阴影 pass
//                     不使用光栅器 DepthBias：D3D12 和 Vulkan 对 D32_FLOAT 的
//                     缩放方式不同，会破坏逐像素一致。
//   * kShadowTexel  : 1 / 1024，UV 空间里 3x3 采样点的步长。
//   * kLightDir     : 指向光源的归一化方向，与 CPU 光源参数一致
//                     （eye (-4, 7, 2.5)，target (0, 0.5, 0)）：normalize(eye - target)。
//   * kAmbient      : 阴影区域保留的环境光比例。
//   * PCF 采样顺序  : 外层 dy = -1..1，内层 dx = -1..1，求和 / 9。
//   * 寻址模式      : CLAMP_TO_EDGE + 阴影贴图清屏为 1.0，所以越界采样读到 1.0
//                     比较为受光（不需要手写边界判断）。
// ---------------------------------------------------------------------------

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

struct VSInput {
    float3 position : POSITION; // ShadowVertex.position，偏移 0
    float3 color    : COLOR;    // ShadowVertex.color，   偏移 12
    float3 normal   : NORMAL;   // ShadowVertex.normal，  偏移 24
};

struct VSOutput {
    float4 position    : SV_Position;
    float3 color       : COLOR;
    float3 worldNormal : NORMAL;
    float4 lightClip   : TEXCOORD0;
};

#if defined(SPIRV_PUSH_CONSTANTS)
// 显式指定 Vulkan 的 set/binding（与 texture_sampling.hlsl / render_to_texture_present.hlsl 布局相同）：
// 阴影贴图在 set 0 binding 0（SAMPLED_IMAGE），比较采样器在 set 0 binding 1（SAMPLER）。
[[vk::binding(0, 0)]] Texture2D<float> gShadowMap : register(t0);
[[vk::binding(1, 0)]] SamplerComparisonState gShadowSampler : register(s0);
#else
Texture2D<float> gShadowMap : register(t0);
SamplerComparisonState gShadowSampler : register(s0);
#endif

// normalize(eye - target) = normalize((-4, 7, 2.5) - (0, 0.5, 0)) = normalize(-4, 6.5, 2.5)
static const float3 kLightDir = float3(-0.498059f, 0.809345f, 0.311286f);
// 深度偏移 = 常量部分 + 斜率缩放部分（都在光源 NDC 深度单位 [0, 1] 内）。
// 正交光源范围是 (far - near) = 20 - 1 = 19 世界单位，一个阴影 texel 覆盖
// 12 / 1024 = 0.01172 世界单位，所以倾斜表面每个 texel 步进会移动
// (tan(theta) * 0.01172 / 19) 深度。kShadowSlopeBias * tan(theta) 覆盖掠射面
// （柱子侧面，N.L ~ 0.31，tan ~ 3.05 -> ~0.003），kShadowBias 是地面的常量下限
// （N.L ~ 0.81 -> 总计 ~0.0015，约 2.4 个 texel 的 peter-panning，而不是巨大的常量偏移）。
static const float kShadowBias = 0.0008f;
static const float kShadowSlopeBias = 0.0010f;
static const float kShadowTexel = 1.0f / 1024.0f;
static const float kAmbient = 0.22f;

VSOutput VSMain(VSInput input) {
    VSOutput output;
    const float4 worldPos = mul(float4(input.position, 1.0f), Constants.world);
    output.position = mul(worldPos, Constants.viewProj);
    output.lightClip = mul(worldPos, Constants.lightViewProj);
    // 方向（不是点）：3x3 截断转换的平移部分不影响法线。
    output.worldNormal = normalize(mul(input.normal, (float3x3)Constants.world));
    output.color = input.color;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 正交光源投影：lightClip.w == 1，所以 xyz 已经是 NDC：
    //   x, y 在 [-1, 1]（y 向上，项目共享的裁剪约定），z 在 [0, 1]（near..far）。
    // 映射到阴影贴图查找：u 向右（0..1），v 向下（v = 0 是 NDC y = +1 写入的那一行）。
    const float2 uv = float2(input.lightClip.x * 0.5f + 0.5f, 0.5f - input.lightClip.y * 0.5f);

    // 先算平行光漫反射项：它同时驱动下面的斜率缩放偏移。
    const float3 N = normalize(input.worldNormal);
    const float ndotl = saturate(dot(N, kLightDir));
    // 斜率缩放偏移：tan(theta) = sin/cos = sqrt(1 - (N.L)^2) / (N.L)。做钳制，避免
    // 背向光源 90 度的面（ndotl -> 0，其漫反射项本来就已经是 0）产生无界的偏移。
    // 纯 float 计算，每个后端完全一致。
    const float slope = sqrt(saturate(1.0f - ndotl * ndotl)) / max(ndotl, 0.05f);
    const float refDepth = input.lightClip.z - (kShadowBias + kShadowSlopeBias * slope);

    // 3x3 PCF。采样点偏移和求和顺序固定，确保两个后端累加同样的 9 个值。
    float lit = 0.0f;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            const float2 tapUv = uv + float2((float)dx, (float)dy) * kShadowTexel;
            lit += gShadowMap.SampleCmpLevelZero(gShadowSampler, tapUv, refDepth);
        }
    }
    const float shadow = lit / 9.0f; // 1 = 完全受光，0 = 完全在阴影中

    // 平行光：漫反射项乘以 PCF 可见度，环境光在所有区域保留。
    const float3 color = input.color * (kAmbient + (1.0f - kAmbient) * ndotl * shadow);
    return float4(color, 1.0f);
}