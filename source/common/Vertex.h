// ---------------------------------------------------------------------------
// Vertex.h: the shared vertex formats for the learning examples, plus tiny helpers
// that translate the same data layout into each backend's input descriptions.
//
// Layouts (kept deliberately small, matching the shaders in shaders/*.hlsl):
//   VertexPC   : position (float3) + color (float3)                = 24 bytes
//   VertexPCU  : position (float3) + color (float3) + uv (float2)  = 32 bytes
//   VertexPT   : position (float3) + uv (float2)                   = 20 bytes
//   VertexP    : position (float3)                                 = 12 bytes
//   VertexPCA  : position (float3) + color (float4, RGBA)          = 28 bytes  (blending_msaa)
//   InstanceData: 4 float4 matrix rows (INSTANCE0..3) + 1 float4 color = 80 bytes
//
// The 3D position is shared by depth_test and every following 3D example; the 2D
// resource_binding demo keeps its own demo::Vertex (float2 position) so that its
// original 20-byte layout and behavior stay untouched.
//
// The backend helpers are only compiled when the matching graphics header has
// already been included (d3d12.h for D3D12, volk.h/vulkan.h for Vulkan). That way
// this single header stays backend-neutral and each demo still sees only its own API.
// ---------------------------------------------------------------------------
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace common {

// Position + color (24 bytes): the frozen depth_test vertex format.
struct VertexPC {
    float position[3];
    float color[3];
};

// Position + color + UV (32 bytes), for demos that need both vertex color and texture UV.
struct VertexPCU {
    float position[3];
    float color[3];
    float uv[2];
};

// Position + UV (20 bytes): the texture_sampling vertex format (no per-vertex color;
// the pixel color comes from sampling the texture with this UV).
struct VertexPT {
    float position[3];
    float uv[2];
};

// Position only (12 bytes): the instancing demo's cube vertex. No normal and no vertex color:
// per-instance color and a cheap position-derived shade are enough to read the cubes.
struct VertexP {
    float position[3];
};

// Position + RGBA color (28 bytes): the blending_msaa vertex format. Same layout as VertexPC but
// with a fourth color channel so the pixel shader can output per-vertex alpha (used by the blend
// equation SRC_ALPHA / INV_SRC_ALPHA). Opaque geometry simply stores alpha = 1.0, so both the
// opaque cube and the semi-transparent quads share one input layout and one shader pair.
struct VertexPCA {
    float position[3];
    float color[4];
};

// Per-instance data (80 bytes), stepped once per instance (InstanceDataStepRate = 1):
//   transform[16] : four float4 rows, bound as INSTANCE0..3 (D3D12 semantic INSTANCE0..3 /
//                   Vulkan locations 1..4). The 16 floats hold the COLUMNS of the column-vector
//                   model matrix (i.e. the matrix transposed), because HLSL builds
//                   `float4x4(i0, i1, i2, i3)` row by row and multiplies row vectors:
//                   mul(float4(pos, 1), M^T) == M * pos, the same convention every CBV matrix
//                   in this project uses when uploaded row-major.
//   color[4]      : per-instance RGBA tint (rgb used, a = 1); bound as COLOR.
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
// D3D12 side: include <d3d12.h> before this header to get the input layout helpers.
// Semantic names match the HLSL VSInput; format/offset must match the struct above.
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

// Blending_msaa layout: POSITION float3 + COLOR float4 (28 bytes). Semantic names match the
// VSInput of shaders/blending_msaa.hlsl; used by both the opaque and the transparent PSOs.
inline D3D12_INPUT_LAYOUT_DESC VertexPCAInputLayout() {
    static const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCA, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
         static_cast<UINT>(offsetof(VertexPCA, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    return D3D12_INPUT_LAYOUT_DESC{elements, static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
}

// Instancing layout: input slot 0 = VertexP cube vertices (per vertex), input slot 1 = InstanceData
// (per instance, InstanceDataStepRate = 1). D3D12 requires all elements of one input slot to share
// the same classification, so vertices and instances must live in two separate slots/buffers.
// Semantic INSTANCE0..3 match the four float4 fields of instancing.hlsl's VSInput.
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
// Vulkan side: include <volk.h> (or <vulkan.h>) before this header.
// Binding 0, per-vertex input; attribute locations follow the same order as D3D12 semantics.
// ---------------------------------------------------------------------------
#if defined(VOLK_H_) || defined(VULKAN_H_)

namespace common {

// Binding 0 for a buffer of `stride`-byte vertices.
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

// Blending_msaa: binding 0, VertexPCA (stride 28): location 0 POSITION float3, location 1 COLOR float4.
// Matches dxc's declaration order in blending_msaa.hlsl.
inline std::array<VkVertexInputAttributeDescription, 2> VertexPCAAttributes() {
    return {{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCA, position))},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(VertexPCA, color))},
    }};
}

// Instancing: binding 0 = VertexP cube vertices (per vertex, stride 12), binding 1 = InstanceData
// (per instance, stride 80, VK_VERTEX_INPUT_RATE_INSTANCE). VEGA-2: bind both vertex buffers with
// vkCmdBindVertexBuffers(0, 2, buffers, offsets). Locations match dxc's declaration order in
// instancing.hlsl: 0 POSITION, 1..4 INSTANCE0..3, 5 COLOR.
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