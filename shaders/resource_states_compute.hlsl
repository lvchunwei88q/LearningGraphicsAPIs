// ---------------------------------------------------------------------------
// resource_states_compute.hlsl —— D3D12 与 Vulkan 共用（编译成 DXIL 与 SPIR-V）。
//
// resource_states 示例的可选 UAV 步骤：在纹理迁移到 UNORDERED_ACCESS 之后，
// 计算着色器通过 UAV 原地写入离屏 R8G8B8A8_UNORM 纹理。
// 每个线程处理一个 texel，施加确定性的暖色调：
//   out.rgb = in.rgb * 0.8 + (0.10, 0.04, 0.00);  out.a = 1
// 同一线程里读写同一个 texel 不存在竞争；Dispatch 之后发出 D3D12 UAV barrier，
// 然后把纹理迁回 PIXEL_SHADER_RESOURCE。
//
// 绑定（两端固定契约）：
//   u0 / set 0 binding 0 : gTarget RWTexture2D<float4>（R8G8B8A8_UNORM UAV）
//   b0                   : ComputeParams { uint width; uint height; } —— 8 字节
//                          D3D12 : root constants（2 个 DWORD）
//                          Vulkan: push constants（8 字节，VK_SHADER_STAGE_COMPUTE_BIT）
// 线程组大小：[numthreads(8, 8, 1)]；CPU 按 ceil(width/8) x ceil(height/8) x 1 派发
// （1280x720 -> 160x90x1）；边界检查保证 shader 对任意窗口尺寸都正确。
// ---------------------------------------------------------------------------

struct ComputeParams {
    uint width;
    uint height;
};

#if defined(SPIRV_PUSH_CONSTANTS)
// Vulkan 下 [[vk::image_format("rgba8")]] 是必须的（与 compute_plasma.hlsl 相同）：没有它，
// dxc 的 SPIR-V 后端会把 RWTexture2D<float4> 定为 Rgba32f，与 Vulkan 宿主创建的
// R8G8B8A8_UNORM 存储图像视图不匹配（验证层报错，写入结果未定义）。
// 下面的 D3D12 分支不受影响（它的 UAV 本就按 R8G8B8A8_UNORM 创建）。
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> gTarget : register(u0);
[[vk::push_constant]] ConstantBuffer<ComputeParams> Params : register(b0);
#else
RWTexture2D<float4> gTarget : register(u0);
ConstantBuffer<ComputeParams> Params : register(b0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    if (dispatchThreadId.x >= Params.width || dispatchThreadId.y >= Params.height) {
        return;
    }
    const int2 texel = int2((int)dispatchThreadId.x, (int)dispatchThreadId.y);
    const float4 color = gTarget[texel];
    gTarget[texel] = float4(color.rgb * 0.8f + float3(0.10f, 0.04f, 0.0f), 1.0f);
}