// ---------------------------------------------------------------------------
// [Compute Shader] Vulkan 资源 —— 创建与一次性设置
//
// 从 ComputeShaderDemo.h 拆出（与 D3D12 孪生实现的 ComputeShaderResources.h 对称）：
// 本文件负责 Init() 中只创建一次的内容——UAV/SRV 纹理及其两个视图、两个
// 描述符集布局 + 集（compute pass 一个、present pass 一个）、POINT+CLAMP 采样器、
// compute 管线和 present 管线（由未修改的 shaders/render_to_texture_present.hlsl 构建，
// 同 render_to_texture 的 pass 2）。
//
// 相比 render_to_texture 新增的内容：
//   1. 由 COMPUTE shader 写入的纹理：VkImage R8G8B8A8_UNORM，extent 1280x720，usage
//      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT（D3D12：
//      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS + UAV/SRV 描述符）。同一张图像获得
//      两个视图：
//        * m_textureStorageView — STORAGE_IMAGE（compute 写入）   = D3D12 UAV（u0）
//        * m_textureSampledView — SAMPLED_IMAGE（present 采样）   = D3D12 SRV（t0）
//      图像在 Init 中一次性从 UNDEFINED 转到 VK_IMAGE_LAYOUT_GENERAL（一次性命令缓冲），
//      即 storage image 读写的布局（D3D12：初始 D3D12_RESOURCE_STATE_UNORDERED_ACCESS）。
//      D3D12 没有「GENERAL」布局：UNORDERED_ACCESS 就是其 UAV 所在状态，
//      ComputeShaderDemo.h 中的显式转换屏障在 GENERAL <-> SHADER_READ_ONLY_OPTIMAL 之间交替，
//      正如 D3D12 在 UNORDERED_ACCESS <-> PIXEL_SHADER_RESOURCE 之间交替。
//   2. Compute 管线（vkCreateComputePipelines）：着色器模块来自 compute_plasma.cs.spv
//      （入口 "main"，LocalSize 8x8x1），管线布局 = 描述符 set 0
//        binding 0：VK_DESCRIPTOR_TYPE_STORAGE_IMAGE  VK_SHADER_STAGE_COMPUTE_BIT 阶段（gOutput）
//      + 一个 VkPushConstantRange { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ComputeParams) = 16 }
//      （time, width, height, padding——D3D12：b0 根常量，4 个 DWORD，
//      SetComputeRoot32BitConstants(0, 4, &params, 0)）。
//      SPIR-V 必须把 gOutput 声明为 image format Rgba8（HLSL
//      [[vk::image_format("rgba8")]]），匹配 VK_FORMAT_R8G8B8A8_UNORM。下面的图像视图
//      同样使用 VK_FORMAT_R8G8B8A8_UNORM（该格式的 storage image 视图必须支持 storage
//      用途；带 STORAGE 用途的 RGBA8 是 Vulkan 1.1+ 要求且广泛支持）。
//   3. Present 管线：与 render_to_texture 的 present 管线状态完全相同——空顶点
//      输入（SV_VertexID / gl_VertexIndex）、CULL NONE、关闭深度测试/写入，绘制到
//      VkContext 自带的纯颜色 render pass（swap chain 格式，CLEAR，final PRESENT_SRC_KHR）。
//      其管线布局 = 描述符 set 0
//        binding 0：VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  FRAGMENT（gOffscreen）
//        binding 1：VK_DESCRIPTOR_TYPE_SAMPLER        FRAGMENT（gSampler）
//      + 0 个 push constants。采样器 POINT（VK_FILTER_NEAREST）+ CLAMP_TO_EDGE，maxLod FLT_MAX
//      （D3D12：静态采样器 s0，D3D12_FILTER_MIN_MAG_MIP_POINT，CLAMP）。
//      (D3D12: static sampler s0, D3D12_FILTER_MIN_MAG_MIP_POINT, CLAMP).
// 一帧中的资源布局（Vulkan <-> D3D12）：
//   帧开始             ：image = GENERAL                                <-> UNORDERED_ACCESS
//   compute dispatch   ：在 GENERAL 中通过 STORAGE_IMAGE 视图（u0）写入
//   barrier A（demo）  ：GENERAL -> SHADER_READ_ONLY_OPTIMAL            <-> UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE
//                        srcStage COMPUTE_SHADER / SHADER_WRITE -> dstStage FRAGMENT_SHADER / SHADER_READ
//   present pass       ：在 SHADER_READ_ONLY_OPTIMAL 中通过 SAMPLED_IMAGE 视图（t0）采样
//   barrier B（demo）  ：SHADER_READ_ONLY_OPTIMAL -> GENERAL            <-> PIXEL_SHADER_RESOURCE -> UNORDERED_ACCESS
//                        srcStage FRAGMENT_SHADER / SHADER_READ -> dstStage COMPUTE_SHADER / SHADER_WRITE
//   后台缓冲           ：由 VkContext::RenderPass() 处理（final PRESENT_SRC_KHR）；无需手动屏障
//   back buffer           : handled by VkContext::RenderPass() (final PRESENT_SRC_KHR); no manual barrier
// Dispatch 几何：[numthreads(8, 8, 1)] -> groups = ceil(width / 8) x ceil(height / 8)，
// 所以 1280x720 = 160 x 90 x 1 组 = 921,600 线程，每个线程都在范围内（着色器也保留
// 防御性边界保护，跳过范围外线程而不写入）。
// a defensive bounds guard that skips out-of-range threads without writing).
// Compute 相关部分的 D3D12 <-> Vulkan 对应：
//   compute 根签名 b0 16B 根常量           <-> compute 管线布局 push constant range 16B，COMPUTE 阶段
//   UAV 描述符表（u0）                     <-> 描述符 set 0 binding 0（STORAGE_IMAGE），compute 布局
//   RWTexture2D<float4> gOutput            <-> image2D Rgba8（[[vk::image_format("rgba8")]]）-> VK_FORMAT_R8G8B8A8_UNORM
//   Dispatch(160, 90, 1)                   <-> vkCmdDispatch(cmd, 160, 90, 1)
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE 屏障 <-> VkImageMemoryBarrier GENERAL -> SHADER_READ_ONLY_OPTIMAL
//   SRV（t0）+ 静态采样器 s0 POINT/CLAMP   <-> 描述符 set 0 binding 0 SAMPLED_IMAGE + binding 1 SAMPLER
//   DrawInstanced(3, 1, 0, 0)              <-> vkCmdDraw(cmd, 3, 1, 0, 0)
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cfloat>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"

