// ---------------------------------------------------------------------------
// CommonMath.h：两个后端共用的极简、无依赖数学辅助函数。
//
// 为什么不叫 Math.h：Windows 文件系统不区分大小写，而 source/common 在头文件搜索路径里，
// 叫 Math.h 会遮蔽 C 运行库的 <math.h>（MSVC 的 <cmath> 内部会包含它），把标准头全搞坏。
//
// 为什么手写而不是引入数学库：这个项目的目的是看清 D3D12 和 Vulkan 怎么使用矩阵和向量，
// 所以约定必须显式写出来，且两个 API 完全一致（我们想要屏幕上同样的像素）。
//
// 约定（只写一次，免得哪个 demo 搞反了）：
//   * 向量是列向量：变换按 v' = M * v 作用。
//   * float4x4 在数学上按行主序存储：m[row][col]，行 0..3，列 0..3。
//   * 上传到 HLSL：把 float4x4 的 64 字节原样上传，着色器里矩阵用默认列主序声明，
//     然后按行向量相乘：
//         cbuffer Transform : register(b0) { float4x4 mvp; };
//         output.position = mul(float4(pos, 1), mvp);
//     默认列主序布局会把这串行主序字节按转置读入（M^T），而
//     mul(v, M^T) = (M * v)^T——和 CPU 上的 TransformPoint(M, v) 数学上完全一样。
//     （如果声明成 `row_major float4x4`，就得用 mul(M, v) 来乘。
//     两种别混用：本项目统一用「默认列主序 + mul(v, M)」的形式。）
//   * 角度单位是弧度。
//   * D3D12 和 Vulkan 的裁剪空间深度范围都是 [0, 1]（Vulkan 默认是 0..1，
//     D3D12 也是 0..1），所以同一个 Perspective() 矩阵两端通用。Vulkan 的 demo 已经用
//     负高度视口翻转了 Y，所以同一套 Y 朝上的裁剪空间在那边也成立。
//   * LookAt() 使用右手坐标系视角空间：相机看向 -Z。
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

// 4x4 矩阵，行主序存储：m[row][col]。
struct float4x4 {
    float m[4][4];
};

// 除对角线 (1,1,1,1) 外全为 0。
inline float4x4 Identity() {
    float4x4 r{};
    r.m[0][0] = 1.0f;
    r.m[1][1] = 1.0f;
    r.m[2][2] = 1.0f;
    r.m[3][3] = 1.0f;
    return r;
}

// 矩阵乘积 a * b，所以 Multiply(a, b) 作用到向量上表示「先作用 b，再作用 a」。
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

// 右手透视投影，深度范围 [0, 1]（D3D12/Vulkan 裁剪空间）。
// fovYRadians 是纵向完整视场角；aspect = width / height。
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

// 右手 look-at 视角矩阵（视角空间里相机看向 -Z）。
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

// 绕 X 轴旋转（右手定则：+Y 转向 +Z）。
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

// 绕 Y 轴旋转（+Z 转向 +X）。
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

// 绕 Z 轴旋转（+X 转向 +Y）。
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

// 用矩阵变换一个点（假定 w = 1，只返回 xyz；方便 CPU 上快速验算）。
inline float3 TransformPoint(const float4x4& m, const float3& p) {
    return {
        m.m[0][0] * p.x + m.m[0][1] * p.y + m.m[0][2] * p.z + m.m[0][3],
        m.m[1][0] * p.x + m.m[1][1] * p.y + m.m[1][2] * p.z + m.m[1][3],
        m.m[2][0] * p.x + m.m[2][1] * p.y + m.m[2][2] * p.z + m.m[2][3],
    };
}

} // namespace common