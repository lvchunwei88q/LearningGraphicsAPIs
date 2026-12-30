// ---------------------------------------------------------------------------
// DemoAssets.h：每个 D3D12 和 Vulkan demo 共用的、确定性的纯 CPU 程序化数据。
//
// 在这个头文件之前，各后端都有一份逐字相同的生成器副本（两份文件里都写着「保持同步」的注释）。
// 跨后端像素门禁是逐像素比较截图的，只改一边就会悄悄变成很难查的 1~2 个像素差异。
// 让两个后端编译同一个头文件，两份副本就不可能再各走各的。
//
// 故意做成后端中立：纯 C++（不包含 <windows.h>、d3d12.h、volk.h / vulkan.h），
// 这样同一份代码会被编进 d3d12_* 和 vulkan_* 目标。
//
// 内容：
//   * GenerateCheckerTexture() —— texture_sampling 用的 64x64 RGBA8 棋盘格。
//   * GenerateInstancingData() —— instancing 用的 125 个实例矩阵 + 颜色。
//   * GenerateComputeReadbackInput() / ComputeReadbackExpected() —— compute_buffer_readback 用的
//     1024 个 float4 输入点阵，以及精确的 CPU 参考结果。
// ---------------------------------------------------------------------------
#pragma once

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "Vertex.h"

namespace common {

// ===========================================================================
// 1. texture_sampling：程序化的 64x64 RGBA8 棋盘格纹理
// ===========================================================================
inline constexpr std::uint32_t kCheckerTextureWidth = 64;
inline constexpr std::uint32_t kCheckerTextureHeight = 64;
inline constexpr std::uint32_t kCheckerCellSize = 8; // 每格 8 个纹素 -> 8x8 格（64x64）

// 以 8x8 纹素为一格，生成 width x height 的 RGBA8 纹素（第 y = 0 行在最前 = 最上面一行，
// 各行紧密排布；默认 64x64 就是 texture_sampling 的纹理）。
// 为什么用程序生成：仓库不保存二进制图片资源，两个后端用同样的十来行代码就能生成逐位相同的
// 纹素，而且这个图案专门选成让截图能立刻暴露常见 bug：
//   * 棋盘格交替（亮蓝 vs 暗蓝）能暴露模糊 / 过滤错误；
//   * 红色随 u 增大（左 -> 右），绿色随 v 增大（上 -> 下），
//     所以从角上的颜色就能看出 V 翻转或 U 镜像；
//   * 四个不同的角格当作方向标记：
//       (0,0)=白（左上），(7,0)=红（右上），(0,7)=绿（左下），(7,7)=黑。
// 要求：width 和 height 是 kCheckerCellSize 的整数倍，且各至少 2 格
// （默认的 64x64 正好是 8x8 格）。像素算法是两个 texture_sampling demo 冻结的契约——不要改它。
inline std::vector<std::uint8_t> GenerateCheckerTexture(std::uint32_t width = kCheckerTextureWidth,
                                                        std::uint32_t height = kCheckerTextureHeight) {
    assert(width % kCheckerCellSize == 0 && height % kCheckerCellSize == 0);
    assert(width >= 2 * kCheckerCellSize && height >= 2 * kCheckerCellSize);

    const std::uint32_t cellsX = width / kCheckerCellSize;  // 默认 64 宽纹理时为 8
    const std::uint32_t cellsY = height / kCheckerCellSize; // 默认 64 高纹理时为 8

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t cx = x / kCheckerCellSize; // 列，左 -> 右（u）
            const std::uint32_t cy = y / kCheckerCellSize; // 行，上 -> 下（v）
            std::uint8_t r = 0, g = 0, b = 0;
            if (cx == 0 && cy == 0) {
                r = 255; g = 255; b = 255; // 左上角标记：白色
            } else if (cx == cellsX - 1 && cy == 0) {
                r = 255; g = 32; b = 32; // 右上角标记：红色
            } else if (cx == 0 && cy == cellsY - 1) {
                r = 32; g = 255; b = 32; // 左下角标记：绿色
            } else if (cx == cellsX - 1 && cy == cellsY - 1) {
                r = 0; g = 0; b = 0; // 右下角标记：黑色
            } else {
                // R 沿 u 递增，G 沿 v 递增；B 像棋盘格一样交替。
                const bool bright = ((cx + cy) & 1u) == 0;
                r = static_cast<std::uint8_t>(40 + (180 * cx) / (cellsX - 1));
                g = static_cast<std::uint8_t>(40 + (180 * cy) / (cellsY - 1));
                b = bright ? 240 : 60;
            }
            const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 4;
            pixels[offset + 0] = r;
            pixels[offset + 1] = g;
            pixels[offset + 2] = b;
            pixels[offset + 3] = 255; // 不透明 alpha（像素着色器也会把 alpha 强制成 1）
        }
    }
    return pixels;
}

