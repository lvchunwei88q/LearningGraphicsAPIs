// ---------------------------------------------------------------------------
// compute_readback.hlsl —— D3D12 与 Vulkan 共享（编译为 DXIL 与 SPIR-V）。
//
// compute_buffer_readback 的计算部分：从 StructuredBuffer 读取 1024 个 float4 元素，
// 对每个元素应用一个精确、易检查的运算，并把结果写入 RWStructuredBuffer，
// CPU 随后把它拷回回读堆并逐元素验证。
//
//   out = in * 2.0 + float4(1, 2, 3, 4)
//
// 为什么选这个运算：
//   * 输入值是精确二进制分数（1/4、1/2、1 和 1/8 的倍数），因此乘 2 再
//     加小整数在 float32 中精确 —— 无舍入、无非规格化数、无 FMA 歧义。
//     common/DemoAssets.h（ComputeReadbackExpected）中的 CPU 参考预期逐位匹配，
//     因此验证可以使用容差 0 且仍是公平的测试。
//   * 没有时间输入，也没有随机性：验证结果可复现。
//
// 线程映射（选择 numthreads(64,1,1) 的原因）：
//   * 每个线程处理 ELEMENTS_PER_THREAD = 8 个连续元素，因此线程数为
//     1024 / 8 = 128 个线程。每组 64 线程（每个常见 GPU 上两个 32 宽 warp / AMD wavefront），
//     Dispatch(2, 1, 1) 在默认尺寸下无尾界覆盖全部 1024 个元素；
//     对其它尺寸 index < elementCount 保护仍然有效。
//   * 64x1x1 对第一个回读示例刻意保持简单：一个线性 DispatchThreadID.x
//     直接映射到元素范围，使输入/输出索引易于审计。8x8x1 映射
//     也可以，但会增加二维索引计算，在这里没有额外教学意义。
//
// D3D12 绑定：
//   b0 ：root constants（16 字节：elementCount、elementsPerThread、breakLastElement、padding）
//        通过 SetComputeRoot32BitConstants(0, 4, &params, 0) 绑定
//   t0 ：输入 StructuredBuffer<float4>   —— shader 可见 CBV_SRV_UAV 堆中的 SRV（root param 1）
//   u0 ：输出 RWStructuredBuffer<float4> —— 同一堆中的 UAV（root param 2）
//
// Vulkan 绑定（使用 -DSPIRV_PUSH_CONSTANTS=1 编译时相同布局）：
//   b0 ：push constant 块（16 字节，VK_SHADER_STAGE_COMPUTE_BIT）
//   set 0 binding 0 ：输入存储缓冲（只读）
//   set 0 binding 1 ：输出存储缓冲（读写）
//   CPU 必须 dispatch ceil(1024 / (64 * 8)) = 2 组 64x1x1。
//
// 负向对照的故障注入（--expect-failure）：
//   当 breakLastElement != 0 时，最后一个元素跳过 X 上最后的 +1（out.x = in.x * 2.0 + 0.0，
//   而不是 +1.0）。其他都不变。demo 的回读自测必须注意到这单个
//   值差异（元素 1023，通道 0，delta -1.0）并以非零退出，证明检查
//   读取的是真实 GPU 结果，而不是总是打印 PASS。
// ---------------------------------------------------------------------------

struct ReadbackParams {
    uint elementCount;        // number of float4 elements in the input/output buffers (1024)
    uint elementsPerThread;   // elements processed by one invocation (8)
    uint breakLastElement;    // 0 = correct shader, 1 = deliberate last-element X fault (negative control)
    uint padding;             // keep the block 16 bytes (4 DWORDs) for root constants / push constants
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]] ConstantBuffer<ReadbackParams> Params : register(b0);
[[vk::binding(0, 0)]] StructuredBuffer<float4> gInput : register(t0);
[[vk::binding(1, 0)]] RWStructuredBuffer<float4> gOutput : register(u0);
#else
ConstantBuffer<ReadbackParams> Params : register(b0);
StructuredBuffer<float4> gInput : register(t0);
RWStructuredBuffer<float4> gOutput : register(u0);
#endif

// 每组 64 线程 = 每个常见 GPU 上两个 32 线程向量组；为何用 64x1x1（线性索引）
// 以及为何每线程处理 8 个元素，见上方线程映射注释。
[numthreads(64, 1, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint threadIndex = dispatchThreadId.x;
    const uint baseIndex = threadIndex * Params.elementsPerThread;

    for (uint i = 0u; i < Params.elementsPerThread; ++i) {
        const uint index = baseIndex + i;
        // 保护只对非默认尺寸有意义；对于 1024 元素 / 每线程 8 个，dispatch
        // 有 128 个线程并恰好覆盖 [0, 1024)，因此没有活动线程被屏蔽。
        if (index >= Params.elementCount) {
            break;
        }

        const float4 inputValue = gInput[index];
        // 生成格点上的精确算术：乘 2 再加一个小整数。
        float4 outputValue = inputValue * 2.0f + float4(1.0f, 2.0f, 3.0f, 4.0f);

        // 负向对照（--expect-failure）：对最后一个元素去掉 X 上最后的 +1。
        // 等价于 out.x = in.x * 2.0 + 0.0 —— 在元素 1023 处单个明确的不匹配。
        if (Params.breakLastElement != 0u && index + 1u == Params.elementCount) {
            outputValue.x -= 1.0f;
        }

        gOutput[index] = outputValue;
    }
}