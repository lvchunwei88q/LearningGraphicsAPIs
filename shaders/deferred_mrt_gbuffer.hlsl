// ---------------------------------------------------------------------------
// deferred_mrt_gbuffer.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// deferred_mrt 示例的 pass 1：把 depth_test 的旋转立方体画进带两个颜色附件的
// G-buffer，外加一个 D32_FLOAT 深度缓冲。
//
// MRT 输出（两端固定契约）：
//   SV_Target0 : R8G8B8A8_UNORM          albedo  = depth_test 的逐顶点 RGB 颜色，alpha 为 1
//   SV_Target1 : R16G16B16A16_FLOAT      世界空间法线，编码为 normal * 0.5 + 0.5，alpha 为 1
//   DSV        : D32_FLOAT               深度，LESS 测试 + 深度写入 ALL
//
// 立方体与 depth_test 相同的 8 个顶点 / 36 个 uint16 索引（只有位置 + 颜色），所以
// 没有逐顶点法线属性。面法线在每个片元里由插值后的立方体局部位置精确重建：
// 立方体任意面上，面轴分量恰好为 +-1，另外两个分量留在 (-1, 1) 内，因此
// 绝对值最大的分量就能确定是哪个面；它的符号给出朝外方向。随后这个局部法线
// 由 Frame.world 旋转到世界空间（纯旋转；无缩放，所以不需要逆转置）。
//
// 常量 b0 "Frame"（128 字节，VERTEX + PIXEL 阶段）：
//   float4x4 mvp;    world * view * projection，相机与动画同 depth_test
//   float4x4 world;  纯旋转，只在 PSMain 里用来旋转面法线
//   D3D12 : 32 个 root constants（SetGraphicsRoot32BitConstants，32 个 DWORD）
//   Vulkan: 128 字节 push constant 块（VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT）
//
// 矩阵约定（与其他示例相同）：CPU 原样上传 CommonMath 的行主序矩阵；
// HLSL 默认列主序 cbuffer 会把它转置读出，所以 mul(rowVec, matrix)
// 等于 CPU 的列向量矩阵 * 向量。法线遵循同一规则。
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // common::VertexPC，偏移 0
    float3 color    : COLOR;    // common::VertexPC，偏移 12
};

struct VSOutput {
    float4 position      : SV_Position;
    float3 color         : COLOR;
    float3 localPosition : TEXCOORD0; // 立方体空间角点，取值 [-1, 1]，用于推导面法线
};

struct FrameData {
    float4x4 mvp;
    float4x4 world;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<FrameData> Frame : register(b0);
#else
ConstantBuffer<FrameData> Frame : register(b0);
#endif

VSOutput VSMain(VSInput input) {
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), Frame.mvp);
    output.color = input.color;
    output.localPosition = input.position;
    return output;
}

struct PSOutput {
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
};

PSOutput PSMain(VSOutput input) {
    // 按绝对值最大的局部坐标确定立方体的面。所有比较都是对插值后的值做
    // 普通的 >=；整张面上该面轴分量恒为 +-1，所以判断稳定且在两端完全一致。
    const float3 localAbs = abs(input.localPosition);
    float3 localNormal = float3(0.0f, 0.0f, 0.0f);
    if (localAbs.x >= localAbs.y && localAbs.x >= localAbs.z) {
        localNormal.x = (input.localPosition.x >= 0.0f) ? 1.0f : -1.0f;
    } else if (localAbs.y >= localAbs.z) {
        localNormal.y = (input.localPosition.y >= 0.0f) ? 1.0f : -1.0f;
    } else {
        localNormal.z = (input.localPosition.z >= 0.0f) ? 1.0f : -1.0f;
    }

    // 行向量乘法：等于 CPU 的 world * localNormal（见上面的矩阵约定说明）。
    const float3 worldNormal = mul(float4(localNormal, 0.0f), Frame.world).xyz;

    PSOutput output;
    output.albedo = float4(input.color, 1.0f);
    output.normal = float4(worldNormal * 0.5f + 0.5f, 1.0f);
    return output;
}