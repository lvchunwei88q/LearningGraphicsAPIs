// ---------------------------------------------------------------------------
// compute_plasma.hlsl —— D3D12 与 Vulkan 共用的 compute shader（cs_6_0 / SPIR-V compute）。
//
// 一个 [numthreads(8,8,1)] compute shader 把动画 plasma 图案及坐标标尺填进 RGBA8_UNORM
// 1280x720 UAV 纹理；现有的全屏 present pass（shaders/render_to_texture_present.hlsl）
// 再把同一张纹理作为 SRV 采样并画到后台缓冲。compute pass 本身没有顶点缓冲、
// 没有光栅化输入，也没有视口。
// compute pass itself.
// 接口：
//   常量 b0 ComputeParams（16 字节，compute 阶段）：
//       float time    偏移 0  ：秒（与其他 demo 相同的 FrameInfo::time；--freeze-time 可固定）
//       float width   偏移 4  ：纹理宽度像素（1280）
//       float height  偏移 8  ：纹理高度像素（720）
//       float padding 偏移 12 ：未使用（让块保持干净的 4 个 float）
//     D3D12 ：根常量（SetComputeRoot32BitConstants，4 个 DWORD）
//     Vulkan：push constants（vkCmdPushConstants，16 字节，VK_SHADER_STAGE_COMPUTE_BIT）
//   输出 u0 gOutput：RWTexture2D<float4>，RGBA8_UNORM 1280x720
//     D3D12 ：描述符表中的 UAV 描述符（根参数 1）
//     Vulkan：描述符 set 0，binding 0（STORAGE_IMAGE）
//   为什么用 RGBA8_UNORM：与 render_to_texture 的离屏颜色目标格式相同，因此未修改的
//   POINT/CLAMP present 着色器无需改变格式即可采样；写入自动钳制到 [0,1]
//   （无需手动 float clamp），8-bit 量化在平滑的 plasma 渐变上不可见。半浮点目标
//   （R16G16B16A16_FLOAT）只会增加带宽。
//
// Dispatch 几何：1280 / 8 = 160、720 / 8 = 90 都整除（720 = 8 * 90，没有不完整组行），
// 因此 Dispatch(160, 90, 1) 恰好启动 160*90*64 = 921,600 个线程 = 1280*720 像素，
// 且每个线程都在范围内；1280x720 没有越界行。
// 下方边界保护纯粹为其他窗口尺寸防御：C++ 中 Dispatch 的 GroupsX/GroupsY 使用
// ceil(size / 8)，因此不能被 8 整除的尺寸会启动额外线程；这些线程立即返回且不写入
// （跳过而不是钳制——不会访问纹理外的像素）。固定 1280x720 窗口下保护永不触发。
// 像素映射：dispatchThreadId.xy 是整数纹素坐标，(0,0) = 左上角，x 向右，
// y 向下。坐标标尺（顶部和左侧边缘的亮刻度 + 像素 (0,0) 的白色原点方块）
// 让翻转或交换的 gid->pixel 映射在截图中一眼可见。
// ---------------------------------------------------------------------------
// at pixel (0,0)) make a flipped or swapped gid->pixel mapping obvious in a screenshot.
// ---------------------------------------------------------------------------

struct ComputeParams {
    float time;
    float width;
    float height;
    float padding;
};

#if defined(SPIRV_PUSH_CONSTANTS)
[[vk::push_constant]]
ConstantBuffer<ComputeParams> Params : register(b0);
// 为 Vulkan 显式指定 set/binding：storage image 在 set 0 binding 0。
// 这里 [[vk::image_format("rgba8")]] 是必需的：没有它，dxc 的 SPIR-V 后端会把
// RWTexture2D<float4> 类型化为 Rgba32f，与宿主创建的 RGBA8_UNORM storage image 视图不匹配。
// 加上后 SPIR-V image format 为 Rgba8（VK_FORMAT_R8G8B8A8_UNORM）。
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> gOutput : register(u0);
#else
ConstantBuffer<ComputeParams> Params : register(b0);
RWTexture2D<float4> gOutput : register(u0);
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint2 pixel = dispatchThreadId.xy;
    const uint width = (uint)Params.width;
    const uint height = (uint)Params.height;
    if (pixel.x >= width || pixel.y >= height) {
        return; // out-of-range threads for non-multiple-of-8 sizes
    }

    // 像素中心 UV：左上角为 (0.5/width, 0.5/height)，v 向下增长。
    const float2 uv = (float2(pixel) + 0.5f) / float2(Params.width, Params.height);
    const float aspect = Params.width / Params.height;
    // 以屏幕为中心的宽高比校正坐标：|p.y| <= 0.5，|p.x| <= 0.5 * aspect。
    const float2 p = float2((uv.x - 0.5f) * aspect, uv.y - 0.5f);
    const float r = length(p);
    const float angle = atan2(p.y, p.x);
    const float t = Params.time;

    // Plasma：同心圆环（r * 36）被四叶角向项扭曲；time 使圆环
    // 向内/向外移动（-t * 2.5）并缓慢旋转叶瓣（+t * 0.7）。三个相位相差 120 度的
    // 余弦循环出彩虹色；0.5 + 0.5*cos 保持在 [0, 1]。
    const float v = r * 36.0f - t * 2.5f + 3.0f * sin(angle * 4.0f + t * 0.7f);
    float3 color = 0.5f + 0.5f * cos(v + float3(0.0f, 2.0943951f, 4.1887902f));

    // 坐标参考标尺（整数运算，两个后端完全一致）：
    //   * 顶边：每 64 px 在 x 方向 3 px 宽 x 12 px 高的黄色刻度
    //   * 左边：每 64 px 在 y 方向 12 px 宽 x 3 px 高的黄色刻度
    //   * 原点：像素 (0,0)（左上角）的 16 x 16 白色方块
    // 它们在冻结截图中同时充当像素坐标标尺。
    const bool topTick = (pixel.y < 12u) && ((pixel.x % 64u) < 3u);
    const bool leftTick = (pixel.x < 12u) && ((pixel.y % 64u) < 3u);
    const bool origin = (pixel.x < 16u) && (pixel.y < 16u);
    if (origin) {
        color = float3(1.0f, 1.0f, 1.0f); // white origin marker
    } else if (topTick || leftTick) {
        color = float3(1.0f, 0.90f, 0.20f); // warm yellow ticks
    }

    gOutput[pixel] = float4(saturate(color), 1.0f);
}