// ---------------------------------------------------------------------------
// Vertex.h：学习示例共用的顶点格式，以及把同一份数据布局翻译成各后端输入描述的小辅助函数。
//
// 布局（故意保持精简，和 shaders/*.hlsl 里的着色器对应）：
//   VertexPC   : position (float3) + color (float3)                = 24 字节
//   VertexPCU  : position (float3) + color (float3) + uv (float2)  = 32 字节
//   VertexPT   : position (float3) + uv (float2)                   = 20 字节
//   VertexP    : position (float3)                                 = 12 字节
//   VertexPCA  : position (float3) + color (float4, RGBA)          = 28 字节  (blending_msaa)
//   InstanceData: 4 个 float4 矩阵行（INSTANCE0..3）+ 1 个 float4 颜色 = 80 字节
//
// 3D 位置由 depth_test 和之后所有 3D 示例共用；2D 的 resource_binding 示例保留自己的
// demo::Vertex（float2 position），让它原本 20 字节的布局和行为保持不动。
//
// 后端辅助函数只有在已经包含了对应图形头文件时才会编译
// （D3D12 的 d3d12.h，Vulkan 的 volk.h/vulkan.h）。这样这个头文件保持后端中立，
// 每个 demo 也仍然只看到自己的 API。
// ---------------------------------------------------------------------------
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace common {

// 位置 + 颜色（24 字节）：冻结下来的 depth_test 顶点格式。
struct VertexPC {
    float position[3];
    float color[3];
};

// 位置 + 颜色 + UV（32 字节），给同时需要顶点色和纹理 UV 的 demo 用。
struct VertexPCU {
    float position[3];
    float color[3];
    float uv[2];
};

// 位置 + UV（20 字节）：texture_sampling 的顶点格式（不含逐顶点颜色；
// 像素颜色来自用这个 UV 对纹理的采样）。
struct VertexPT {
    float position[3];
    float uv[2];
};

// 只有位置（12 字节）：instancing 示例的立方体顶点。没有法线也没有顶点色：
// 逐实例颜色加一个简单的由位置推出来的明暗，已经足够看懂立方体了。
struct VertexP {
    float position[3];
};

// 位置 + RGBA 颜色（28 字节）：blending_msaa 的顶点格式。布局和 VertexPC 一样，但颜色有
// 第四个通道，像素着色器才能输出逐顶点 alpha（供混合方程 SRC_ALPHA / INV_SRC_ALPHA 使用）。
// 不透明几何体只要把 alpha 存成 1.0，这样不透明立方体和半透明四边形就共用同一套
// 输入布局和同一对着色器。
struct VertexPCA {
    float position[3];
    float color[4];
};

// 逐实例数据（80 字节），每个实例步进一次（InstanceDataStepRate = 1）：
//   transform[16] : 四个 float4 行，绑定为 INSTANCE0..3（D3D12 语义 INSTANCE0..3 /
//                   Vulkan location 1..4）。这 16 个 float 存的是列向量模型矩阵的「列」
//                   （也就是矩阵的转置），因为 HLSL 会逐行构造 `float4x4(i0, i1, i2, i3)`
//                   并按行向量相乘：
//                   mul(float4(pos, 1), M^T) == M * pos，和本项目里所有按行主序上传的
//                   CBV 矩阵用的是同一套约定。
//   color[4]      : 逐实例 RGBA 色调（用 rgb，a = 1）；绑定为 COLOR。
struct InstanceData {
    float transform[16];
    float color[4];
};

static_assert(sizeof(VertexPC) == 24, "VertexPC must stay tightly packed at 24 bytes");
static_assert(sizeof(VertexPCU) == 32, "VertexPCU must stay tightly packed at 32 bytes");
static_assert(sizeof(VertexPT) == 20, "VertexPT must stay tightly packed at 20 bytes");
static_assert(sizeof(VertexP) == 12, "VertexP must stay tightly packed at 12 bytes");
static_assert(sizeof(VertexPCA) == 28, "VertexPCA must stay tightly packed at 28 bytes");
static_assert(sizeof(InstanceData) == 80, "InstanceData must stay tightly packed at 80 bytes");

} // namespace common

// ---------------------------------------------------------------------------
// D3D12 侧：在本头文件之前包含 <d3d12.h> 才能拿到输入布局辅助函数。
// 语义名对应 HLSL 的 VSInput；格式/偏移必须和上面的结构体一致。
// ---------------------------------------------------------------------------
#if defined(__d3d12_h__)

