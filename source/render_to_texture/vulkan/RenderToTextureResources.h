// ---------------------------------------------------------------------------
// [Render To Texture] Vulkan 资源 —— 创建与一次性设置
//
// 从 RenderToTextureDemo.h 拆出（与 InstancingResources.h 以及 D3D12 孪生实现的
// RenderToTextureResources.h 相同模式）：本文件负责 Init() 中只创建一次的内容：
//   1. 离屏 render pass：两个附件，颜色（R8G8B8A8_UNORM，CLEAR + STORE）和深度
//      （D32_SFLOAT，CLEAR，storeOp DONT_CARE）。颜色附件开始和结束都处于 COLOR_ATTACHMENT_OPTIMAL：
//      RenderToTextureDemo.h 中的显式 pipeline barrier 负责与 SHADER_READ_ONLY_OPTIMAL 之间的
//      布局转换，对应 D3D12 的 RENDER_TARGET <-> PIXEL_SHADER_RESOURCE。
//   2. 离屏颜色图像（VkImage，R8G8B8A8_UNORM，extent = swap chain 尺寸），usage 为
//      COLOR_ATTACHMENT_BIT | SAMPLED_BIT，并在同一张图像上创建两个 VkImageView：
//        * m_offscreenAttachmentView —— 绑定在场景 framebuffer 中（相当于 RTV）
//        * m_offscreenSampledView    —— 写入 present 描述符 set 的 binding 0（相当于 SRV）
//      一张图像，两个视图，与 D3D12 侧完全对应。图像在 Init 中从 UNDEFINED 一次性转到
//      COLOR_ATTACHMENT_OPTIMAL（一次性命令缓冲），因为离屏 render pass 声明
//      initialLayout = COLOR_ATTACHMENT_OPTIMAL（D3D12：创建时即为 RENDER_TARGET）。
//      深度：VkImage D32_SFLOAT + VkImageView（aspect = DEPTH），仅场景 pass 使用。
//      Framebuffer：{颜色附件视图, 深度视图}，附件顺序 = render pass 索引。
//   3. 立方体几何：8 x common::VertexPC（192 字节）+ 36 个 uint16 索引（72 字节），放在
//      host-visible coherent 缓冲中，逐字复制 D3D12 侧（depth_test 的立方体）。
//   4. Present 采样器：POINT + CLAMP（VK_FILTER_NEAREST min/mag、NEAREST mipmap、U/V/W 上
//      CLAMP_TO_EDGE、无各向异性、无比较、minLod 0、maxLod FLT_MAX）。
//      D3D12 对应：present 根签名中的静态采样器 s0（没有采样器堆）。
//   5. Present 描述符集（set 0）：
//        binding 0：VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE（gOffscreen，t0）  FRAGMENT 阶段
//        binding 1：VK_DESCRIPTOR_TYPE_SAMPLER       （gSampler，s0）    FRAGMENT 阶段
//      D3D12 对应：t0 = shader-visible 堆中的 SRV 描述符表。
//   6. 两个管线，每个 pass 一个：
//        scene   -> 离屏 render pass（R8G8B8A8_UNORM + D32_SFLOAT 深度），VertexPC 输入
//                   （binding 0，步长 24，location 0/1），push constants 64 B VERTEX（b0 mvp），
//                   BACK 剔除 + VK_FRONT_FACE_COUNTER_CLOCKWISE + LESS 深度测试/写入，
//                   管线布局不含任何描述符集（同 depth_test）。
//        present -> VkContext 自带的纯颜色 render pass（swap chain 格式，CLEAR，final
//                   PRESENT_SRC_KHR）；空顶点输入（只用 SV_VertexID），CULL NONE，关闭深度测试，
//                   绑定描述符 set 0，没有 push constants。
//
// 生命周期：在 Init() 中为固定 1280x720 窗口创建一次，在 WaitIdle() 后的 Shutdown() 中释放。
// resize 时需要重建离屏颜色、深度、视图、framebuffer 以及 present 描述符中的图像视图
// （全部在 CreateOffscreenTargets 中）。
//
// 对照表（D3D12 <-> Vulkan）：
//   RTV + DSV + SRV（一张纹理，两个视图）     <-> VkImage + 两个 VkImageView + 附件/深度 framebuffer
//   RENDER_TARGET <-> COLOR_ATTACHMENT_OPTIMAL <-> VkImageMemoryBarrier（oldLayout/newLayout）
//   PIXEL_SHADER_RESOURCE <-> SHADER_READ_ONLY_OPTIMAL <-> VkImageMemoryBarrier
//   t0 SRV 表 + 静态采样器 s0 POINT/CLAMP <-> 描述符 set 0：binding 0 SAMPLED_IMAGE，binding 1 SAMPLER
//   DrawInstanced(3, 1, 0, 0)，空输入布局 <-> vkCmdDraw(3, 1, 0, 0)，零顶点绑定/属性
//   b0 根常量 64 B（仅场景 pass）           <-> push constants 64 B，VERTEX 阶段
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
#include "Vertex.h"