// ===========================================================================
// 2. instancing：确定性的逐实例矩阵 + 颜色（125 个立方体）
// ===========================================================================
inline constexpr std::uint32_t kInstancingGridDim = 5;
inline constexpr float kInstancingGridSpacing = 2.0f; // 相邻网格单元之间的世界单位距离

// 构造一条实例记录：
//   CPU 模型矩阵 M = T(tx, ty, tz) * RotateY(angleY) * Scale(sx, sy, sz)（列向量约定，
//   和 CommonMath 一致）。InstanceData.transform 把 M 的四「列」存成它的四个 float4 行
//   （也就是转置后的矩阵），这样 instancing.hlsl 就能直接按行向量相乘：
//     col0 = ( c*sx, 0,  -s*sx, 0 )
//     col1 = ( 0,    sy, 0,      0 )
//     col2 = ( s*sz, 0,  c*sz,  0 )
//     col3 = ( tx,   ty, tz,     1 )
//   color = (r, g, b, 1)。
inline InstanceData MakeInstanceData(float tx, float ty, float tz,
                                     float sx, float sy, float sz, float angleY,
                                     float r, float g, float b) {
    const float c = std::cos(angleY);
    const float s = std::sin(angleY);

    InstanceData data{};
    data.transform[0] = c * sx;  data.transform[1] = 0.0f; data.transform[2] = -s * sx; data.transform[3] = 0.0f;
    data.transform[4] = 0.0f;    data.transform[5] = sy;   data.transform[6] = 0.0f;    data.transform[7] = 0.0f;
    data.transform[8] = s * sz;  data.transform[9] = 0.0f; data.transform[10] = c * sz; data.transform[11] = 0.0f;
    data.transform[12] = tx;     data.transform[13] = ty;  data.transform[14] = tz;     data.transform[15] = 1.0f;

    data.color[0] = r;
    data.color[1] = g;
    data.color[2] = b;
    data.color[3] = 1.0f;
    return data;
}

// 为 instancing 生成实例网格（默认 5x5x5 = 125 个立方体，间距 2.0，
// 以原点为中心：(ix-2)*2, (iy-2)*2, (iz-2)*2，其中 ix, iy, iz 取 0..4；x 变化最快：
// index = (iz * 5 + iy) * 5 + ix）。
//
// 确定性的 xorshift32 伪随机数生成器，种子为 0x12345678u：
//     state ^= state << 13; state ^= state >> 17; state ^= state << 5;
//     nextFloat() = (state & 0x00FFFFFFu) / 16777216.0f   （落在 [0, 1)）
// 为什么不用 std::rand()：它的序列是实现定义的，MSVC 和别的编译器可能构建出不同的场景
// （而两个后端必须逐像素一致）。固定的 xorshift32 在任何地方都产生逐位相同的值，
// 冻结的截图才能保持可复现。
//
// 每个实例严格按这个顺序消耗七个随机数：
//   scaleX = 0.36 + 0.16 * r0, scaleY = 0.36 + 0.16 * r1, scaleZ = 0.36 + 0.16 * r2,
//   angleY = 2*pi * r3, colorR = 0.25 + 0.75 * r4, colorG = 0.25 + 0.75 * r5, colorB = 0.25 + 0.75 * r6。
// 改动种子、循环嵌套或这七次取数的顺序都会改变场景，破坏跨后端截图匹配：
// 这是两个 instancing demo 冻结的契约。
inline std::vector<InstanceData> GenerateInstancingData(std::uint32_t gridDim = kInstancingGridDim,
                                                        float gridSpacing = kInstancingGridSpacing) {
    const int gridCenter = static_cast<int>(gridDim / 2); // gridDim 为 5 时，索引 2 -> 坐标 0

    std::uint32_t state = 0x12345678u;
    auto nextU32 = [&state]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    auto nextFloat = [&nextU32]() {
        return static_cast<float>(nextU32() & 0x00FFFFFFu) / 16777216.0f; // [0, 1)
    };

    std::vector<InstanceData> instances;
    instances.reserve(static_cast<std::size_t>(gridDim) * gridDim * gridDim);
    for (std::uint32_t iz = 0; iz < gridDim; ++iz) {
        for (std::uint32_t iy = 0; iy < gridDim; ++iy) {
            for (std::uint32_t ix = 0; ix < gridDim; ++ix) {
                const float scaleX = 0.36f + 0.16f * nextFloat();
                const float scaleY = 0.36f + 0.16f * nextFloat();
                const float scaleZ = 0.36f + 0.16f * nextFloat();
                const float angleY = 6.28318530718f * nextFloat(); // 2*pi：随机 Y 轴朝向
                const float r = 0.25f + 0.75f * nextFloat();
                const float g = 0.25f + 0.75f * nextFloat();
                const float b = 0.25f + 0.75f * nextFloat();

                const float tx = static_cast<float>(static_cast<int>(ix) - gridCenter) * gridSpacing;
                const float ty = static_cast<float>(static_cast<int>(iy) - gridCenter) * gridSpacing;
                const float tz = static_cast<float>(static_cast<int>(iz) - gridCenter) * gridSpacing;
                instances.push_back(MakeInstanceData(tx, ty, tz, scaleX, scaleY, scaleZ, angleY, r, g, b));
            }
        }
    }
    return instances;
}

