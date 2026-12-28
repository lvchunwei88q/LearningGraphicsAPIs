// ---------------------------------------------------------------------------
// [实例化] Vulkan 资源 —— 创建与一次性上传
//
// 故意从 InstancingDemo.h 拆出（与 D3D12 孪生实现的 InstancingResources.h 以及
// texture_sampling 对称）：本文件负责 Init() 中只创建一次的内容 —— 双附件 render pass
// （颜色 + 深度）、swap chain 视图、D32_FLOAT 深度图像、framebuffer、8 顶点立方体缓冲、
// 36 索引缓冲、125 条逐实例缓冲（矩阵 + 颜色只生成一次，之后不再触碰）和管线。
// InstancingDemo.h 只更新唯一的共享 field-rotation 矩阵并录制帧。
//
// 相比 depth_test / texture_sampling 新增：
//   1. 两个具有不同 step rate 的顶点输入绑定：
//        binding 0: common::VertexP   （8 个立方体角点，步长 12，VK_VERTEX_INPUT_RATE_VERTEX）
//        binding 1: common::InstanceData（125 条记录，步长 80，VK_VERTEX_INPUT_RATE_INSTANCE）
//      location 0 = POSITION（binding 0），location 1..4 = INSTANCE0..3（binding 1，偏移
//      0/16/32/48），location 5 = COLOR（binding 1，偏移 64）。这些 location 正是 dxc 按
//      instancing.hlsl 声明顺序分配的（对 out/debug/shaders/instancing.vs.spv 用 spirv-dis 验证），
//      由 common::InstancingAttributes() 产生；两个绑定来自 common::InstancingBindingDescriptions()。
//      D3D12 对应：common::VertexPInstancingInputLayout() 中的两个输入槽（槽 0 = 逐顶点 VertexP，
//      槽 1 = 逐实例 InstanceData，InstanceDataStepRate = 1）。
//   2. 一个命令缓冲一次绑定两个顶点缓冲 ——
//      vkCmdBindVertexBuffers(cmd, 0, 2, {cubeVB, instanceVB}, {0, 0}) —— 并发起单次
//      vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0)（= DrawIndexedInstanced(36, 125, 0, 0, 0)）：
//      所有 125 个立方体只用一次绘制调用。输入装配器为每个实例重读 8 个顶点，
//      每处理完一个实例把 binding 1 前进 80 字节。
//   3. push constants 增长到 128 字节：SceneData { float4x4 viewProj; float4x4 fieldRotation; }
//      （偏移 0 和 64），VERTEX 阶段，布局与 HLSL SceneData 相同。每帧只有 fieldRotation
//      变化（RotateY(time * 0.25)）；viewProj = P * V 固定，125 个实例矩阵从 Init 起就
//      存放在实例缓冲中（每帧逐实例 CPU 开销为零）。
//      D3D12：根常量 b0，32 个 DWORD（SetGraphicsRoot32BitConstants(0, 32, &scene, 0)）。
//
// 与 depth_test 相同：双附件 render pass（颜色 + D32_FLOAT 深度，清为 1.0，LESS，开启深度写入）、
// 负高度视口、frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT 的背面剔除，
// 以及立方体角点顺序 / CCW 索引绕序。
//
// 实例生成契约（两个后端共享同一实现：
// source/common/DemoAssets.h 中的 common::GenerateInstancingData / common::MakeInstanceData，
// 因此 D3D12 与 Vulkan 示例上传逐位相同的 10,000 字节实例缓冲）：
//   * 5x5x5 网格，kGridSpacing = 2.0，以原点为中心：(ix-2)*2、(iy-2)*2、(iz-2)*2，
//     ix、iy、iz ∈ 0..4（x 方向最快：index = (iz * 5 + iy) * 5 + ix）。
//   * 确定性 xorshift32 PRNG，种子 0x12345678u（使用固定整数 PRNG 而不是
//     std::rand()，使每个编译器产生逐位相同的值）。
//   * 每个实例按固定顺序取七个随机数（scaleX/Y/Z、angleY、colorR/G/B）。
//   * CPU 模型矩阵 M = T(grid) * RotateY(angleY) * Scale(sx, sy, sz)（列向量约定）；
//     InstanceData.transform 把 M 的四个列存为四个 float4 行（转置），
//     使 instancing.hlsl 可以直接左乘行向量。
//   完整契约与精确公式见 DemoAssets.h。
//   * 相机 / 全局常量（与 D3D12 孪生实现共享）：
//       view       = LookAt({9.0, 7.2, 11.5}, {0, 0, 0}, {0, 1, 0})
//       projection = Perspective(0.9 rad, width/height, 0.1, 100)
//       viewProj   = projection * view，只计算一次
//       fieldRotation = RotateY(time * kFieldSpinSpeed)，每帧更新一次
// ---------------------------------------------------------------------------
//       viewProj   = projection * view, computed once
//       fieldRotation = RotateY(time * kFieldSpinSpeed), updated once per frame
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "DemoAssets.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "Vertex.h"