namespace common {

inline D3D12_INPUT_LAYOUT_DESC VertexPCInputLayout() {
    static const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPC, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPC, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    return D3D12_INPUT_LAYOUT_DESC{elements, static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
}

inline D3D12_INPUT_LAYOUT_DESC VertexPCUInputLayout() {
    static const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCU, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCU, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCU, uv)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    return D3D12_INPUT_LAYOUT_DESC{elements, static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
}

inline D3D12_INPUT_LAYOUT_DESC VertexPTInputLayout() {
    static const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPT, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPT, uv)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    return D3D12_INPUT_LAYOUT_DESC{elements, static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
}

// blending_msaa 布局：POSITION float3 + COLOR float4（28 字节）。语义名对应
// shaders/blending_msaa.hlsl 的 VSInput；不透明和透明两个 PSO 都用它。
inline D3D12_INPUT_LAYOUT_DESC VertexPCAInputLayout() {
    static const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCA, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCA, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    return D3D12_INPUT_LAYOUT_DESC{elements, static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
}

// instancing 布局：输入槽 0 = VertexP 立方体顶点（逐顶点），输入槽 1 = InstanceData
// （逐实例，InstanceDataStepRate = 1）。D3D12 要求同一个输入槽的所有元素使用相同的分类，
// 所以顶点和实例必须分别放在两个槽/缓冲里。
// 语义 INSTANCE0..3 对应 instancing.hlsl 的 VSInput 里的四个 float4 字段。
inline D3D12_INPUT_LAYOUT_DESC VertexPInstancingInputLayout() {
    static const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexP, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"INSTANCE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
         static_cast<UINT>(offsetof(InstanceData, transform) + 0), D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"INSTANCE", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
         static_cast<UINT>(offsetof(InstanceData, transform) + 16), D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"INSTANCE", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
         static_cast<UINT>(offsetof(InstanceData, transform) + 32), D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"INSTANCE", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
         static_cast<UINT>(offsetof(InstanceData, transform) + 48), D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
         static_cast<UINT>(offsetof(InstanceData, color)), D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
    };
    return D3D12_INPUT_LAYOUT_DESC{elements, static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
}

} // namespace common

#endif // __d3d12_h__

// ---------------------------------------------------------------------------
// Vulkan 侧：在本头文件之前包含 <volk.h>（或 <vulkan.h>）。
// binding 0，逐顶点输入；属性 location 的顺序和 D3D12 语义一致。
// ---------------------------------------------------------------------------
#if defined(VOLK_H_) || defined(VULKAN_H_)

namespace common {

// 一段 `stride` 字节顶点的缓冲的 binding 0。
inline VkVertexInputBindingDescription VertexBindingDescription(std::uint32_t stride) {
    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = stride;
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    return binding;
}

inline std::array<VkVertexInputAttributeDescription, 2> VertexPCAttributes() {
    return {{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPC, position))},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPC, color))},
    }};
}

inline std::array<VkVertexInputAttributeDescription, 3> VertexPCUAttributes() {
    return {{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCU, position))},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCU, color))},
        {2, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCU, uv))},
    }};
}

inline std::array<VkVertexInputAttributeDescription, 2> VertexPTAttributes() {
    return {{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPT, position))},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPT, uv))},
    }};
}

// blending_msaa：binding 0，VertexPCA（stride 28）：location 0 POSITION float3，location 1 COLOR float4。
// 对应 dxc 在 blending_msaa.hlsl 里按声明顺序生成的 location。
inline std::array<VkVertexInputAttributeDescription, 2> VertexPCAAttributes() {
    return {{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCA, position))},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCA, color))},
    }};
}

// instancing：binding 0 = VertexP 立方体顶点（逐顶点，stride 12），binding 1 = InstanceData
// （逐实例，stride 80，VK_VERTEX_INPUT_RATE_INSTANCE）。VEGA-2：用
// vkCmdBindVertexBuffers(0, 2, buffers, offsets) 一次绑定两个顶点缓冲。
// location 对应 dxc 在 instancing.hlsl 里按声明顺序生成的：0 POSITION，1..4 INSTANCE0..3，5 COLOR。
inline std::array<VkVertexInputBindingDescription, 2> InstancingBindingDescriptions() {
    VkVertexInputBindingDescription vertexBinding{};
    vertexBinding.binding = 0;
    vertexBinding.stride = sizeof(VertexP);
    vertexBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputBindingDescription instanceBinding{};
    instanceBinding.binding = 1;
    instanceBinding.stride = sizeof(InstanceData);
    instanceBinding.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;

    return {{vertexBinding, instanceBinding}};
}

inline std::array<VkVertexInputAttributeDescription, 6> InstancingAttributes() {
    return {{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexP, position))},
        {1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(InstanceData, transform) + 0)},
        {2, 1, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(InstanceData, transform) + 16)},
        {3, 1, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(InstanceData, transform) + 32)},
        {4, 1, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(InstanceData, transform) + 48)},
        {5, 1, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(InstanceData, color))},
    }};
}

} // namespace common

#endif // VOLK_H_ || VULKAN_H_