// ===========================================================================
// 3. compute_buffer_readback：确定性的 1024 个 float4 输入点阵
// ===========================================================================
// compute 着色器对每个元素计算 out = in * 2.0 + float4(1, 2, 3, 4)，校验时把 GPU 结果和
// ComputeReadbackExpected() 以容差 0 比较。只有每个输入和输出都能在 IEEE-754 float32 里
// 精确表示时这才公平：所以下面的生成器在整数部分范围内取 1/4、1/2、1 和 1/8 的倍数，
// 乘 2（指数加一）和加 1/+2/+3/+4 都是精确运算，没有任何舍入。随机生成器（std::rand /
// 梅森旋转）不仅跨编译器实现定义，还会引入乱七八糟的值，让精确相等检查变成在测舍入运气，
// 而不是在测着色器/回读路径。
inline constexpr std::uint32_t kComputeReadbackElementCount = 1024;          // 元素个数（每个 float4）
inline constexpr std::uint32_t kComputeReadbackElementsPerThread = 8;        // 每个线程处理 8 个元素
inline constexpr std::uint32_t kComputeReadbackThreadGroupSize = 64;         // 必须匹配 [numthreads(64,1,1)]
inline constexpr std::uint32_t kComputeReadbackElementStride = 16;           // float4 = 4 * 4 字节

// 对应 shaders/compute_readback.hlsl 里的 StructuredBuffer<float4> / RWStructuredBuffer<float4>。
struct ReadbackElement {
    float value[4];
};
static_assert(sizeof(ReadbackElement) == kComputeReadbackElementStride,
              "ReadbackElement must stay tightly packed at 16 bytes (one float4)");

// 确定性的输入生成器（不用 std::rand）：第 i 个元素取
//   x = (i % 17 - 8) * 0.25, y = (i % 13 - 6) * 0.5, z = (i % 7 - 3) * 1.0, w = (i % 5 - 2) * 0.125。
// 四个不同的周期（17、13、7、5）让每个通道在缓冲里各自独立变化，这样一旦步长/索引/偏移
// 写错就会立刻表现为某个元素不匹配，而不是碰巧恒定的图案。所有值都是精确的二进制小数
// （见上文）。
inline std::vector<ReadbackElement> GenerateComputeReadbackInput(
    std::uint32_t count = kComputeReadbackElementCount) {
    std::vector<ReadbackElement> elements(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const int ix = static_cast<int>(i % 17u) - 8;
        const int iy = static_cast<int>(i % 13u) - 6;
        const int iz = static_cast<int>(i % 7u) - 3;
        const int iw = static_cast<int>(i % 5u) - 2;
        elements[i].value[0] = static_cast<float>(ix) * 0.25f;
        elements[i].value[1] = static_cast<float>(iy) * 0.5f;
        elements[i].value[2] = static_cast<float>(iz);
        elements[i].value[3] = static_cast<float>(iw) * 0.125f;
    }
    return elements;
}

// CPU 侧参考结果。必须和 shaders/compute_readback.hlsl 里的算术保持一致：
//   out = in * 2.0 + float4(1, 2, 3, 4)
// 对生成的输入点阵每一步都是精确的，所以着色器应当逐位一致。
inline ReadbackElement ComputeReadbackExpected(const ReadbackElement& input) {
    ReadbackElement output{};
    output.value[0] = input.value[0] * 2.0f + 1.0f;
    output.value[1] = input.value[1] * 2.0f + 2.0f;
    output.value[2] = input.value[2] * 2.0f + 3.0f;
    output.value[3] = input.value[3] * 2.0f + 4.0f;
    return output;
}

} // namespace common