namespace demo {

// Push constant 块：必须匹配 shaders/compute_plasma.hlsl 中的
// `ConstantBuffer<ComputeParams> Params : register(b0)`（16 字节）。D3D12 以根常量传入同样 16 字节。
struct ComputeParams {
    float time;
    float width;
    float height;
    float padding;
};
static_assert(sizeof(ComputeParams) == 16, "ComputeParams must be 16 bytes (4 push constant words)");

class ComputeShaderResources {
public:
    // RGBA8_UNORM：与 render_to_texture 的离屏目标格式相同，因此未修改的 present
    // 着色器可以直接工作；写入自动钳制到 [0,1]。见 compute_plasma.hlsl。
    static constexpr VkFormat kTextureFormat = VK_FORMAT_R8G8B8A8_UNORM;
    static constexpr uint32_t kThreadGroupSize = 8; // must match [numthreads(8, 8, 1)] in compute_plasma.hlsl

    void Init(vk::Context& context) {
        m_context = &context;

        // 依赖顺序：纹理（+ 视图 + 初始布局转换）-> 采样器 -> 描述符
        // 集 -> compute 管线 -> present 管线。
        CreateTexture();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // 1280x720 对应 160 x 90 x 1（向上取整，使非 8 倍数尺寸也能覆盖每个纹素）。
    uint32_t DispatchGroupsX() const { return (m_context->Extent().width + kThreadGroupSize - 1) / kThreadGroupSize; }
    uint32_t DispatchGroupsY() const { return (m_context->Extent().height + kThreadGroupSize - 1) / kThreadGroupSize; }

    // --- compute pass ---
    VkPipelineLayout ComputePipelineLayout() const { return m_computePipelineLayout; }
    VkPipeline ComputePipeline() const { return m_computePipeline; }
    VkDescriptorSet ComputeDescriptorSet() const { return m_computeDescriptorSet; }
    VkImage TextureImage() const { return m_textureImage; }

    // --- present pass（复用 render_to_texture_present.hlsl）---
    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_presentDescriptorSet; }

