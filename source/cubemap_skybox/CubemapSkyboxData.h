// ---------------------------------------------------------------------------
// [Cubemap Skybox] 两端共享的场景数据
//
// 都放在同一个头文件里，保证 D3D12 与 Vulkan 示例吃到的输入逐字节一致：
//   * 6 个程序生成的 64x64 RGBA8 cubemap 面（无图片文件，确定性强），
//   * 24 顶点 / 36 索引、带逐面法线的立方体，
//   * 天空盒视线射线与反射着色器共用的相机常量。
//
// 内存中的 cubemap 面顺序（两个 API 共用）：
//   0 = +X, 1 = -X, 2 = +Y, 3 = -Y, 4 = +Z, 5 = -Z
// 每个面的第 0 行是顶行（D3D12 左上角 texel 约定；Vulkan 把同样的行
// 自顶向下拷进第 i 层）。每个面有自己的底色再加 u/v 渐变、棋盘格和网格线，
// 所以面顺序写错、面翻转或面旋转都会立刻反映到画面上。
// ---------------------------------------------------------------------------
#pragma once

#include <cmath>
#include <cstdint>
#include <vector>

namespace cubemap {

inline constexpr std::uint32_t kFaceSize = 64;   // 每面 64x64 个 texel
inline constexpr std::uint32_t kFaceCount = 6;   // +X, -X, +Y, -Y, +Z, -Z
inline constexpr std::uint32_t kBytesPerPixel = 4; // RGBA8_UNORM

// 两端共用的顶点布局：position（float3）+ normal（float3）= 24 字节。
struct SkyboxVertex {
    float position[3];
    float normal[3];
};
static_assert(sizeof(SkyboxVertex) == 24, "SkyboxVertex must stay tightly packed at 24 bytes");

// 天空盒视线射线与反射向量共用的相机常量。
inline constexpr float kCameraEye[3] = {2.6f, 2.0f, 3.4f};
inline constexpr float kCameraTarget[3] = {0.0f, 0.0f, 0.0f};
inline constexpr float kCameraUp[3] = {0.0f, 1.0f, 0.0f};
inline constexpr float kFovYRadians = 0.9f;

// 24 个顶点：每面 4 个，带朝外的面法线，从外侧看为逆时针（角点顺序
// 与索引表同 texture_sampling，因此 frontFace = CCW 的背面剔除两边一致）。
inline constexpr SkyboxVertex kCubeVertices[24] = {
    // +Z 面，法线 (0, 0, 1)
    {{-1.0f, -1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    {{ 1.0f, -1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    {{ 1.0f,  1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    {{-1.0f,  1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    // -Z 面，法线 (0, 0, -1)
    {{ 1.0f, -1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    {{-1.0f, -1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    {{ 1.0f,  1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    // +X 面，法线 (1, 0, 0)
    {{ 1.0f, -1.0f,  1.0f}, {1.0f, 0.0f, 0.0f}},
    {{ 1.0f, -1.0f, -1.0f}, {1.0f, 0.0f, 0.0f}},
    {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f, 0.0f}},
    {{ 1.0f,  1.0f,  1.0f}, {1.0f, 0.0f, 0.0f}},
    // -X 面，法线 (-1, 0, 0)
    {{-1.0f, -1.0f, -1.0f}, {-1.0f, 0.0f, 0.0f}},
    {{-1.0f, -1.0f,  1.0f}, {-1.0f, 0.0f, 0.0f}},
    {{-1.0f,  1.0f,  1.0f}, {-1.0f, 0.0f, 0.0f}},
    {{-1.0f,  1.0f, -1.0f}, {-1.0f, 0.0f, 0.0f}},
    // +Y 面，法线 (0, 1, 0)
    {{-1.0f,  1.0f,  1.0f}, {0.0f, 1.0f, 0.0f}},
    {{ 1.0f,  1.0f,  1.0f}, {0.0f, 1.0f, 0.0f}},
    {{ 1.0f,  1.0f, -1.0f}, {0.0f, 1.0f, 0.0f}},
    {{-1.0f,  1.0f, -1.0f}, {0.0f, 1.0f, 0.0f}},
    // -Y 面，法线 (0, -1, 0)
    {{-1.0f, -1.0f, -1.0f}, {0.0f, -1.0f, 0.0f}},
    {{ 1.0f, -1.0f, -1.0f}, {0.0f, -1.0f, 0.0f}},
    {{ 1.0f, -1.0f,  1.0f}, {0.0f, -1.0f, 0.0f}},
    {{-1.0f, -1.0f,  1.0f}, {0.0f, -1.0f, 0.0f}},
};

inline constexpr std::uint16_t kCubeIndices[36] = {
     0,  1,  2,  0,  2,  3, // +Z
     4,  5,  6,  4,  6,  7, // -Z
     8,  9, 10,  8, 10, 11, // +X
    12, 13, 14, 12, 14, 15, // -X
    16, 17, 18, 16, 18, 19, // +Y
    20, 21, 22, 20, 22, 23, // -Y
};

// 每个面的底色（RGB 取 0..1）。刻意让各面差别很大，这样面顺序或
// 朝向出错时在截图里一眼就能看出来。
inline constexpr float kFaceBaseColors[6][3] = {
    {0.90f, 0.25f, 0.20f}, // 0 +X：红
    {0.20f, 0.75f, 0.30f}, // 1 -X：绿
    {0.95f, 0.85f, 0.20f}, // 2 +Y：黄（天空 / 天花板）
    {0.20f, 0.40f, 0.85f}, // 3 -Y：蓝（地面）
    {0.80f, 0.25f, 0.80f}, // 4 +Z：品红
    {0.15f, 0.75f, 0.80f}, // 5 -Z：青
};

// 程序生成的 cubemap 数据：6 个面，各 64x64 RGBA8，行自顶向下，紧密排列。
// 每个 texel 的图案（u = x/(W-1), v = y/(H-1)，v 向下增长）：
//   checker = ((x / 8 + y / 8) & 1) ? 1.0 : 0.0
//   brightness = 0.35 + 0.25 * checker + 0.30 * u + 0.10 * (1 - v)
//   网格线（x % 16 == 0 或 y % 16 == 0）：所有通道 +0.15（夹到上限）
// 不对称的 u 和 v 渐变让上下/左右翻转以及 90 度旋转都能被看出来。
inline std::vector<std::uint8_t> GenerateSkyboxFaces() {
    const std::uint32_t w = kFaceSize;
    const std::uint32_t h = kFaceSize;
    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(kFaceCount) * w * h * kBytesPerPixel, 0);
    std::size_t offset = 0;
    for (std::uint32_t face = 0; face < kFaceCount; ++face) {
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const float u = static_cast<float>(x) / static_cast<float>(w - 1);
                const float v = static_cast<float>(y) / static_cast<float>(h - 1);
                const float checker = (((x / 8) + (y / 8)) & 1u) ? 1.0f : 0.0f;
                float brightness = 0.35f + 0.25f * checker + 0.30f * u + 0.10f * (1.0f - v);
                const bool gridLine = (x % 16 == 0) || (y % 16 == 0);
                for (int c = 0; c < 3; ++c) {
                    float value = kFaceBaseColors[face][c] * brightness + (gridLine ? 0.15f : 0.0f);
                    if (value > 1.0f) value = 1.0f;
                    const std::uint8_t byte =
                        static_cast<std::uint8_t>(value * 255.0f + 0.5f);
                    pixels[offset++] = byte;
                }
                pixels[offset++] = 255; // alpha 不透明
            }
        }
    }
    return pixels;
}

} // 命名空间 cubemap