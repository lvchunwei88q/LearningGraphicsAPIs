// ---------------------------------------------------------------------------
// Vertex.h: the shared vertex formats for the learning examples, plus tiny helpers
// that translate the same data layout into each backend's input descriptions.
//
// Layouts (kept deliberately small, matching the shaders in shaders/*.hlsl):
//   VertexPC   : position (float3) + color (float3)                = 24 bytes
//   VertexPCU  : position (float3) + color (float3) + uv (float2)  = 32 bytes
//   VertexPT   : position (float3) + uv (float2)                   = 20 bytes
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

static_assert(sizeof(VertexPC) == 24, "VertexPC must stay tightly packed at 24 bytes");
static_assert(sizeof(VertexPCU) == 32, "VertexPCU must stay tightly packed at 32 bytes");
static_assert(sizeof(VertexPT) == 20, "VertexPT must stay tightly packed at 20 bytes");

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

} // namespace common

#endif // VOLK_H_ || VULKAN_H_