    // 在 compute 写入的纹理上录制布局转换：
    //   GENERAL <-> SHADER_READ_ONLY_OPTIMAL（D3D12：UNORDERED_ACCESS <-> PIXEL_SHADER_RESOURCE）。
    // ComputeShaderDemo.h 在 vkCmdDispatch 后调用一次，在 present pass 后调用一次。
    void RecordTextureBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                              VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                              VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_textureImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建严格相反：管线引用其布局；管线布局引用描述符集布局；
        // 池拥有集；采样器和采样视图已写入 present 集；视图包装图像。
        // sampler and the sampled view were written into the present set; the views wrap the image.
        if (m_presentPipeline) vkDestroyPipeline(device, m_presentPipeline, nullptr);
        if (m_computePipeline) vkDestroyPipeline(device, m_computePipeline, nullptr);
        if (m_presentPipelineLayout) vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        if (m_computePipelineLayout) vkDestroyPipelineLayout(device, m_computePipelineLayout, nullptr);
        if (m_presentDescriptorPool) vkDestroyDescriptorPool(device, m_presentDescriptorPool, nullptr); // frees the set
        if (m_presentSetLayout) vkDestroyDescriptorSetLayout(device, m_presentSetLayout, nullptr);
        if (m_computeDescriptorPool) vkDestroyDescriptorPool(device, m_computeDescriptorPool, nullptr); // frees the set
        if (m_computeSetLayout) vkDestroyDescriptorSetLayout(device, m_computeSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);
        if (m_textureStorageView) vkDestroyImageView(device, m_textureStorageView, nullptr);
        if (m_textureSampledView) vkDestroyImageView(device, m_textureSampledView, nullptr);
        if (m_textureImage) vkDestroyImage(device, m_textureImage, nullptr);
        if (m_textureMemory) vkFreeMemory(device, m_textureMemory, nullptr);

        m_presentPipeline = VK_NULL_HANDLE;
        m_computePipeline = VK_NULL_HANDLE;
        m_presentPipelineLayout = VK_NULL_HANDLE;
        m_computePipelineLayout = VK_NULL_HANDLE;
        m_presentDescriptorPool = VK_NULL_HANDLE;
        m_presentSetLayout = VK_NULL_HANDLE;
        m_presentDescriptorSet = VK_NULL_HANDLE;
        m_computeDescriptorPool = VK_NULL_HANDLE;
        m_computeSetLayout = VK_NULL_HANDLE;
        m_computeDescriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_textureStorageView = VK_NULL_HANDLE;
        m_textureSampledView = VK_NULL_HANDLE;
        m_textureImage = VK_NULL_HANDLE;
        m_textureMemory = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. UAV/SRV 纹理：VkImage（R8G8B8A8_UNORM，1280x720，STORAGE | SAMPLED）+ 两个视图：
    //      m_textureStorageView — compute shader 作为 STORAGE_IMAGE 使用（D3D12：UAV u0）
    //      m_textureSampledView — present shader 作为 SAMPLED_IMAGE 使用（D3D12：SRV t0）
    //    新建 VkImage 总是从 UNDEFINED 开始；dispatch 需要图像处于 GENERAL（唯一允许
    //    storage image 读写的布局），因此 Init 用一次性命令缓冲录制一次
    //    UNDEFINED -> GENERAL。（D3D12 创建纹理时直接设为 D3D12_RESOURCE_STATE_UNORDERED_ACCESS。）
    //    有意不清屏：dispatch 每帧覆盖全部 1280x720 像素。
    // =======================================================================
    // =======================================================================
    void CreateTexture() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kTextureFormat;
        imageInfo.extent = {extent.width, extent.height, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL; // required for storage images
        imageInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_textureImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_textureImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_textureMemory));
        VK_CHECK(vkBindImageMemory(device, m_textureImage, m_textureMemory, 0));

