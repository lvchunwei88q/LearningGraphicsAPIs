// ---------------------------------------------------------------------------
// [Resources and binding] Vulkan version
//
// This file does exactly one thing: create the resources the shaders need and bind them.
//   1. descriptor set layout (b1 -> a UNIFORM_BUFFER at binding 1)
//   2. pipeline layout (descriptor set + push constant range)
//   3. vertex buffer + uniform buffer (host-visible, persistently mapped)
//   4. descriptor pool / descriptor set / update
//
// main.cpp only owns the VkPipeline and the main loop; to see "how resources are bound", read here.
// D3D12 counterpart: source/resource_binding/d3d12/ShaderBinding.h
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include <cstdint>

namespace vk {
class Context;
}

namespace demo {

// Vertex layout: position (float2) + color (float3), matching the HLSL VSInput one-to-one
struct Vertex {
    float position[2];
    float color[3];
};

// Push constant data (corresponds to FrameData in HLSL, 16 bytes)
struct PushData {
    float offset[2];
    float scale[2];
};

class ShaderBinding {
public:
    ShaderBinding() = default;
    ~ShaderBinding();

    ShaderBinding(const ShaderBinding&) = delete;
    ShaderBinding& operator=(const ShaderBinding&) = delete;

    void Create(vk::Context& context);
    void Shutdown();

    // Vulkan's "root signature" comes in two halves: the pipeline needs both the set layout and the pipeline layout
    VkDescriptorSetLayout DescriptorSetLayout() const { return m_descriptorSetLayout; }
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }

    // Call before each vkCmdDraw: push push constants -> bind the descriptor set -> bind the vertex buffer
    void Bind(VkCommandBuffer cmd, float time);

private:
    void CreateDescriptorSetLayout(vk::Context& context);
    void CreatePipelineLayout(vk::Context& context);
    void CreateBuffers(vk::Context& context);
    void CreateDescriptorSet(vk::Context& context);

    // Keep a copy of the device so Shutdown does not need the context passed in again
    VkDevice m_device = VK_NULL_HANDLE;

    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;

    VkBuffer m_uniformBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_uniformMemory = VK_NULL_HANDLE;
    void* m_uniformMapped = nullptr;
};

} // namespace demo