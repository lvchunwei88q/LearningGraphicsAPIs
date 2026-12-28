// ---------------------------------------------------------------------------
// DemoAssets.h: deterministic, CPU-only procedural data shared by every D3D12 and
// Vulkan demo.
//
// Before this header, each backend had its own verbatim copy of these generators
// ("keep in sync" comments in both files). The cross-backend pixel gate compares
// screenshots pixel by pixel, so a one-sided edit would silently turn into a
// hard-to-find 1~2 pixel difference. One header compiled by both backends makes
// the two copies impossible to drift apart.
//
// Backend-neutral on purpose: pure C++ (no <windows.h>, no d3d12.h, no volk.h /
// vulkan.h), so the same code is compiled into d3d12_* and vulkan_* targets.
//
// Contents:
//   * GenerateCheckerTexture() — the 64x64 RGBA8 checker used by texture_sampling.
//   * GenerateInstancingData() — the 125 instance matrices + colors used by instancing.
//   * GenerateComputeReadbackInput() / ComputeReadbackExpected() — the 1024 x float4 input lattice
//     and the exact CPU reference result used by compute_buffer_readback.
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
// 1. texture_sampling: procedural 64x64 RGBA8 checker texture
// ===========================================================================
inline constexpr std::uint32_t kCheckerTextureWidth = 64;
inline constexpr std::uint32_t kCheckerTextureHeight = 64;
inline constexpr std::uint32_t kCheckerCellSize = 8; // 8 texels per cell -> 8x8 cells (64x64)

// Builds width x height RGBA8 texels (row y = 0 first = top row, rows tightly packed; default
// 64x64 = the texture_sampling texture) as 8x8-texel cells.
// Why procedural: the repository keeps no binary image assets, both backends can generate
// bit-identical texels from the same ~10 lines of code, and the pattern is chosen so a
// screenshot exposes common bugs immediately:
//   * checker alternation (bright blue vs dim blue) exposes blurry / wrong filtering;
//   * red increases with u (left -> right), green increases with v (top -> bottom), so a
//     flipped V or mirrored U is obvious from the corner colors;
//   * four distinct corner cells act as orientation markers:
//       (0,0)=white (top-left), (7,0)=red (top-right), (0,7)=green (bottom-left), (7,7)=black.
// Requirement: width and height are multiples of kCheckerCellSize and at least 2 cells each
// (the default 64x64 is exactly 8x8 cells). The pixel math is the frozen contract of both
// texture_sampling demos — do not change it.
inline std::vector<std::uint8_t> GenerateCheckerTexture(std::uint32_t width = kCheckerTextureWidth,
                                                        std::uint32_t height = kCheckerTextureHeight) {
    assert(width % kCheckerCellSize == 0 && height % kCheckerCellSize == 0);
    assert(width >= 2 * kCheckerCellSize && height >= 2 * kCheckerCellSize);

    const std::uint32_t cellsX = width / kCheckerCellSize;  // 8 for the default 64-wide texture
    const std::uint32_t cellsY = height / kCheckerCellSize; // 8 for the default 64-high texture

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t cx = x / kCheckerCellSize; // column, left -> right (u)
            const std::uint32_t cy = y / kCheckerCellSize; // row, top -> bottom (v)
            std::uint8_t r = 0, g = 0, b = 0;
            if (cx == 0 && cy == 0) {
                r = 255; g = 255; b = 255; // top-left marker: white
            } else if (cx == cellsX - 1 && cy == 0) {
                r = 255; g = 32; b = 32; // top-right marker: red
            } else if (cx == 0 && cy == cellsY - 1) {
                r = 32; g = 255; b = 32; // bottom-left marker: green
            } else if (cx == cellsX - 1 && cy == cellsY - 1) {
                r = 0; g = 0; b = 0; // bottom-right marker: black
            } else {
                // R rises along u, G rises along v; B alternates like a checkerboard.
                const bool bright = ((cx + cy) & 1u) == 0;
                r = static_cast<std::uint8_t>(40 + (180 * cx) / (cellsX - 1));
                g = static_cast<std::uint8_t>(40 + (180 * cy) / (cellsY - 1));
                b = bright ? 240 : 60;
            }
            const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 4;
            pixels[offset + 0] = r;
            pixels[offset + 1] = g;
            pixels[offset + 2] = b;
            pixels[offset + 3] = 255; // opaque alpha (the PS also forces alpha to 1)
        }
    }
    return pixels;
}

// ===========================================================================
// 2. instancing: deterministic per-instance matrices + colors (125 cubes)
// ===========================================================================
inline constexpr std::uint32_t kInstancingGridDim = 5;
inline constexpr float kInstancingGridSpacing = 2.0f; // world units between neighboring grid cells