namespace demo {

// Push constant 块：必须匹配 shaders/render_to_texture_scene.hlsl 中的
// `ConstantBuffer<TransformData> Transform : register(b0)`（64 字节）。D3D12 以根常量传入同样 64 字节。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

class RenderToTextureResources {
public:
    static constexpr VkFormat kOffscreenFormat = VK_FORMAT_R8G8B8A8_UNORM; // RGBA8 offscreen color
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;         // offscreen depth (same as depth_test)
    static constexpr uint32_t kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 个立方体角点 + 逐顶点颜色，同 depth_test / D3D12 孪生实现（冻结契约）。
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 个 uint16 索引，从外侧看每个面 CCW（同 depth_test；frontFace = COUNTER_CLOCKWISE）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    void Init(vk::Context& context) {
        m_context = &context;

        // 与其他 Vulkan demo 相同的依赖顺序：render pass -> 离屏目标 /
        // framebuffer（+ 一次性布局转换）-> 几何 -> 采样器 -> 描述符 -> 管线。
        CreateOffscreenRenderPass();
        CreateOffscreenTargets();
        CreateGeometryBuffers();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // --- 场景 pass（pass 1：立方体 -> 离屏）---
    VkRenderPass OffscreenRenderPass() const { return m_offscreenRenderPass; }
    VkFramebuffer OffscreenFramebuffer() const { return m_offscreenFramebuffer; }
    VkPipelineLayout ScenePipelineLayout() const { return m_scenePipelineLayout; }
    VkPipeline ScenePipeline() const { return m_scenePipeline; }
    VkImage OffscreenColorImage() const { return m_offscreenImage; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- Present pass（pass 2：离屏采样图像 -> 后台缓冲）---
    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_descriptorSet; }

    // 在离屏颜色图像上录制布局转换（COLOR_ATTACHMENT_OPTIMAL <->
    // SHADER_READ_ONLY_OPTIMAL）。RenderToTextureDemo.h 在场景 pass 后调用一次，
    // 在 present pass 后调用一次——对应 D3D12 的两个离屏 ResourceBarrier。
    void RecordOffscreenBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_offscreenImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建严格相反：管线引用其布局（以及 render pass）；present 布局引用
        // 描述符集布局；池拥有描述符集；采样器和采样视图已写入描述符；framebuffer 引用
        // 附件 + 深度视图；图像释放各自内存。
        // the framebuffer references the attachment + depth views; images free their memory.
        if (m_presentPipeline) vkDestroyPipeline(device, m_presentPipeline, nullptr);
        if (m_scenePipeline) vkDestroyPipeline(device, m_scenePipeline, nullptr);
        if (m_presentPipelineLayout) vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        if (m_scenePipelineLayout) vkDestroyPipelineLayout(device, m_scenePipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees the set
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        if (m_offscreenFramebuffer) vkDestroyFramebuffer(device, m_offscreenFramebuffer, nullptr);
        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        if (m_offscreenAttachmentView) vkDestroyImageView(device, m_offscreenAttachmentView, nullptr);
        if (m_offscreenSampledView) vkDestroyImageView(device, m_offscreenSampledView, nullptr);
        if (m_offscreenImage) vkDestroyImage(device, m_offscreenImage, nullptr);
        if (m_offscreenMemory) vkFreeMemory(device, m_offscreenMemory, nullptr);
        if (m_offscreenRenderPass) vkDestroyRenderPass(device, m_offscreenRenderPass, nullptr);

        m_presentPipeline = VK_NULL_HANDLE;
        m_scenePipeline = VK_NULL_HANDLE;
        m_presentPipelineLayout = VK_NULL_HANDLE;
        m_scenePipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_offscreenFramebuffer = VK_NULL_HANDLE;
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        m_offscreenAttachmentView = VK_NULL_HANDLE;
        m_offscreenSampledView = VK_NULL_HANDLE;
        m_offscreenImage = VK_NULL_HANDLE;
        m_offscreenMemory = VK_NULL_HANDLE;
        m_offscreenRenderPass = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. 离屏 render pass：两个附件——颜色（RGBA8，CLEAR + STORE）和深度
    //    （D32_SFLOAT，CLEAR，storeOp DONT_CARE）。
    //    颜色附件的 initialLayout 和 finalLayout 都是 COLOR_ATTACHMENT_OPTIMAL：
    //    RenderToTextureDemo.h 中的显式 vkCmdPipelineBarrier 在场景 pass 后把图像移到
    //    SHADER_READ_ONLY_OPTIMAL，在 present pass 后移回 COLOR_ATTACHMENT_OPTIMAL
    //    （D3D12 把同样两个转换写作 RENDER_TARGET -> PIXEL_SHADER_RESOURCE ->
    //    RENDER_TARGET）。它不是 finalLayout = SHADER_READ_ONLY_OPTIMAL，因此 pass 结束后
    //    图像实际布局正好是屏障命名的 oldLayout，屏障的 srcAccessMask（COLOR_ATTACHMENT_WRITE）
    //    也与写入匹配。图像在 CreateOffscreenTargets() 中一次性从 UNDEFINED 转到
    //    COLOR_ATTACHMENT_OPTIMAL，使第一个 pass 开始时处于其 initialLayout 承诺的布局
    //    （D3D12：创建时即为 RENDER_TARGET 状态）。
    // =======================================================================
    // =======================================================================
    void CreateOffscreenRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = kOffscreenFormat;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearRenderTargetView(kClearColor)
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // keep the result: pass 2 samples this image
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; // depth is never read after the pass
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; // contents discarded by the clear
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // 两个依赖（与 depth_test 的颜色+深度 pass 使用同一对）：
        //   external -> subpass 0：pass 之前这里不采样任何内容，但 pass 的颜色和深度写入
        //                           需等待 COLOR_ATTACHMENT_OUTPUT / fragment tests，并等待
        //                           颜色附件的布局转换进入 COLOR_ATTACHMENT_OPTIMAL。
        //   subpass 0 -> external：pass 的所有颜色/深度写入对 FRAGMENT_SHADER 读取可见
        //                           （present pass 采样颜色图像），也对下一帧的
        //                           COLOR_ATTACHMENT_OUTPUT 写入可见——这正是
        //                           vkCmdEndRenderPass 之后手动屏障所转换的内容。
        //                           what the manual barriers after vkCmdEndRenderPass then transition.
        VkSubpassDependency dependencies[2]{};
        dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        dependencies[0].dstSubpass = 0;
        dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        dependencies[0].srcAccessMask = 0;
        dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        dependencies[1].srcSubpass = 0;
        dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependencies[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        const VkAttachmentDescription attachments[2] = {color, depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 2;
        info.pDependencies = dependencies;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_offscreenRenderPass));
    }

    // =======================================================================
    // 2. 离屏颜色 + 深度目标、它们的视图以及唯一的 framebuffer。
    //    颜色图像不是 swap chain 图像：它是一张普通 device-local VkImage，创建时为
    //    UNDEFINED 并一次性转到 COLOR_ATTACHMENT_OPTIMAL，并在同一块 GPU 图像上
    //    获得两个视图：
    //      * m_offscreenAttachmentView —— 场景 framebuffer 的颜色附件（pass 1 写入）
    //      * m_offscreenSampledView    —— 描述符的 SAMPLED_IMAGE（pass 2 采样）
    //    深度图像只在 pass 1 内为立方体提供深度测试；present pass 在 VkContext 的纯颜色
    //    render pass 中运行，从不接触它。
    // =======================================================================
    void CreateOffscreenTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- 离屏颜色图像：R8G8B8A8_UNORM，COLOR_ATTACHMENT_BIT | SAMPLED_BIT ---
        VkImageCreateInfo colorInfo{};
        colorInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        colorInfo.imageType = VK_IMAGE_TYPE_2D;
        colorInfo.format = kOffscreenFormat;
        colorInfo.extent = {extent.width, extent.height, 1};
        colorInfo.mipLevels = 1;
        colorInfo.arrayLayers = 1;
        colorInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        colorInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        colorInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        colorInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        colorInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &colorInfo, nullptr, &m_offscreenImage));