namespace demo {

class InstancingResources {
public:
    static constexpr uint32_t kGridDim = 5;
    static constexpr uint32_t kInstanceCount = kGridDim * kGridDim * kGridDim; // 125 cubes
    static constexpr float kGridSpacing = 2.0f; // world units between neighboring grid cells
    static constexpr float kFieldSpinSpeed = 0.25f; // rad/s, whole-field rotation around world Y

    // Vulkan 中 32 位浮点深度格式写作 VK_FORMAT_D32_SFLOAT（D3D12：DXGI_FORMAT_D32_FLOAT）。
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // [-1, 1]^3 中的 8 个立方体角点（角点顺序/绕序与 depth_test 相同）。VertexP 只含
    // 位置：逐实例颜色 + VS 中廉价的位置明暗取代了法线。
    // 从 D3D12 侧逐字复制（冻结契约）。
    static inline const common::VertexP kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}}, // 0
        {{ 1.0f, -1.0f, -1.0f}}, // 1
        {{ 1.0f,  1.0f, -1.0f}}, // 2
        {{-1.0f,  1.0f, -1.0f}}, // 3
        {{-1.0f, -1.0f,  1.0f}}, // 4
        {{ 1.0f, -1.0f,  1.0f}}, // 5
        {{ 1.0f,  1.0f,  1.0f}}, // 6
        {{-1.0f,  1.0f,  1.0f}}, // 7
    };

    // 36 个 uint16 索引，从外侧看每个面均为 CCW（与 depth_test 相同）。
    // 管线保持 frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT，
    // 因此这些是正面。从 D3D12 侧逐字复制（冻结契约）。
    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // b0 常量，128 字节（D3D12 根常量 <-> Vulkan push constants）。两个矩阵都是
    // 普通 CommonMath 行主序 float4x4 原样上传；HLSL 默认列主序布局会转置读取，
    // 因此 VS 左乘行向量：
    //   world = mul(mul(localPos, model), fieldRotation)；clip = mul(world, viewProj)。
    struct SceneConstants {
        common::float4x4 viewProj;      // P * V, fixed (computed once in Init)
        common::float4x4 fieldRotation; // RotateY(time * kFieldSpinSpeed), one matrix per frame
    };
    static_assert(sizeof(SceneConstants) == 128, "SceneConstants must be 128 bytes (32 push constant words)");

    void Init(vk::Context& context) {
        m_context = &context;

        // 与 depth_test / texture_sampling 相同的依赖顺序：render pass -> 视图/framebuffer
        // -> 几何 + 实例缓冲 -> 管线。
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreateInstanceBuffer();
        CreatePipeline();
    }

    // b0 常量的固定部分：该相机对应的 view * projection。调用方复制它，
    // 每帧覆盖 fieldRotation 后再传给 vkCmdPushConstants。
    static SceneConstants MakeBaseSceneConstants(uint32_t width, uint32_t height) {
        const common::float4x4 view = common::LookAt(
            {9.0f, 7.2f, 11.5f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(width) / static_cast<float>(height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);

        SceneConstants constants{};
        constants.viewProj = common::Multiply(projection, view);
        constants.fieldRotation = common::Identity();
        return constants;
    }

    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer Framebuffer(uint32_t imageIndex) const { return m_framebuffers[imageIndex]; }
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    VkPipeline Pipeline() const { return m_pipeline; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer InstanceBuffer() const { return m_instanceBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序严格相反：管线引用管线布局和 render pass；
        // framebuffer 引用图像视图；缓冲释放各自内存。
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);

        if (m_instanceBuffer) vkDestroyBuffer(device, m_instanceBuffer, nullptr);
        if (m_instanceMemory) vkFreeMemory(device, m_instanceMemory, nullptr);
        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        for (VkFramebuffer framebuffer : m_framebuffers) {
            if (framebuffer) vkDestroyFramebuffer(device, framebuffer, nullptr);
        }
        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        // 我们创建的 swap chain 图像视图必须先于它们包装的 swap chain 销毁（Context::Shutdown）。
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        if (m_renderPass) vkDestroyRenderPass(device, m_renderPass, nullptr);

        m_pipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_instanceBuffer = VK_NULL_HANDLE;
        m_instanceMemory = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_framebuffers.clear();
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        m_colorViews.clear();
        m_renderPass = VK_NULL_HANDLE;
    }

private:
    // 确定性逐实例数据由 common::GenerateInstancingData 在 Init 中生成一次
    // （common/DemoAssets.h，与 D3D12 孪生实现共享）—— 这里没有本地副本，
    // 因此两个后端不会漂移。

    // =======================================================================
    // 1. 有两个附件的 render pass：颜色（swap chain）+ 深度（D32_FLOAT）。
    //    与 depth_test / texture_sampling 相同：125 个重叠立方体需要深度测试。
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        // 附件 0：用于呈现结果的 swap chain 图像（与 VkContext 的 pass 相同）。
        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // ClearRenderTargetView
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // must keep the color for presentation
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // 附件 1：深度缓冲。
        //   loadOp = CLEAR          -> 先把清屏值 1.0（最远）写入每个纹素。
        //   storeOp = DONT_CARE     -> 深度只在本 pass 内读写，之后不再使用。
        //   initialLayout UNDEFINED -> 上一帧内容无关紧要（会被清掉）。
        //   finalLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> pass 结束时图像保持的布局。
        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // 子 pass 运行期间各附件应处的布局。
        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // 子 pass：一个颜色目标加上深度模板附件。若不设置
        // pDepthStencilAttachment，pass 会静默忽略附件 1。
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // 「external -> subpass 0」依赖，覆盖颜色写入和深度测试。
        VkSubpassDependency dependency{};
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        dependency.srcAccessMask = 0;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        const VkAttachmentDescription attachments[2] = {color, depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 1;
        info.pDependencies = &dependency;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_renderPass));
    }

    // =======================================================================
    // 2. 颜色图像视图：每张 swap chain 图像一个（为什么 demo 自行创建见 depth_test）。
    // =======================================================================
    void CreateColorImageViews() {
        VkDevice device = m_context->Device();
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, nullptr));
        std::vector<VkImage> images(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, images.data()));

        m_colorViews.resize(images.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < images.size(); ++i) {
            VkImageViewCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            info.image = images[i];
            info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            info.format = m_context->SwapChainFormat();
            info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            info.subresourceRange.baseMipLevel = 0;
            info.subresourceRange.levelCount = 1;
            info.subresourceRange.baseArrayLayer = 0;
            info.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &info, nullptr, &m_colorViews[i]));
        }
    }

    // =======================================================================
    // 3. 深度缓冲：VkImage（D32_FLOAT，DEVICE_LOCAL）+ VkImageView（aspect = DEPTH）。
    //    与 depth_test 相同（VK_FORMAT_D32_SFLOAT，不是 D3D 写法 D32_FLOAT）。
    // =======================================================================
    void CreateDepthResources() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kDepthFormat;
        imageInfo.extent = {extent.width, extent.height, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_depthImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_depthImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = kDepthFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_depthView));
    }

    // =======================================================================
    // 4. Framebuffer：每张 swap chain 图像一个，各自绑定 {颜色视图, 深度视图}。
    //    附件顺序必须与 render pass 附件索引一致（0 = 颜色，1 = 深度）。
    // =======================================================================
    void CreateFramebuffers() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        m_framebuffers.resize(m_colorViews.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < m_colorViews.size(); ++i) {
            const VkImageView attachments[2] = {m_colorViews[i], m_depthView};
            VkFramebufferCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            info.renderPass = m_renderPass;
            info.attachmentCount = 2;
            info.pAttachments = attachments;
            info.width = extent.width;
            info.height = extent.height;
            info.layers = 1;
            VK_CHECK(vkCreateFramebuffer(device, &info, nullptr, &m_framebuffers[i]));
        }
    }

    // =======================================================================
    // 5. 立方体几何（所有实例共享）：8 个 VertexP（96 字节）+ 36 个 uint16 索引（72 字节）。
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
    // 6. 实例缓冲：125 x 80 字节 = 10,000 字节，位于 host-visible coherent 内存，只写一次。
    //    Vulkan 每个顶点绑定有一个 step rate，因此立方体顶点留在 binding 0
    //    （VK_VERTEX_INPUT_RATE_VERTEX），本缓冲绑定为 binding 1
    //    （VK_VERTEX_INPUT_RATE_INSTANCE）：输入装配器每处理一个实例把它推进 sizeof(InstanceData)，
    //    与 D3D12 的 InstanceDataStepRate = 1 一一对应。
    //    没有逐帧上传，也没有逐实例绘制调用。
    // =======================================================================
    void CreateInstanceBuffer() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        const std::vector<common::InstanceData> instances = common::GenerateInstancingData(kGridDim, kGridSpacing);
        // gridDim 5 x 5 x 5 -> 正好 kInstanceCount（125）条记录，10,000 字节。

        const VkDeviceSize bufferSize = static_cast<VkDeviceSize>(instances.size() * sizeof(common::InstanceData));
        void* mapped = nullptr;
        CreateHostBuffer(device, physical, bufferSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_instanceBuffer, m_instanceMemory, &mapped);
        std::memcpy(mapped, instances.data(), static_cast<std::size_t>(bufferSize));
        vkUnmapMemory(device, m_instanceMemory);

        LOG_INFO("[Instancing] %u instances uploaded (%llu bytes, stride %zu, VK_VERTEX_INPUT_RATE_INSTANCE): "
                 "8-vertex cube + 36 indices -> one vkCmdDrawIndexed per frame",
                 kInstanceCount, static_cast<unsigned long long>(bufferSize),
                 sizeof(common::InstanceData));
    }

    // =======================================================================
    // 7. 管线布局（push constants）+ VkPipeline（相当于 PSO）：
    //    两个顶点绑定（binding 0 逐顶点 VertexP 步长 12，binding 1 逐实例
    //    InstanceData 步长 80）以及与 depth_test 相同的光栅化/深度状态
    //    （BACK 剔除，CCW 正面，D32 LESS + 深度写入）。
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/instancing.vs.spv");
        const auto psCode = common::LoadBinaryFile(SHADER_DIR "/instancing.ps.spv");

        auto makeShaderModule = [device](const std::vector<uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };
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

        // 7.1 顶点输入：实例化部分。
        //     binding 0（逐顶点，步长 12）：location 0 POSITION  R32G32B32_SFLOAT @ 0
        //     binding 1（逐实例，步长 80）：location 1..4 INSTANCE0..3 R32G32B32A32_SFLOAT
        //                                  @ 0/16/32/48，location 5 COLOR R32G32B32A32_SFLOAT @ 64
        //     D3D12 对应：common::VertexPInstancingInputLayout()（槽 0 逐顶点 POSITION，
        //     槽 1 逐实例 INSTANCE0..3 + COLOR，InstanceDataStepRate = 1）。
        const auto bindings = common::InstancingBindingDescriptions();
        const auto attributes = common::InstancingAttributes();
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size());
        vertexInput.pVertexBindingDescriptions = bindings.data();
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInput.pVertexAttributeDescriptions = attributes.data();

        // 三角形列表：36 个索引 = 每个立方体 12 个三角形，共 125 个实例。
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 7.2 负高度视口：Vulkan 中地道的 Y 翻转方式（D3D 裁剪空间 Y 向上，
        //     Vulkan NDC Y 向下）。保持负高度使画面与 D3D12 逐像素一致。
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

        // 7.3 光栅化：与 depth_test 相同的实测绕序规则。
        //     从外部看各面均为 CCW；负高度视口抵消了 Vulkan 的 Y 向下 NDC，
        //     因此光栅化器判断的绕序与 D3D12（FrontCounterClockwise = TRUE）
        //     处于相同的未镜像方向：
        //         frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT。
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.depthClampEnable = VK_FALSE;
        raster.rasterizerDiscardEnable = VK_FALSE;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_BACK_BIT;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

        // 7.4 深度/模板：开启测试、开启写入、LESS 比较、无 stencil（同 depth_test）。
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;

        // 7.5 混合：关闭，不透明立方体直接覆盖颜色目标。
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

        // 7.6 管线布局 = D3D12 根签名：没有描述符集（实例数据经输入装配器进入，
        //     而不是描述符）+ 一个覆盖 Scene { viewProj, fieldRotation }（b0）的 push constant 范围：
        //     128 字节，仅由顶点着色器读取。
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(SceneConstants);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 0;
        layoutInfo.pSetLayouts = nullptr;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 7.7 针对双附件 render pass（D32_FLOAT 深度）组装 VkPipeline（相当于 PSO）。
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
        info.layout = m_pipelineLayout;
        info.renderPass = m_renderPass;
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline created (instancing: binding 0 per-vertex POSITION, binding 1 per-instance "
                 "INSTANCE0..3 + COLOR, D32_FLOAT depth, back-face culling)");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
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
        throw std::runtime_error("Vulkan: no memory type satisfies the requested buffer properties");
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

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews; // one view per swap chain image, for our render pass
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_framebuffers;

    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;
    VkBuffer m_instanceBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_instanceMemory = VK_NULL_HANDLE;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
};

} // namespace demo