// Builds ONE instance record:
//   CPU model matrix M = T(tx, ty, tz) * RotateY(angleY) * Scale(sx, sy, sz) (column-vector
//   convention, same as CommonMath). InstanceData.transform stores the four COLUMNS of M as its
//   four float4 rows (the transposed matrix), so instancing.hlsl can multiply row vectors directly:
//     col0 = ( c*sx, 0,  -s*sx, 0 )
//     col1 = ( 0,    sy, 0,      0 )
//     col2 = ( s*sz, 0,  c*sz,  0 )
//     col3 = ( tx,   ty, tz,     1 )
//   color = (r, g, b, 1).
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

// Generates the grid of instances for instancing (default 5x5x5 = 125 cubes, spacing 2.0,
// centered on the origin: (ix-2)*2, (iy-2)*2, (iz-2)*2 for ix, iy, iz in 0..4; x fastest:
// index = (iz * 5 + iy) * 5 + ix).
//
// Deterministic xorshift32 PRNG seeded with 0x12345678u:
//     state ^= state << 13; state ^= state >> 17; state ^= state << 5;
//     nextFloat() = (state & 0x00FFFFFFu) / 16777216.0f   (in [0, 1))
// Why not std::rand(): its sequence is implementation-defined, so MSVC and another compiler
// could build different scenes (and the two backends must agree pixel for pixel). A fixed
// xorshift32 produces bit-identical values everywhere and keeps frozen screenshots reproducible.
//
// Per instance, consume SEVEN randoms in this exact order:
//   scaleX = 0.36 + 0.16 * r0, scaleY = 0.36 + 0.16 * r1, scaleZ = 0.36 + 0.16 * r2,
//   angleY = 2*pi * r3, colorR = 0.25 + 0.75 * r4, colorG = 0.25 + 0.75 * r5, colorB = 0.25 + 0.75 * r6.
// Changing the seed, the loop nesting or the order of the seven draws changes the scene and
// breaks the cross-backend screenshot match: this is the frozen contract of both instancing demos.
inline std::vector<InstanceData> GenerateInstancingData(std::uint32_t gridDim = kInstancingGridDim,
                                                        float gridSpacing = kInstancingGridSpacing) {
    const int gridCenter = static_cast<int>(gridDim / 2); // index 2 -> coordinate 0 for gridDim 5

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
                const float angleY = 6.28318530718f * nextFloat(); // 2*pi: random Y orientation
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
// 3. compute_buffer_readback: deterministic 1024 x float4 input lattice
// ===========================================================================
// The compute shader computes out = in * 2.0 + float4(1, 2, 3, 4) for every element, and the
// validation compares the GPU result against ComputeReadbackExpected() with tolerance 0. That is
// only fair if every input and every output is EXACTLY representable in IEEE-754 float32: the
// generator below therefore picks multiples of 1/4, 1/2, 1 and 1/8 in the integer part range, so
// mul by 2 (exponent bump) and +1/+2/+3/+4 are exact operations with no rounding at all. A random
// generator (std::rand / Mersenne Twister) would both be implementation-defined across compilers
// and introduce ragged values whose exact-equality check would be testing rounding luck instead
// of the shader/readback path.
inline constexpr std::uint32_t kComputeReadbackElementCount = 1024;          // elements (float4 each)
inline constexpr std::uint32_t kComputeReadbackElementsPerThread = 8;        // each thread processes 8 elements
inline constexpr std::uint32_t kComputeReadbackThreadGroupSize = 64;         // must match [numthreads(64,1,1)]
inline constexpr std::uint32_t kComputeReadbackElementStride = 16;           // float4 = 4 * 4 bytes

// Matches StructuredBuffer<float4> / RWStructuredBuffer<float4> in shaders/compute_readback.hlsl.
struct ReadbackElement {
    float value[4];
};
static_assert(sizeof(ReadbackElement) == kComputeReadbackElementStride,
              "ReadbackElement must stay tightly packed at 16 bytes (one float4)");

// Deterministic input generator (no std::rand): element i gets
//   x = (i % 17 - 8) * 0.25, y = (i % 13 - 6) * 0.5, z = (i % 7 - 3) * 1.0, w = (i % 5 - 2) * 0.125.
// The four different periods (17, 13, 7, 5) make every lane change independently across the
// buffer, so a wrong stride/index/offset immediately shows up as a mismatching element instead of
// a pattern that happens to be constant. All values are exact binary fractions (see above).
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

// The CPU reference result. Must stay identical to the arithmetic in shaders/compute_readback.hlsl:
//   out = in * 2.0 + float4(1, 2, 3, 4)
// Every step is exact for the generated lattice, so the shader is expected to match bit-for-bit.
inline ReadbackElement ComputeReadbackExpected(const ReadbackElement& input) {
    ReadbackElement output{};
    output.value[0] = input.value[0] * 2.0f + 1.0f;
    output.value[1] = input.value[1] * 2.0f + 2.0f;
    output.value[2] = input.value[2] * 2.0f + 3.0f;
    output.value[3] = input.value[3] * 2.0f + 4.0f;
    return output;
}

} // namespace common