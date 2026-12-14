// ---------------------------------------------------------------------------
// 【资源与绑定】Vulkan 版
//
// 这个文件只干一件事：把"着色器要用的资源"建出来并绑上去
//   1. descriptor set layout（b1 → binding 1 的 uniform buffer）
//   2. pipeline layout（descriptor set + push constant range）
//   3. 顶点缓冲 + uniform buffer（host-visible、持久映射）
//   4. descriptor pool / descriptor set / update
//
// main.cpp 只负责 VkPipeline 和主循环，想看"资源怎么绑"就看这里。
// 对应 D3D12 版：source/resource_binding/d3d12/ShaderBinding.h
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include <cstdint>

namespace vk {
class Context;
}

namespace demo {

// 顶点格式：位置(float2) + 颜色(float3)，和 HLSL 的 VSInput 一一对应
struct Vertex {
    float position[2];
    float color[3];
};

// push constant 的数据（对应 HLSL 的 FrameData，16 字节）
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

    // Vulkan 的"根签名"分成两半：管线要同时拿到 set layout 和 pipeline layout
    VkDescriptorSetLayout DescriptorSetLayout() const { return m_descriptorSetLayout; }
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }

    // 每次 vkCmdDraw 之前调用：推送 push constant → 绑 descriptor set → 绑顶点缓冲
    void Bind(VkCommandBuffer cmd, float time);

private:
    void CreateDescriptorSetLayout(vk::Context& context);
    void CreatePipelineLayout(vk::Context& context);
    void CreateBuffers(vk::Context& context);
    void CreateDescriptorSet(vk::Context& context);

    // 记一份 device，Shutdown 时才不用再传 context 进来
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
