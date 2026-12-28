// ---------------------------------------------------------------------------
// CommonMath.h: a tiny, dependency-free math helper shared by both backends.
//
// Why this is not named Math.h: on Windows the filesystem is case-insensitive and
// source/common is on the include path, so a file named Math.h shadows the C runtime's
// <math.h> that MSVC's <cmath> includes internally (breaking every standard header).
//
// Why hand-rolled instead of pulling in a math library: the point of this project is
// to see how D3D12 and Vulkan consume matrices and vectors, so the conventions must be
// explicit and identical for both APIs (we want the same pixels on screen).
//
// Conventions (written down once so no demo gets them backwards):
//   * Vectors are column vectors: a transform is applied as v' = M * v.
//   * float4x4 stores values mathematically row-major: m[row][col], rows 0..3, cols 0..3.
//   * Uploading to HLSL: upload the 64 bytes of float4x4 unchanged and declare the shader matrix
//     with its default column-major layout, then multiply as a row vector:
//         cbuffer Transform : register(b0) { float4x4 mvp; };
//         output.position = mul(float4(pos, 1), mvp);
//     The default column-major layout reads those row-major bytes transposed (M^T), and
//     mul(v, M^T) = (M * v)^T — mathematically identical to TransformPoint(M, v) on the CPU.
//     (If you instead declared `row_major float4x4`, you would have to multiply as mul(M, v).
//     Do not mix the two: this project uses the default-column-major + mul(v, M) form.)
//   * Angles are radians.
//   * Clip-space depth range is [0, 1] for BOTH D3D12 and Vulkan (Vulkan's default is 0..1
//     and D3D12's is 0..1), so one Perspective() matrix serves both. Vulkan demos already use
//     a negative-height viewport to flip Y, so the same Y-up clip space works there too.
//   * LookAt() uses a right-handed view space: the camera looks down -Z.
// ---------------------------------------------------------------------------
#pragma once

#include <cmath>

namespace common {

struct float3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

inline float3 operator+(const float3& a, const float3& b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}

inline float3 operator-(const float3& a, const float3& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

inline float3 operator*(const float3& a, float s) {
    return {a.x * s, a.y * s, a.z * s};
}

inline float Dot(const float3& a, const float3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline float3 Cross(const float3& a, const float3& b) {
    return {a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x};
}

inline float3 Normalize(const float3& v) {
    const float length = std::sqrt(Dot(v, v));
    if (length <= 0.0f) {
        return {0.0f, 0.0f, 0.0f};
    }
    return v * (1.0f / length);
}

// 4x4 matrix, row-major storage: m[row][col].
struct float4x4 {
    float m[4][4];
};

// All zeros except the diagonal (1,1,1,1).
inline float4x4 Identity() {
    float4x4 r{};
    r.m[0][0] = 1.0f;
    r.m[1][1] = 1.0f;
    r.m[2][2] = 1.0f;
    r.m[3][3] = 1.0f;
    return r;
}

// Matrix product a * b, so Multiply(a, b) applied to a vector means "apply b first, then a".
inline float4x4 Multiply(const float4x4& a, const float4x4& b) {
    float4x4 r{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            r.m[row][col] = a.m[row][0] * b.m[0][col] +
                            a.m[row][1] * b.m[1][col] +
                            a.m[row][2] * b.m[2][col] +
                            a.m[row][3] * b.m[3][col];
        }
    }
    return r;
}

// Right-handed perspective projection with a [0, 1] depth range (D3D12/Vulkan clip space).
// fovYRadians is the full vertical field of view; aspect = width / height.
inline float4x4 Perspective(float fovYRadians, float aspect, float zNear, float zFar) {
    const float f = 1.0f / std::tan(fovYRadians * 0.5f);
    float4x4 r{};
    r.m[0][0] = f / aspect;
    r.m[1][1] = f;
    r.m[2][2] = zFar / (zNear - zFar);
    r.m[2][3] = (zFar * zNear) / (zNear - zFar);
    r.m[3][2] = -1.0f;
    return r;
}

// Right-handed look-at view matrix (camera looks along -Z in view space).
inline float4x4 LookAt(const float3& eye, const float3& target, const float3& up) {
    const float3 forward = Normalize(target - eye);
    const float3 right = Normalize(Cross(forward, up));
    const float3 trueUp = Cross(right, forward);

    float4x4 r = Identity();
    r.m[0][0] = right.x;
    r.m[0][1] = right.y;
    r.m[0][2] = right.z;
    r.m[0][3] = -Dot(right, eye);
    r.m[1][0] = trueUp.x;
    r.m[1][1] = trueUp.y;
    r.m[1][2] = trueUp.z;
    r.m[1][3] = -Dot(trueUp, eye);
    r.m[2][0] = -forward.x;
    r.m[2][1] = -forward.y;
    r.m[2][2] = -forward.z;
    r.m[2][3] = Dot(forward, eye);
    return r;
}

// Rotation about the X axis (right-hand rule: +Y rotates towards +Z).
inline float4x4 RotateX(float radians) {
    const float c = std::cos(radians);
    const float s = std::sin(radians);
    float4x4 r = Identity();
    r.m[1][1] = c;
    r.m[1][2] = -s;
    r.m[2][1] = s;
    r.m[2][2] = c;
    return r;
}

// Rotation about the Y axis (+Z rotates towards +X).
inline float4x4 RotateY(float radians) {
    const float c = std::cos(radians);
    const float s = std::sin(radians);
    float4x4 r = Identity();
    r.m[0][0] = c;
    r.m[0][2] = s;
    r.m[2][0] = -s;
    r.m[2][2] = c;
    return r;
}

// Rotation about the Z axis (+X rotates towards +Y).
inline float4x4 RotateZ(float radians) {
    const float c = std::cos(radians);
    const float s = std::sin(radians);
    float4x4 r = Identity();
    r.m[0][0] = c;
    r.m[0][1] = -s;
    r.m[1][0] = s;
    r.m[1][1] = c;
    return r;
}

// Transforms a point by a matrix (assumes w = 1, returns only xyz; handy for quick CPU checks).
inline float3 TransformPoint(const float4x4& m, const float3& p) {
    return {
        m.m[0][0] * p.x + m.m[0][1] * p.y + m.m[0][2] * p.z + m.m[0][3],
        m.m[1][0] * p.x + m.m[1][1] * p.y + m.m[1][2] * p.z + m.m[1][3],
        m.m[2][0] * p.x + m.m[2][1] * p.y + m.m[2][2] * p.z + m.m[2][3],
    };
}

} // namespace common