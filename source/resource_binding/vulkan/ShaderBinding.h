// ---------------------------------------------------------------------------
// [资源与绑定] Vulkan 版本
//
// 这个文件只做一件事：创建着色器需要的资源并把它们绑上去。
//   1. 描述符集布局（b1 -> 在 binding 1 放一个 UNIFORM_BUFFER）
//   2. 管线布局（描述符集 + push constant 范围）
//   3. 顶点缓冲 + uniform 缓冲（主机可见，持久映射）
//   4. 描述符池 / 描述符集 / 更新
//
// main.cpp 只负责 VkPipeline 和主循环；想看「资源怎么绑定」就看这里。
// D3D12 对应版本：source/resource_binding/d3d12/ShaderBinding.h
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include <cstdint>

namespace vk {
class Context;
}

namespace demo {

// 顶点布局：位置 (float2) + 颜色 (float3)，和 HLSL 的 VSInput 一一对应
struct Vertex {
    float position[2];
    float color[3];
};

// Push constant 数据（对应 HLSL 里的 FrameData，16 字节）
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

    // Vulkan 的「根签名」分两半：管线同时需要 set layout 和 pipeline layout
    VkDescriptorSetLayout DescriptorSetLayout() const { return m_descriptorSetLayout; }
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }

    // 每次 vkCmdDraw 之前调用：推 push constants -> 绑描述符集 -> 绑顶点缓冲
    void Bind(VkCommandBuffer cmd, float time);

private:
    void CreateDescriptorSetLayout(vk::Context& context);
    void CreatePipelineLayout(vk::Context& context);
    void CreateBuffers(vk::Context& context);
    void CreateDescriptorSet(vk::Context& context);

    // 保存一份 device，这样 Shutdown 不用再传 context 进来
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