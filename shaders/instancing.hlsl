// ---------------------------------------------------------------------------
// instancing.hlsl —— D3D12 与 Vulkan 共用（编译为 DXIL 和 SPIR-V）。
//
// 一次 DrawIndexedInstanced(36, 125) 调用绘制 125 个立方体（与 depth_test 相同的
// 8 顶点 / 36 索引立方体）：顶点缓冲只保存 8 个角点，而第二个逐实例缓冲
// 为每个立方体保存一条 80 字节 InstanceData 记录。输入装配器每个实例推进一次
// 逐实例属性（InstanceDataStepRate = 1），同时为每个实例重读同样的 8 个顶点。
//
// 接口：
// 接口：
//   逐顶点输入（D3D12 输入槽 0 / Vulkan binding 0，步长 12，common::VertexP）：
//     POSITION  float3  偏移 0
//   逐实例输入（D3D12 输入槽 1 / Vulkan binding 1，步长 80，step rate 1，
//               common::InstanceData）：
//     INSTANCE0 float4  偏移 0    \ 四行 = 列向量模型矩阵的四列
//     INSTANCE1 float4  偏移 16    | （转置后的 CPU 矩阵，见下方矩阵说明）。
//     INSTANCE2 float4  偏移 32    | HLSL 输入布局每个语义最多 4 个 float，
//     INSTANCE3 float4  偏移 48   /  因此 float4x4 必须拆为 4 个语义 INSTANCE0..3（或 TEXCOORD0..3）。
//                                    每个语义最多 4 个 float，所以拆成四个语义。
//     COLOR     float4  偏移 64   逐实例 RGBA 染色（使用 rgb，a = 1）
//   常量 b0 SceneData（128 字节，VERTEX）：
//     viewProj      float4x4  偏移 0   固定的 P * V
//     fieldRotation float4x4  偏移 64  每帧更新一次：RotateY(time * 0.25)
//     D3D12 : 根常量（SetGraphicsRoot32BitConstants，32 个 DWORD）
//     Vulkan: push constants（vkCmdPushConstants，128 字节，偏移 0）
// 通用 4x4 模型矩阵是展示逐实例数据如何进入着色器的最直接方式，而且 4x4 + 4 个 float
// （80 字节）对 125 个实例仍然很小（总共 10,000 字节）。拆成 4 个语义是输入布局的
// 固定限制（单个元素最多 float4），不是风格选择。
//
// 矩阵约定（同 depth_test.hlsl / texture_sampling.hlsl）：
//   所有矩阵按原样行主序浮点数上传。cbuffer 使用 HLSL 默认列主序布局，
//   因此读取 viewProj / fieldRotation 得到转置，行向量乘法 mul(rowVec, M) 等价于
//   CPU 的列向量 M * v。
//   逐实例属性没有 cbuffer 布局步骤：CPU 把模型矩阵转置后存入四行 INSTANCE
//   （每行是 CPU 矩阵的一列）。`float4x4(i0, i1, i2, i3)` 因此构造同样的转置形式，
//   mul(float4(position, 1), model) 再次等于 CPU 的 model * position。
//   最终结果：world = fieldRotation * (model * position)，clip = viewProj * world。
// ---------------------------------------------------------------------------
//   `float4x4(i0, i1, i2, i3)` therefore builds the same transposed form, and
//   mul(float4(position, 1), model) again equals the CPU's model * position.
//   Net result: world = fieldRotation * (model * position), clip = viewProj * world.
// ---------------------------------------------------------------------------

struct VSInput {
    float3 position  : POSITION;  // per-vertex, 8 cube corners in [-1, 1]
    float4 instance0 : INSTANCE0; // model matrix column 0 (= row 0 of the transposed matrix)
    float4 instance1 : INSTANCE1; // model matrix column 1
    float4 instance2 : INSTANCE2; // model matrix column 2
    float4 instance3 : INSTANCE3; // model matrix column 3 (translation in xyz, w = 1)
    float4 color     : COLOR;     // per-instance tint
};

struct VSOutput {
    float4 position : SV_Position;
    float3 color    : COLOR;
};

struct SceneData {
    float4x4 viewProj;      // offset 0,  64 bytes: P * V, computed once at startup
    float4x4 fieldRotation; // offset 64, 64 bytes: RotateY(time * kSpinSpeed), one matrix per frame
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<SceneData> Scene : register(b0);
#else
ConstantBuffer<SceneData> Scene : register(b0);
#endif

VSOutput VSMain(VSInput input) {
    // 逐行重建转置后的模型矩阵；见上方矩阵约定说明。
    const float4x4 model = float4x4(input.instance0, input.instance1, input.instance2,
                                    input.instance3);
    float4 worldPosition = mul(float4(input.position, 1.0f), model);

    // 一个共享旋转矩阵把整个 5x5x5 立方体场绕世界 Y 轴旋转。CPU 每帧只计算
    // 这一个矩阵；125 个逐实例矩阵在启动时构造一次，之后不再触碰。
    // built once at startup and are never touched again.
    worldPosition = mul(worldPosition, Scene.fieldRotation);

    VSOutput output;
    output.position = mul(worldPosition, Scene.viewProj);

    // 没有法线属性（顶点只含位置）：一个廉价的位置明暗就足以区分
    // 每个立方体的三个可见面并保持画面可读。
    // 局部位置分量为 -1/+1，因此该值范围从 0.55（左下）到 1.0（右上），
    // 不需要光照常量或额外顶点数据。
    const float shade = 0.55f + 0.25f * (input.position.y * 0.5f + 0.5f) +
                        0.20f * (input.position.x * 0.5f + 0.5f);
    output.color = input.color.rgb * shade;
    return output;
}

float4 PSMain(VSOutput input) : SV_Target {
    // 逐实例平坦不透明颜色，无纹理、无光照模型。
    return float4(input.color, 1.0f);
}