        VkMemoryRequirements colorRequirements{};
        vkGetImageMemoryRequirements(device, m_offscreenImage, &colorRequirements);
        VkMemoryAllocateInfo colorAlloc{};
        colorAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        colorAlloc.allocationSize = colorRequirements.size;
        colorAlloc.memoryTypeIndex = FindMemoryType(physical, colorRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &colorAlloc, nullptr, &m_offscreenMemory));
        VK_CHECK(vkBindImageMemory(device, m_offscreenImage, m_offscreenMemory, 0));

        // 同一张图像的两个视图（D3D12：RTV + SRV）。相同格式/aspect/level；保留为两个
        // 独立对象，使代码读起来与 D3D12 孪生实现一致（附件视图、描述符视图），
        // 也便于之后独立修改（例如给 SRV 加 swizzle）。
        auto makeColorView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kOffscreenFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeColorView(m_offscreenImage, m_offscreenAttachmentView);
        makeColorView(m_offscreenImage, m_offscreenSampledView);

        // --- 离屏深度图像：D32_SFLOAT，仅作为深度附件 ---
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = kDepthFormat;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depthInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthInfo, nullptr, &m_depthImage));

        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &depthRequirements);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthRequirements.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = m_depthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = kDepthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthViewInfo.subresourceRange.baseMipLevel = 0;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.baseArrayLayer = 0;
        depthViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &depthViewInfo, nullptr, &m_depthView));

        // --- 唯一的离屏 framebuffer：附件顺序 = render pass 索引 {color, depth} ---
        const VkImageView attachments[2] = {m_offscreenAttachmentView, m_depthView};
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_offscreenRenderPass;
        fbInfo.attachmentCount = 2;
        fbInfo.pAttachments = attachments;
        fbInfo.width = extent.width;
        fbInfo.height = extent.height;
        fbInfo.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_offscreenFramebuffer));

        // --- 一次性布局转换：UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL ---
        // 离屏 render pass 声明 initialLayout = COLOR_ATTACHMENT_OPTIMAL，因此第一个 pass
        // 开始前图像必须实际处于该布局。D3D12 通过在创建资源时指定
        // D3D12_RESOURCE_STATE_RENDER_TARGET 免费得到这一点；Vulkan 图像总是从 UNDEFINED
        // 开始，需要显式屏障。一次性命令缓冲 + 队列等待，与 texture_sampling 中
        // 纹理上传相同的辅助模式。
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

        // 仅布局转换（尚未写入或读取数据）：srcStage TOP_OF_PIPE / access 0，
        // dstStage COLOR_ATTACHMENT_OUTPUT / COLOR_ATTACHMENT_WRITE，面向第一个场景 pass。
        RecordImageBarrier(initCmd, m_offscreenImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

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

        LOG_INFO("[RenderToTexture] offscreen %ux%u R8G8B8A8_UNORM (VkImage COLOR_ATTACHMENT|SAMPLED, initial -> COLOR_ATTACHMENT_OPTIMAL) + %s depth ready; attachment + sampled views (one image, two views); present sampler POINT+CLAMP",
                 extent.width, extent.height, "D32_SFLOAT");
    }

    // =======================================================================
    // 3. 立方体几何：8 x VertexPC（192 字节）+ 36 个 uint16 索引（72 字节），同 depth_test。
    //    Host-visible + coherent：CPU 写一次，GPU 直接读取（D3D12：upload 堆）。
    // =======================================================================
    void CreateGeometryBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        void* vertexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_vertexBuffer, m_vertexMemory, &vertexMapped);
        std::memcpy(vertexMapped, kCubeVertices, sizeof(kCubeVertices));
        vkUnmapMemory(device, m_vertexMemory);

        void* indexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeIndices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &indexMapped);
        std::memcpy(indexMapped, kCubeIndices, sizeof(kCubeIndices));
        vkUnmapMemory(device, m_indexMemory);
    }

    // =======================================================================
    // 4. Present 采样器：POINT min/mag，POINT mipmap，U/V/W 上 CLAMP_TO_EDGE。
    //    D3D12 把同样配置烘焙成 present 根签名中的静态采样器
    //    （D3D12_FILTER_MIN_MAG_MIP_POINT，U/V/W 上 CLAMP，MaxAnisotropy 1，COMPARISON_FUNC_NEVER，
    //    LOD bias 0，MinLOD 0，MaxLOD = D3D12_FLOAT32_MAX，BORDER_COLOR_OPAQUE_BLACK）。
    //    为什么用 POINT + CLAMP：pass 2 是 1280x720 离屏纹理的 1:1 1280x720 拷贝（一个屏幕
    //    像素 = 一个纹素中心），最近邻过滤逐字复现渲染出的纹素，CLAMP 则把全屏三角形
    //    超出 [0, 1] 的 uv 保持在边界。
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;               // D3D12: D3D12_FILTER_MIN_MAG_MIP_POINT
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; // D3D12: D3D12_TEXTURE_ADDRESS_MODE_CLAMP
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;                 // D3D12 MaxAnisotropy = 1 -> no anisotropy
        info.maxAnisotropy = 1.0f;                        // must still be a valid value (1.0..16.0)
        info.compareEnable = VK_FALSE;                    // D3D12: D3D12_COMPARISON_FUNC_NEVER
        info.compareOp = VK_COMPARE_OP_NEVER;
        info.minLod = 0.0f;
        info.maxLod = FLT_MAX;                            // D3D12: MaxLOD = D3D12_FLOAT32_MAX (unlimited)
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; // unused with CLAMP; D3D12 used OPAQUE_BLACK too
        info.unnormalizedCoordinates = VK_FALSE;          // UVs are normalized [0, 1]
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 5. Present pass 的描述符集布局 + 池 + 集：
    //      binding 0：SAMPLED_IMAGE（gOffscreen，t0）  FRAGMENT
    //      binding 1：SAMPLER       （gSampler，s0）    FRAGMENT
    //    与 texture_sampling 相同的两个独立 binding（render_to_texture_present.hlsl 分别声明
    //    Texture2D + SamplerState 两个对象，dxc 在 [[vk::binding(0, 0)]] / [[vk::binding(1, 0)]]
    //    发出 OpTypeImage 和 OpTypeSampler 变量）。
    //    D3D12 对应：shader-visible 描述符表中的 t0 SRV + 静态采样器 s0。
    //    只在 Init 中写入一次（离屏图像视图和采样器从不改变），每帧用
    //    vkCmdBindDescriptorSets 绑定；D3D12 同样只创建一次 SRV + 采样器。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // only the pixel shader calls gOffscreen.Sample
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 2;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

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
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_descriptorPool));

        VkDescriptorSetAllocateInfo setAlloc{};
        setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        setAlloc.descriptorPool = m_descriptorPool;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &m_descriptorSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &setAlloc, &m_descriptorSet));

        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
        imageInfo.imageView = m_offscreenSampledView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // matches the barrier between the passes

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // imageView / imageLayout ignored for SAMPLER

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = m_descriptorSet;
        writes[0].dstBinding = 0;
        writes[0].dstArrayElement = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = &imageInfo;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = m_descriptorSet;
        writes[1].dstBinding = 1;
        writes[1].dstArrayElement = 0;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    }

    // =======================================================================
    // 6. 两个管线，每个 pass 一个。
    //    场景管线  ：针对 m_offscreenRenderPass；VertexPC 输入（binding 0，步长 24，
    //                 location 0 = POSITION，1 = COLOR）；布局只含 push constants
    //                 （64 字节，VERTEX，b0 mvp）；BACK 剔除 + CCW 正面 + LESS 深度
    //                 测试/写入；无混合——状态同 depth_test。
    //    Present 管线：针对 VkContext 自带的 RenderPass()（swap chain 格式，CLEAR，final
    //                  PRESENT_SRC_KHR）；空顶点输入（只用 SV_VertexID）；CULL NONE；
    //                  关闭深度测试/写入；布局 = 描述符 set 0，无 push constants。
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

        // 两条管线共享的状态 --------------------------------
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 负高度视口：与 depth_test / texture_sampling / instancing 相同的 Y 翻转。
        // 它让离屏图像匹配 D3D12 的左上角原点朝向，因此 present pass（同样的负高度
        // 视口）无需翻转任何 UV 就能正立显示。
        // flipping any UV.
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

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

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

        // -------- 场景管线（立方体 -> 离屏 RGBA8 + D32 深度）--------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.ps.spv");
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

            // 顶点输入：binding 0，步长 24（common::VertexPC），location 0 = POSITION
            // （R32G32B32_SFLOAT @ 0），1 = COLOR（R32G32B32_SFLOAT @ 12）——正是 dxc
            // 按 render_to_texture_scene.hlsl 的 VSInput 声明顺序分配的 location。
            // D3D12 对应：common::VertexPCInputLayout()。
            const VkVertexInputBindingDescription binding =
                common::VertexBindingDescription(sizeof(common::VertexPC));
            const auto attributes = common::VertexPCAttributes();
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 1;
            vertexInput.pVertexBindingDescriptions = &binding;
            vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
            vertexInput.pVertexAttributeDescriptions = attributes.data();

            // 光栅化：与 depth_test 相同的实测绕序规则：从外侧看各面 CCW，
            // 负高度视口抵消 Vulkan 的 Y 向下 NDC，因此
            // frontFace = COUNTER_CLOCKWISE + cullMode = BACK 剔除正确的面
            // （D3D12：CullMode = BACK，FrontCounterClockwise = TRUE）。
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_BACK_BIT;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_TRUE;
            depthStencil.depthWriteEnable = VK_TRUE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            // 场景管线布局 = D3D12 场景根签名：只含 push constants，没有描述符集
            // （mvp 通过 push constants 传入），64 字节，由顶点着色器读取。
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(TransformData);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 0;
            layoutInfo.pSetLayouts = nullptr;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_scenePipelineLayout));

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
            info.layout = m_scenePipelineLayout;
            info.renderPass = m_offscreenRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_scenePipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- Present 管线（全屏三角形：离屏采样图像 -> 后台缓冲）--------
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

            // 空顶点输入：VSMain 把 SV_VertexID（gl_VertexIndex）0..2 变成全屏三角形，
            // 因此不绑定顶点缓冲，声明的 binding/attribute 数量均为 0
            // （D3D12：InputLayout = {nullptr, 0}）。
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            // CULL NONE：全屏三角形的绕序取决于 Y 翻转，但无关紧要，
            // 因为它必须始终覆盖整个视口（D3D12：D3D12_CULL_MODE_NONE）。
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            // Present pass 完全没有深度缓冲（VkContext 的 render pass 没有深度附件；
            // D3D12：DSVFormat = UNKNOWN，DepthEnable = FALSE）。
            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            // Present 管线布局 = D3D12 present 根签名：描述符 set 0（采样图像 + 采样器），
            // 没有 push constants。
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_descriptorSetLayout;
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
            // initialLayout UNDEFINED，finalLayout PRESENT_SRC_KHR——每个简单 demo 绘制
            // 的目标 pass，这里复用于 present pass（D3D12 使用后台缓冲 RTV）。
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_presentPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created (scene pass -> offscreen R8G8B8A8_UNORM + D32_SFLOAT depth, back-face culling; "
                 "present pass -> back buffer, SV_VertexID fullscreen triangle, no depth)");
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

    // Host-visible + coherent 缓冲：CPU 通过映射指针写入，GPU 直接读取。
    static void CreateHostBuffer(VkDevice device, VkPhysicalDevice physical, VkDeviceSize size,
                                 VkBufferUsageFlags usage, VkBuffer& outBuffer, VkDeviceMemory& outMemory,
                                 void** outMapped) {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = size;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VK_CHECK(vkCreateBuffer(device, &info, nullptr, &outBuffer));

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

    // 单图像转换：录制覆盖完整颜色子资源的 VkImageMemoryBarrier（布局 + 阶段/访问掩码）。
    // 与 texture_sampling 相同的辅助函数。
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

    // 离屏目标：一张颜色图像 + 两个视图（附件 / 采样），一张深度图像 + 视图。
    VkRenderPass m_offscreenRenderPass = VK_NULL_HANDLE;
    VkImage m_offscreenImage = VK_NULL_HANDLE;
    VkDeviceMemory m_offscreenMemory = VK_NULL_HANDLE;
    VkImageView m_offscreenAttachmentView = VK_NULL_HANDLE;
    VkImageView m_offscreenSampledView = VK_NULL_HANDLE;
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    VkFramebuffer m_offscreenFramebuffer = VK_NULL_HANDLE;

    // 场景立方体几何。
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // Present pass：采样器 + 描述符 set 0（采样图像 + 采样器）。
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    // 两个管线，每个 pass 一个。
    VkPipelineLayout m_scenePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_scenePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;
};

} // namespace demo