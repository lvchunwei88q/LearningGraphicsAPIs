#include "ShaderBinding.h"

#include <cmath>
#include <cstring>
#include <stdexcept>

#include "Log.h"
#include "VkCheck.h"
#include "VkContext.h"

namespace demo {

namespace {

constexpr Vertex kVertices[3] = {
    {{0.00f, 0.70f}, {0.85f, 0.55f, 1.00f}},  // 上：淡紫
    {{0.70f, -0.60f}, {0.35f, 0.85f, 1.00f}}, // 右下：青蓝
    {{-0.70f, -0.60f}, {1.00f, 0.45f, 0.70f}},// 左下：粉
};

// uniform 缓冲的内容（对应 HLSL 里的 SceneData）
struct UniformData {
    float tint[4];
};

uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    throw std::runtime_error("No suitable memory type found");
}

// 创建主机可见 + 一致的缓冲：数据很小，CPU 直接写、GPU 直接读，
// 省掉了「暂存缓冲 + vkCmdCopyBuffer」。真实项目会把顶点数据/纹理放进 device-local 内存再拷过去。
void CreateHostBuffer(VkDevice device, VkPhysicalDevice physical, VkDeviceSize size,
                      VkBufferUsageFlags usage, VkBuffer& outBuffer, VkDeviceMemory& outMemory,
                      void** outMapped) {
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = size;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(device, &info, nullptr, &outBuffer));

    // 分配之前必须先问这个缓冲需要哪些内存类型
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, outBuffer, &req);

    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &outMemory));
    VK_CHECK(vkBindBufferMemory(device, outBuffer, outMemory, 0));
    if (outMapped) {
        VK_CHECK(vkMapMemory(device, outMemory, 0, size, 0, outMapped));
    }
}

} // namespace

ShaderBinding::~ShaderBinding() {
    Shutdown();
}

void ShaderBinding::Create(vk::Context& context) {
    m_device = context.Device();
    CreateDescriptorSetLayout(context);
    CreatePipelineLayout(context);
    CreateBuffers(context);
    CreateDescriptorSet(context);
    LOG_INFO("[Resource binding] set layout + pipeline layout + vertex/UBO buffers + descriptor set ready");
}

// ===========================================================================
// 1. 描述符集布局：描述「这个集合里有哪些 binding」
//    binding 1 来自 dxc 对 register(b1) 的映射
// ===========================================================================
void ShaderBinding::CreateDescriptorSetLayout(vk::Context& context) {
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 1;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // 只有 PS 用它
    binding.pImmutableSamplers = nullptr;

    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = 1;
    info.pBindings = &binding;
    VK_CHECK(vkCreateDescriptorSetLayout(context.Device(), &info, nullptr,
                                         &m_descriptorSetLayout));
}

// ===========================================================================
// 2. 管线布局：= D3D12 的根签名
//    一个描述符集 + 一个 push constant 范围（VS 阶段，16 字节）
// ===========================================================================
void ShaderBinding::CreatePipelineLayout(vk::Context& context) {
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(PushData);

    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &m_descriptorSetLayout;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(context.Device(), &info, nullptr, &m_pipelineLayout));
}

// ===========================================================================
// 3. 顶点缓冲 + uniform 缓冲
// ===========================================================================
void ShaderBinding::CreateBuffers(vk::Context& context) {
    VkDevice device = context.Device();
    VkPhysicalDevice physical = context.PhysicalDevice();

    void* vertexMapped = nullptr;
    CreateHostBuffer(device, physical, sizeof(kVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                     m_vertexBuffer, m_vertexMemory, &vertexMapped);
    std::memcpy(vertexMapped, kVertices, sizeof(kVertices));
    vkUnmapMemory(device, m_vertexMemory); // 顶点数据永不变化：写一次然后取消映射

    CreateHostBuffer(device, physical, sizeof(UniformData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                     m_uniformBuffer, m_uniformMemory, &m_uniformMapped);
}

// ===========================================================================
// 4. 描述符：池 -> 集 -> 把 uniform 缓冲写进去
// ===========================================================================
void ShaderBinding::CreateDescriptorSet(vk::Context& context) {
    VkDevice device = context.Device();

    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    poolSize.descriptorCount = 1;

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_descriptorPool));

    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = m_descriptorPool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &m_descriptorSetLayout;
    VK_CHECK(vkAllocateDescriptorSets(device, &allocInfo, &m_descriptorSet));

    VkDescriptorBufferInfo bufferInfo{};
    bufferInfo.buffer = m_uniformBuffer;
    bufferInfo.offset = 0;
    bufferInfo.range = sizeof(UniformData);

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = m_descriptorSet;
    write.dstBinding = 1;
    write.dstArrayElement = 0;
    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    write.descriptorCount = 1;
    write.pBufferInfo = &bufferInfo;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

// ===========================================================================
// 5. 逐帧绑定：push constants -> 描述符集 -> 顶点缓冲
// ===========================================================================
void ShaderBinding::Bind(VkCommandBuffer cmd, float time) {
    // (1) Push constants：每帧重新计算，三角形慢慢漂移 + 缩放轻轻呼吸。
    //     只要画面在动，就说明 VS 确实每帧都在读这些常量
    PushData push{};
    push.offset[0] = 0.30f * std::sin(time * 0.9f);
    push.offset[1] = 0.08f * std::sin(time * 1.7f);
    const float pulse = 0.38f + 0.05f * std::sin(time * 1.3f);
    push.scale[0] = pulse;
    push.scale[1] = pulse;
    vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), &push);

    // (2) uniform 缓冲：主机可见 + 一致，所以直接 memcpy 就够了（不用 flush）
    UniformData uniform{};
    uniform.tint[0] = 1.0f;
    uniform.tint[1] = 1.0f;
    uniform.tint[2] = 1.0f;
    uniform.tint[3] = 1.0f;
    std::memcpy(m_uniformMapped, &uniform, sizeof(uniform));

    // (3) 描述符集 + 顶点缓冲
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
                            &m_descriptorSet, 0, nullptr);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &offset);
}

void ShaderBinding::Shutdown() {
    VkDevice device = VK_NULL_HANDLE;
    // 这里没有 context 引用；借用之前保存的 device。如果什么都还没创建，直接返回
    // （main 保证调用 Shutdown 之前 GPU 已空闲）
    device = m_device;
    if (device == VK_NULL_HANDLE) {
        return;
    }

    if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr);
    if (m_uniformMapped) {
        vkUnmapMemory(device, m_uniformMemory);
        m_uniformMapped = nullptr;
    }
    if (m_uniformBuffer) {
        vkDestroyBuffer(device, m_uniformBuffer, nullptr);
        vkFreeMemory(device, m_uniformMemory, nullptr);
    }
    if (m_vertexBuffer) {
        vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        vkFreeMemory(device, m_vertexMemory, nullptr);
    }
    if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
    if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);

    m_device = VK_NULL_HANDLE;
    m_descriptorPool = VK_NULL_HANDLE;
    m_descriptorSet = VK_NULL_HANDLE;
    m_uniformBuffer = VK_NULL_HANDLE;
    m_uniformMemory = VK_NULL_HANDLE;
    m_vertexBuffer = VK_NULL_HANDLE;
    m_vertexMemory = VK_NULL_HANDLE;
    m_pipelineLayout = VK_NULL_HANDLE;
    m_descriptorSetLayout = VK_NULL_HANDLE;
}

} // namespace demo