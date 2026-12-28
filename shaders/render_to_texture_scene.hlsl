// ---------------------------------------------------------------------------
// render_to_texture_scene.hlsl —— D3D12 与 Vulkan 共用（编译为 DXIL 和 SPIR-V）。
//
// render_to_texture 示例的 PASS 1：普通的旋转立方体场景，但画进离屏 RGBA8 纹理
// （加上自己的 D32_FLOAT 深度缓冲），而不是后台缓冲。
//
// 它有意复用 depth_test 的要素：
//   * 顶点输入：POSITION（float3）+ COLOR（float3）——步长 24，common::VertexPC，
//               与 depth_test 相同的 8 个角点 / 36 个 uint16 索引；
//   * 常量 b0：Transform { float4x4 mvp } —— 64 字节，VERTEX 阶段；
//               D3D12 根常量（16 个 DWORD）<-> Vulkan push constants（64 字节）。
// CPU 完全按 depth_test 构建 mvp：
//   world = RotateY(time * 0.8) * RotateX(time * 0.48)
//   view  = LookAt({2.6, 2.0, 3.4}, {0, 0, 0}, {0, 1, 0})
//   proj  = Perspective(0.9 rad, 1280 / 720, 0.1, 100)
//   mvp   = proj * view * world
//
// 相比 depth_test 的新增特性：把 localPosition（立方体空间 [-1, 1] 角点）传给
// pixel shader，在每个面上叠加斜向光带。这样即使某个面的顶点颜色恰好相近，
// 离屏图像也明确是「我们刚渲染的场景」，并且不需要额外常量或顶点属性。
//
// 矩阵约定（同其他所有示例）：CPU 原样上传 CommonMath 行主序矩阵；
// HLSL 默认列主序 cbuffer 读出转置形式，因此 mul(float4(pos, 1), mvp)
// 等于 CPU 的列向量 M * v。
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position : POSITION; // common::VertexPC, offset 0
    float3 color    : COLOR;    // common::VertexPC, offset 12
};

struct VSOutput {
    float4 position      : SV_Position;
    float3 color         : COLOR;
    float3 localPosition : TEXCOORD0; // cube-space corner in [-1, 1], drives the face bands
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
    output.position = mul(float4(input.position, 1.0f), Transform.mvp);
    output.color = input.color;
    output.localPosition = input.position;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 立方体局部空间中的斜向光带：波在每个面上重复，frac() 把它卷到 0..1，
    // shade 保持在 [0.70, 1.0]，使角点颜色依然清晰可读（也不会在黑色清屏色上消失）。
    // 纯算术（无三角函数），因此两个后端匹配得很紧。
    const float wave = input.localPosition.x +
                       input.localPosition.y * 1.3f +
                       input.localPosition.z * 0.7f;
    const float bands = frac(wave * 1.5f + 0.5f);
    const float shade = 0.70f + 0.30f * bands;
    // 输出 alpha 强制为 1：离屏 RGBA8 目标不透明，present pass 也只采样 .rgb。
    // 
    return float4(input.color * shade, 1.0f);
}