        // 同一张图像的两个视图（相同格式/aspect/level）：
        //   storage view — compute 描述符的 STORAGE_IMAGE（写目标，imageLayout GENERAL）
        //   sampled view — present 描述符的 SAMPLED_IMAGE（读源，SHADER_READ_ONLY_OPTIMAL）
        auto makeTextureView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kTextureFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeTextureView(m_textureImage, m_textureStorageView);
        makeTextureView(m_textureImage, m_textureSampledView);

        // 一次性布局转换：UNDEFINED -> GENERAL（storage-image 布局）。
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = m_context->GraphicsQueueFamily();
        VkCommandPool initPool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &initPool));

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = initPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkCommandBuffer initCmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAlloc, &initCmd));

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(initCmd, &begin));

        // 仅布局：TOP_OF_PIPE / 0 -> COMPUTE_SHADER / SHADER_WRITE（第一次 dispatch 写入）。
        RecordImageBarrier(initCmd, m_textureImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);

        VK_CHECK(vkEndCommandBuffer(initCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &initCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue));

        vkDestroyCommandPool(device, initPool, nullptr); // also frees initCmd

        LOG_INFO("[Compute] UAV %ux%u R8G8B8A8_UNORM (VkImage STORAGE|SAMPLED, initial -> GENERAL) ready: storage view + sampled view; dispatch %ux%ux1 groups of %ux%u threads; present reuses render_to_texture_present.hlsl with POINT+CLAMP",
                 extent.width, extent.height, DispatchGroupsX(), DispatchGroupsY(),
                 kThreadGroupSize, kThreadGroupSize);
    }

    // =======================================================================
    // 2. Present 采样器：POINT min/mag + POINT mipmap，U/V/W 上 CLAMP_TO_EDGE——与
    //    render_to_texture 用于 1:1 离屏拷贝的 POINT+CLAMP 采样器相同
    //    （D3D12：静态采样器 s0，D3D12_FILTER_MIN_MAG_MIP_POINT / D3D12_TEXTURE_ADDRESS_MODE_CLAMP，
    //    MaxAnisotropy 1，COMPARISON_FUNC_NEVER，MinLOD 0，MaxLOD D3D12_FLOAT32_MAX）。
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        info.compareEnable = VK_FALSE;
        info.compareOp = VK_COMPARE_OP_NEVER;
        info.minLod = 0.0f;
        info.maxLod = FLT_MAX;
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        info.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 3. 描述符集（两个布局，各一个集）：
    //      COMPUTE 集（m_computeSetLayout，由 compute 管线布局绑定）：
    //        binding 0：STORAGE_IMAGE  COMPUTE 阶段（gOutput，[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]]）
    //      PRESENT 集（m_presentSetLayout，由 present 管线布局绑定）：
    //        binding 0：SAMPLED_IMAGE  FRAGMENT 阶段（gOffscreen，[[vk::binding(0, 0)]]）
    //        binding 1：SAMPLER        FRAGMENT 阶段（gSampler，   [[vk::binding(1, 0)]]）
    //    D3D12 对应：一个 shader-visible CBV_SRV_UAV 堆，含同一张纹理的两个描述符
    //    —— [0] UAV（u0），[1] SRV（t0）——通过两个不同根签名绑定。
    //    compute 集以 imageLayout = VK_IMAGE_LAYOUT_GENERAL 写入 storage 视图；
    //    present 集以 imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL 写入 sampled 视图。
    //    两者都匹配 ComputeShaderDemo.h 中逐帧屏障让图像进入的布局。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        // --- compute 集：1 个 storage-image binding（compute 阶段）---
        {
            VkDescriptorSetLayoutBinding binding{};
            binding.binding = 0;
            binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            binding.descriptorCount = 1;
            binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; // only the compute shader writes gOutput
            VkDescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = 1;
            layoutInfo.pBindings = &binding;
            VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_computeSetLayout));

            VkDescriptorPoolSize poolSize{};
            poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            poolSize.descriptorCount = 1;
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &poolSize;
            VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_computeDescriptorPool));

            VkDescriptorSetAllocateInfo setAlloc{};
            setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setAlloc.descriptorPool = m_computeDescriptorPool;
            setAlloc.descriptorSetCount = 1;
            setAlloc.pSetLayouts = &m_computeSetLayout;
            VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_computeDescriptorSet));

            VkDescriptorImageInfo storageInfo{};
            storageInfo.sampler = VK_NULL_HANDLE; // ignored for STORAGE_IMAGE
            storageInfo.imageView = m_textureStorageView;
            storageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL; // storage images are accessed in GENERAL

            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = m_computeDescriptorSet;
            write.dstBinding = 0;
            write.dstArrayElement = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            write.pImageInfo = &storageInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }

        // --- present 集：binding 0 sampled image + binding 1 sampler（fragment 阶段）---
        {
            VkDescriptorSetLayoutBinding bindings[2]{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            bindings[1].binding = 1;
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = 2;
            layoutInfo.pBindings = bindings;
            VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_presentSetLayout));

            VkDescriptorPoolSize poolSizes[2]{};
            poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            poolSizes[0].descriptorCount = 1;
            poolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLER;
            poolSizes[1].descriptorCount = 1;
            VkDescriptorPoolCreateInfo poolInfo{};
            poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 2;
            poolInfo.pPoolSizes = poolSizes;
            VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_presentDescriptorPool));

            VkDescriptorSetAllocateInfo setAlloc{};
            setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            setAlloc.descriptorPool = m_presentDescriptorPool;
            setAlloc.descriptorSetCount = 1;
            setAlloc.pSetLayouts = &m_presentSetLayout;
            VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_presentDescriptorSet));

            VkDescriptorImageInfo imageInfo{};
            imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
            imageInfo.imageView = m_textureSampledView;
            imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // matches barrier A in the demo

            VkDescriptorImageInfo samplerInfo{};
            samplerInfo.sampler = m_sampler;

            VkWriteDescriptorSet writes[2]{};
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = m_presentDescriptorSet;
            writes[0].dstBinding = 0;
            writes[0].dstArrayElement = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            writes[0].pImageInfo = &imageInfo;
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstSet = m_presentDescriptorSet;
            writes[1].dstBinding = 1;
            writes[1].dstArrayElement = 0;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            writes[1].pImageInfo = &samplerInfo;
            vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
        }
    }

    // =======================================================================
    // 4. Compute 管线 + present 管线。
    //    Compute：vkCreateComputePipelines 使用 compute_plasma.cs.spv；管线布局 = compute
    //    描述符 set 0 + push constant range 16 B，VK_SHADER_STAGE_COMPUTE_BIT。
    //    Present：与 render_to_texture 为其 pass 2 构建的状态完全相同（空顶点
    //    输入，CULL NONE，关闭深度，负高度视口），针对 VkContext 的 render pass。
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        auto makeShaderModule = [device](const std::vector<std::uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };

        // -------- compute 管线（compute_plasma.hlsl 填充 RGBA8 storage image）--------
        {
            const auto csCode = common::LoadBinaryFile(SHADER_DIR "/compute_plasma.cs.spv");
            VkShaderModule cs = makeShaderModule(csCode);

            // 管线布局 = D3D12 compute 根签名：描述符 set 0（STORAGE_IMAGE）+
            // 一个 push constant range（ComputeParams，16 字节，compute 阶段）。
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(ComputeParams);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_computeSetLayout;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_computePipelineLayout));

            VkComputePipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            info.stage.module = cs;
            info.stage.pName = "main";
            info.layout = m_computePipelineLayout;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_computePipeline));

            vkDestroyShaderModule(device, cs, nullptr);
        }

        // -------- present 管线（全屏三角形：storage image 作为 SRV 采样）--------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.spv");
            VkShaderModule vs = makeShaderModule(vsCode);
            VkShaderModule ps = makeShaderModule(psCode);

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = ps;
            stages[1].pName = "main";

            // 空顶点输入：VSMain 把 SV_VertexID（gl_VertexIndex）0..2 变成全屏三角形
            // （D3D12：InputLayout = {nullptr, 0}）。
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
            inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            inputAssembly.primitiveRestartEnable = VK_FALSE;

            // 负高度视口：与 render_to_texture 的 present pass 相同的 Y 翻转，因此
            // 全屏三角形落点与 D3D12 的 DrawInstanced(3,1,0,0) 一致。
            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = static_cast<float>(extent.height);
            viewport.width = static_cast<float>(extent.width);
            viewport.height = -static_cast<float>(extent.height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{};
            scissor.offset = {0, 0};
            scissor.extent = extent;
            VkPipelineViewportStateCreateInfo viewportState{};
            viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE; // fullscreen triangle: always cover the viewport
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo multisample{};
            multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            multisample.sampleShadingEnable = VK_FALSE;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            VkPipelineColorBlendAttachmentState blendAttachment{};
            blendAttachment.blendEnable = VK_FALSE;
            blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
            blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = 1;
            blend.pAttachments = &blendAttachment;

            // Present 管线布局 = D3D12 present 根签名：描述符 set 0（采样图像
            // + 采样器），没有 push constants。
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_presentSetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_presentPipelineLayout));

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &vertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_presentPipelineLayout;
            // VkContext 自带的 render pass：颜色附件 = swap chain 格式，loadOp CLEAR，
            // finalLayout PRESENT_SRC_KHR（D3D12 使用后台缓冲 RTV）。
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_presentPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created (compute: compute_plasma.cs.spv + 16B push constants + set 0 STORAGE_IMAGE; "
                 "present: reused render_to_texture_present.hlsl, CULL NONE, depth off)");
    }

    // -----------------------------------------------------------------------
    // 小工具函数
    // -----------------------------------------------------------------------
    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("Vulkan: no memory type satisfies the requested resource properties");
    }

    // 单图像转换：录制覆盖完整颜色子资源的 VkImageMemoryBarrier（布局 + 阶段/访问掩码）。
    // 与 texture_sampling / render_to_texture 相同的辅助函数。
    static void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                                   VkImageLayout newLayout, VkPipelineStageFlags srcStage,
                                   VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                                   VkAccessFlags dstAccess) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // UAV/SRV 纹理：一张图像，两个视图（storage / sampled）。
    VkImage m_textureImage = VK_NULL_HANDLE;
    VkDeviceMemory m_textureMemory = VK_NULL_HANDLE;
    VkImageView m_textureStorageView = VK_NULL_HANDLE;
    VkImageView m_textureSampledView = VK_NULL_HANDLE;

    // Present 采样器 + 描述符集：compute（set 0：storage image）和 present（set 0：sampled image + sampler）。
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_computeDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_computeDescriptorSet = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_presentDescriptorSet = VK_NULL_HANDLE;

    // Compute 管线 + present 管线。
    VkPipelineLayout m_computePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_computePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;
};

} // namespace demo