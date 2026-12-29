// ---------------------------------------------------------------------------
// [Cubemap Skybox] shared scene data for both backends
//
// Kept in one header so the D3D12 and Vulkan demos consume byte-identical inputs:
//   * the 6 procedural 64x64 RGBA8 cube-map faces (no image files, deterministic),
//   * the 24-vertex / 36-index cube with per-face normals,
//   * the camera constants used by both the skybox view-ray and the reflection shader.
//
// Cube-map face order in memory (shared by both APIs):
//   0 = +X, 1 = -X, 2 = +Y, 3 = -Y, 4 = +Z, 5 = -Z
// Row 0 of each face is the TOP row (D3D12 top-left texel convention; Vulkan copies the same
// rows top-first into layer i). Each face carries its own base colour plus a u/v gradient, a
// checkerboard and grid lines, so a wrong face order, a flipped face or a rotated face changes
// the image immediately.
// ---------------------------------------------------------------------------
#pragma once

#include <cmath>
#include <cstdint>
#include <vector>

namespace cubemap {

inline constexpr std::uint32_t kFaceSize = 64;   // 64x64 texels per face
inline constexpr std::uint32_t kFaceCount = 6;   // +X, -X, +Y, -Y, +Z, -Z
inline constexpr std::uint32_t kBytesPerPixel = 4; // RGBA8_UNORM

// Vertex layout shared by both backends: position (float3) + normal (float3) = 24 bytes.
struct SkyboxVertex {
    float position[3];
    float normal[3];
};
static_assert(sizeof(SkyboxVertex) == 24, "SkyboxVertex must stay tightly packed at 24 bytes");

// Camera constants shared by the skybox view ray and the reflection vector.
inline constexpr float kCameraEye[3] = {2.6f, 2.0f, 3.4f};
inline constexpr float kCameraTarget[3] = {0.0f, 0.0f, 0.0f};
inline constexpr float kCameraUp[3] = {0.0f, 1.0f, 0.0f};
inline constexpr float kFovYRadians = 0.9f;

// 24 vertices: 4 per face with the outward face normal, CCW seen from outside (same corner order
// and index list as texture_sampling, so back-face culling with frontFace = CCW matches).
inline constexpr SkyboxVertex kCubeVertices[24] = {
    // +Z face, normal (0, 0, 1)
    {{-1.0f, -1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    {{ 1.0f, -1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    {{ 1.0f,  1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    {{-1.0f,  1.0f,  1.0f}, {0.0f, 0.0f, 1.0f}},
    // -Z face, normal (0, 0, -1)
    {{ 1.0f, -1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    {{-1.0f, -1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    {{ 1.0f,  1.0f, -1.0f}, {0.0f, 0.0f, -1.0f}},
    // +X face, normal (1, 0, 0)
    {{ 1.0f, -1.0f,  1.0f}, {1.0f, 0.0f, 0.0f}},
    {{ 1.0f, -1.0f, -1.0f}, {1.0f, 0.0f, 0.0f}},
    {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f, 0.0f}},
    {{ 1.0f,  1.0f,  1.0f}, {1.0f, 0.0f, 0.0f}},
    // -X face, normal (-1, 0, 0)
    {{-1.0f, -1.0f, -1.0f}, {-1.0f, 0.0f, 0.0f}},
    {{-1.0f, -1.0f,  1.0f}, {-1.0f, 0.0f, 0.0f}},
    {{-1.0f,  1.0f,  1.0f}, {-1.0f, 0.0f, 0.0f}},
    {{-1.0f,  1.0f, -1.0f}, {-1.0f, 0.0f, 0.0f}},
    // +Y face, normal (0, 1, 0)
    {{-1.0f,  1.0f,  1.0f}, {0.0f, 1.0f, 0.0f}},
    {{ 1.0f,  1.0f,  1.0f}, {0.0f, 1.0f, 0.0f}},
    {{ 1.0f,  1.0f, -1.0f}, {0.0f, 1.0f, 0.0f}},
    {{-1.0f,  1.0f, -1.0f}, {0.0f, 1.0f, 0.0f}},
    // -Y face, normal (0, -1, 0)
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

// Per-face base colours (RGB in 0..1). Deliberately very different per face so face-order or
// orientation mistakes are obvious in a screenshot.
inline constexpr float kFaceBaseColors[6][3] = {
    {0.90f, 0.25f, 0.20f}, // 0 +X: red
    {0.20f, 0.75f, 0.30f}, // 1 -X: green
    {0.95f, 0.85f, 0.20f}, // 2 +Y: yellow (sky / ceiling)
    {0.20f, 0.40f, 0.85f}, // 3 -Y: blue (ground)
    {0.80f, 0.25f, 0.80f}, // 4 +Z: magenta
    {0.15f, 0.75f, 0.80f}, // 5 -Z: cyan
};

// Procedural cube-map data: 6 faces, each 64x64 RGBA8, rows top-first, tightly packed.
// Pattern per texel (u = x/(W-1), v = y/(H-1), v grows downward):
//   checker = ((x / 8 + y / 8) & 1) ? 1.0 : 0.0
//   brightness = 0.35 + 0.25 * checker + 0.30 * u + 0.10 * (1 - v)
//   grid line (x % 16 == 0 or y % 16 == 0): +0.15 on all channels (clamped)
// The asymmetric u and v gradients make vertical/horizontal flips and 90-degree rotations visible.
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
                pixels[offset++] = 255; // alpha opaque
            }
        }
    }
    return pixels;
}

} // namespace cubemap