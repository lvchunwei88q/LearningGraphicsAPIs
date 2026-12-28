// ---------------------------------------------------------------------------
// [纹理采样] Vulkan 示例：旋转的带纹理立方体（64x64 程序生成 RGBA8 纹理、
// staging 上传 + vkCmdCopyBufferToImage、sampled-image + sampler 描述符集、LINEAR+WRAP 采样器），
// 使用 MVP 变换和 D32_FLOAT 深度缓冲绘制。
//
// 相比 depth_test 新增：
//   1. 2D 纹理：VkImage（R8G8B8A8_UNORM，64x64，1 个 mip）+ VkImageView，由 HOST_VISIBLE
//      staging 缓冲经一次性命令缓冲中的 vkCmdCopyBufferToImage 填充，并伴随拷贝所需的两次
//      布局转换：
//          UNDEFINED -> TRANSFER_DST_OPTIMAL（拷贝前：布局 + 读后写冒险）
//          TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL（拷贝后：让写入对采样器可见）
//      D3D12 对应：DEFAULT 纹理 + GetCopyableFootprints + UPLOAD staging + CopyTextureRegion
//      + 一次 ResourceBarrier COPY_DEST -> PIXEL_SHADER_RESOURCE。
//   2. 描述符集（set 0）包含两个独立绑定，匹配 dxc 为 shaders/texture_sampling.hlsl 生成的
//      SPIR-V（已用 spirv-dis 验证）：
//          binding 0：VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE（gTexture，t0） 阶段 FRAGMENT
//          binding 1：VK_DESCRIPTOR_TYPE_SAMPLER       （gSampler，s0） 阶段 FRAGMENT
//      它不是 combined image sampler：HLSL 把 Texture2D 和 SamplerState 声明为两个独立对象，
//      因此 SPIR-V 中有一个 OpTypeImage 变量和一个 OpTypeSampler 变量，每种描述符类型都必须
//      与对应变量匹配。
//      D3D12 对应：t0 = 通过描述符表绑定的 shader-visible CBV_SRV_UAV 堆中的 SRV；
//      s0 = 烘焙进根签名的静态采样器（无描述符堆槽位，无绑定调用）。
//   3. VkSampler 对象：LINEAR min/mag、LINEAR mipmap、U/V/W 为 WRAP（REPEAT）、关闭各向异性、
//      不比较、LOD bias 0 / maxLod 无限制 —— 与 D3D12 静态采样器的
//      D3D12_FILTER_MIN_MAG_MIP_LINEAR + WRAP 表达相同的过滤方式。
//
// 与 depth_test 保持一致（必须逐位一致，使两个示例的 --freeze-time 截图显示同一个立方体）的部分：
//   - 立方体几何（24 个顶点，每面 4 个，36 个 uint16 索引，从外侧看 CCW），
//   - MVP 组装（RotateY(time*0.8) * RotateX(time*0.48)、LookAt({2.6,2.0,3.4})、
//     Perspective(0.9 rad, aspect, 0.1, 100)），
//   - 深度附件（D32_FLOAT，清为 1.0，LESS，开启深度写入），
//   - 背面剔除：frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = BACK
//     （在 depth_test 上实测；负高度视口不会翻转正面的判断），
//   - 64 字节 push constant 块（TransformData { float4x4 mvp }，VERTEX，偏移 0）。
//
// UV 约定（冻结契约，与 D3D12 共享）：原点在左上角，v 向下增长。
//   Vulkan 侧逐字复制顶点 UV，并按从上到下顺序上传纹素行：
//   common::GenerateCheckerTexture（common/DemoAssets.h，与 D3D12 共享）先写第 y = 0 行，
//   vkCmdCopyBufferToImage 把缓冲第 0 行放入图像第 0 行（纹素 y = 0）；Vulkan 在 uv = (0, 0) 处
//   采样纹素 (0, 0)，这正是 D3D12 的左上角纹素。负高度视口保持屏幕几何方向与 D3D12
//   一致，因此 UV 和图像都不需要翻转。（翻转会把截图中的红/绿角标上下颠倒，
//   使跨后端像素差急剧变大。）
//
// 为什么本示例自行构建 render pass / framebuffer / 深度图像 / swap chain 视图而不直接使用 vk::Context：
// 见 depth_test/vulkan/DepthTestDemo.h —— VkContext 的 render pass 只有颜色附件，
// 而 render pass 是逐 pass 状态，因此每个带纹理 + 深度的示例都基于同一批 swap chain 图像
// 携带自己的双附件 pass（颜色 + 深度）。
// ---------------------------------------------------------------------------
// carries its own two-attachment pass (color + depth) built from the same swap chain images.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <array>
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

// Push constant 块：必须与 shaders/texture_sampling.hlsl 中的
// `ConstantBuffer<TransformData> Transform : register(b0)` 匹配，共 64 字节。D3D12 以根常量传入同样 64 字节。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// common::RunDemo 约定的 Demo 接口：Init(context) / DrawFrame(context, info) / Shutdown(context)。
class TextureSamplingDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;

        // 顺序遵循资源依赖关系：
        //   render pass ->（swap chain 视图 + 深度视图）-> framebuffer -> 几何
        //   -> 纹理（上传在第一帧前完成）-> 采样器 -> 描述符集 -> 管线。
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreateTextureResources();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipeline();
    }

    // info.time 驱动立方体旋转（截图时由 --freeze-time 固定为某个值）。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序严格相反：管线引用管线布局和
        // render pass；管线布局引用描述符集布局；描述符池
        // 拥有描述符集；framebuffer 引用图像视图；缓冲/图像释放各自内存。
        // their memory.
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // also frees the set
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);
        if (m_textureView) vkDestroyImageView(device, m_textureView, nullptr);
        if (m_textureImage) vkDestroyImage(device, m_textureImage, nullptr);
        if (m_textureMemory) vkFreeMemory(device, m_textureMemory, nullptr);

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
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_textureView = VK_NULL_HANDLE;
        m_textureImage = VK_NULL_HANDLE;
        m_textureMemory = VK_NULL_HANDLE;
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
    // =======================================================================
    // 1. 有两个附件的 render pass：颜色（swap chain）+ 深度（D32_FLOAT）。
    //    与 depth_test 相同：纹理由 pixel shader 采样，不会增加 render-pass 附件
    //    （被采样的图像不是由该 pass 写入的）。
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

        // 「external -> subpass 0」依赖覆盖颜色写入和深度测试；D3D12 用绘制前的
        // ResourceBarrier 表达相同的顺序约束。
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
    //    与 depth_test 相同。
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
    // 5. 几何缓冲：24 个顶点（每个 20 字节 = common::VertexPT）+ 36 个 uint16 索引。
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
    // 6. 纹理：VkImage（64x64 R8G8B8A8_UNORM）+ staging 上传 + VkImageView。
    //    D3D12 对应（TextureSamplingResources.h）：
    //      CreateCommittedResource(DEFAULT, COPY_DEST) + GetCopyableFootprints + UPLOAD staging
    //      + CopyTextureRegion + ResourceBarrier(COPY_DEST -> PIXEL_SHADER_RESOURCE) + SRV。
    //    这里需要注意的与 D3D12 的差异：
    //      * Vulkan 没有隐式状态跟踪：每次布局变化都是显式的 VkImageMemoryBarrier，
    //        并且 barrier 还携带内存可见性（srcAccessMask / dstAccessMask）。
    //        纹理在拷贝前后需要两个 barrier。
    //      * 没有 256 字节行步长补齐：bufferRowLength = 0 的 vkCmdCopyBufferToImage 表示
    //        「各行紧密排列」，因此 64 * 4 = 256 字节的行直接连续拷贝。
    // =======================================================================
    void CreateTextureResources() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        // 像素来自 common/DemoAssets.h 中的唯一共享生成器，因此两个后端上传逐位相同的纹素。
        // upload bit-identical texels.
        std::vector<std::uint8_t> pixels = common::GenerateCheckerTexture(kTextureWidth, kTextureHeight);

        // (a) GPU 本地纹理图像。上传需要 TRANSFER_DST_BIT，pixel shader 通过 sampled-image
        //     描述符采样它，因此需要 SAMPLED_BIT。
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kTextureFormat;
        imageInfo.extent = {kTextureWidth, kTextureHeight, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL; // sampled images must use optimal tiling
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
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

        // (b) staging 缓冲：host-visible + coherent，usage 为 TRANSFER_SRC_BIT。CPU 写入
        //     紧密排列的像素（第 0 行 = 顶部行 = 起始字节），然后解除映射。由于内存是
        //     coherent 的，写入对 GPU 可见，无需 vkFlushMappedMemoryRanges。
        const VkDeviceSize stagingSize = static_cast<VkDeviceSize>(pixels.size());
        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        void* stagingMapped = nullptr;
        CreateHostBuffer(device, physical, stagingSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         stagingBuffer, stagingMemory, &stagingMapped);
        std::memcpy(stagingMapped, pixels.data(), pixels.size());
        vkUnmapMemory(device, stagingMemory);

        // (c) 一次性命令缓冲（使用私有的 transient 命令池）：录制拷贝，提交到图形队列，
        //     并等待队列空闲后再释放 staging 缓冲。
        //     D3D12 用临时命令分配器/列表 + ExecuteCommandLists + WaitForGpu() 完成同样的事。
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = m_context->GraphicsQueueFamily();
        VkCommandPool uploadPool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &uploadPool));

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = uploadPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAlloc, &uploadCmd));

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(uploadCmd, &begin));

        // Barrier 1：UNDEFINED -> TRANSFER_DST_OPTIMAL。
        //   * 布局部分：图像起始于 UNDEFINED（旧内容可丢弃），拷贝引擎在
        //     TRANSFER_DST_OPTIMAL 下写入。把 oldLayout 写为 UNDEFINED 也告诉驱动无需保留内容。
        //   * 执行/内存部分：srcStage = TOP_OF_PIPE（队列的「开始」），
        //     dstStage = TRANSFER 且 TRANSFER_WRITE 访问：拷贝中的任何操作都不能在此 barrier
        //     之前运行，且拷贝写入排在其后。缺少 dstAccess 标志的话，写入不保证对
        //     vkCmdCopyBufferToImage 可见。
        //     is not guaranteed to be visible to vkCmdCopyBufferToImage.
        RecordImageBarrier(uploadCmd, m_textureImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        // 拷贝本身：一个区域、一个 mip 层级、一个 layer、完整 64x64 图像。
        //   bufferOffset 0，bufferRowLength 0 = 各行紧密排列（每行 64 * 4 = 256 字节），
        //   bufferImageHeight 0 = 切片紧密排列（对 2D 单切片图像无影响）。
        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {kTextureWidth, kTextureHeight, 1};
        vkCmdCopyBufferToImage(uploadCmd, stagingBuffer, m_textureImage,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        // Barrier 2：TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL。
        //   * 布局部分：pixel shader 必须在 SHADER_READ_ONLY_OPTIMAL 下读取图像，
        //     描述符的 imageLayout 字段也承诺使用该布局。
        //   * 内存部分：srcStage = TRANSFER + TRANSFER_WRITE（等待拷贝完成），
        //     dstStage = FRAGMENT_SHADER + SHADER_READ（让纹素对纹理采样可见）。
        //     render pass 无法替我们完成这次转换：被采样图像不是它的附件，
        //     因此只能用显式 barrier 把上传排在第一次绘制之前。
        RecordImageBarrier(uploadCmd, m_textureImage,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        VK_CHECK(vkEndCommandBuffer(uploadCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &uploadCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue)); // upload finished -> staging buffer and pool are safe to release

        vkDestroyCommandPool(device, uploadPool, nullptr); // also frees uploadCmd
        vkDestroyBuffer(device, stagingBuffer, nullptr);
        vkFreeMemory(device, stagingMemory, nullptr);

        // (d) 描述符指向的视图：颜色 aspect、同样的 R8G8B8A8_UNORM 格式，仅 level 0。
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_textureImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = kTextureFormat;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_textureView));

        LOG_INFO("[Texture] %ux%u RGBA8 procedural texture uploaded (%llu-byte staging, TRANSFER_DST -> "
                 "SHADER_READ_ONLY_OPTIMAL, sampled image ready)",
                 kTextureWidth, kTextureHeight, static_cast<unsigned long long>(stagingSize));
    }

    // =======================================================================
    // 7. 采样器：LINEAR min/mag、LINEAR mipmap、U/V/W 为 REPEAT。
    //    D3D12 把同样的内容作为静态采样器烘焙进根签名
    //    （MIN_MAG_MIP_LINEAR、WRAP、MaxAnisotropy 1、COMPARISON_FUNC_NEVER、LOD bias 0、MaxLOD = max）。
    //    Vulkan 没有静态采样器：必须存在 VkSampler 对象并写入描述符。
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_LINEAR;               // D3D12: D3D12_FILTER_MIN_MAG_MIP_LINEAR
        info.minFilter = VK_FILTER_LINEAR;               //   blends the four nearest texels (smooth cell borders)
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; // matches the mip part of MIN_MAG_MIP_LINEAR;
                                                         //   纹理只有 1 个 mip 层级，因此 LOD 始终为 0
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT; // D3D12: D3D12_TEXTURE_ADDRESS_MODE_WRAP
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;                // D3D12 MaxAnisotropy = 1 -> no anisotropy
        info.maxAnisotropy = 1.0f;                       // must still be a valid value (1.0..16.0)
        info.compareEnable = VK_FALSE;                   // D3D12: D3D12_COMPARISON_FUNC_NEVER
        info.compareOp = VK_COMPARE_OP_NEVER;            //   (a plain filter, not a comparison sampler)
        info.minLod = 0.0f;
        info.maxLod = VK_LOD_CLAMP_NONE;                 // D3D12: MaxLOD = D3D12_FLOAT32_MAX (unlimited)
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; // unused with REPEAT; D3D12 used OPAQUE_BLACK too
        info.unnormalizedCoordinates = VK_FALSE;         // UVs are in [0, 1]
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 8. 描述符集布局 + 池 + 集：binding 0 = SAMPLED_IMAGE，binding 1 = SAMPLER。
    //    为什么用两个不同类型的绑定而不是一个 COMBINED_IMAGE_SAMPLER：
    //      shaders/texture_sampling.hlsl 把 Texture2D gTexture (t0) 和 SamplerState gSampler (s0)
    //      声明为两个独立对象。dxc 的 SPIR-V 编译把它们生成两个独立变量
    //      （set 0 binding 0 是 sampled=1 的 OpTypeImage，set 0 binding 1 是 OpTypeSampler —— 与
    //      [[vk::binding(0, 0)]] / [[vk::binding(1, 0)]] 对应），因此管线的描述符类型必须
    //      与这些变量类型精确匹配。绑定 COMBINED_IMAGE_SAMPLER 会触发 validation 错误，
    //      着色器也会读到垃圾数据。
    //    D3D12 对应：t0 = CBV_SRV_UAV 堆中的 SRV 描述符（通过描述符表绑定）；
    //    s0 = 根签名中的静态采样器（无描述符，无绑定调用）。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // only the pixel shader calls gTexture.Sample
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 2;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

        // 描述符池按所需精确大小配置：1 个 sampled-image 描述符 + 1 个 sampler 描述符，
        // 1 个 descriptor set。（D3D12 对应：保存 SRV 的 shader-visible CBV_SRV_UAV 堆。）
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

        // 一次性写入两个描述符。纹理和采样器从不变化，因此 descriptor set 在 Init 中
        // 写入，每帧只需绑定（vkCmdBindDescriptorSets）—— 类似 D3D12 只创建一次 SRV，
        // 每帧绑定描述符表。
        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = VK_NULL_HANDLE; // ignored for SAMPLED_IMAGE
        imageInfo.imageView = m_textureView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // must match the barrier above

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
    // 9. 管线布局（descriptor set 0 + push constants）+ VkPipeline（相当于 PSO）。
    //    除描述符集/顶点布局外，其余状态都与 depth_test 相同：
    //    负高度视口、COUNTER_CLOCKWISE 正面的背面剔除、LESS 深度
    //    测试 + 深度写入、无混合。
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.vs.spv");
        const auto psCode = common::LoadBinaryFile(SHADER_DIR "/texture_sampling.ps.spv");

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

        // 9.1 顶点输入：binding 0，步长 20 字节（common::VertexPT：float3 position + float2 uv），
        //     两个属性：location 0 = POSITION（R32G32B32_SFLOAT @ 0），
        //               location 1 = TEXCOORD（R32G32_SFLOAT @ 12）。
        //     D3D12 对应：common::VertexPTInputLayout()（两个 D3D12_INPUT_ELEMENT_DESC）。
        const VkVertexInputBindingDescription binding = common::VertexBindingDescription(sizeof(common::VertexPT));
        const auto attributes = common::VertexPTAttributes();
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInput.pVertexAttributeDescriptions = attributes.data();

        // 三角形列表：36 个索引 = 12 个三角形 = 6 个面。
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 9.2 负高度视口：Vulkan 中地道的 Y 翻转方式（D3D 裁剪空间 Y 向上，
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

        // 9.3 光栅化：与 depth_test 相同的实测绕序规则。
        //     从外部看各面均为 CCW；Perspective() 保持裁剪空间 Y 向上；D3D12 的
        //     FrontCounterClockwise = TRUE 已经包含一次 y 向下屏幕镜像，而
        //     负高度视口抵消了 Vulkan 的 Y 向下 NDC，因此两个后端的光栅化器
        //     判断的是同一个未镜像绕序：
        //         frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT。
        //     配 CLOCKWISE 会把立方体画成内外翻转（在 depth_test 上实测：与 D3D12 相差 17.5% 像素，
        //     与反向剔除的 CPU 光栅化器仅差 0.0001%）。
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

        // 9.4 深度/模板：开启测试、开启写入、LESS 比较、无 stencil（同 depth_test）。
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;

        // 9.5 混合：关闭，不透明立方体直接覆盖颜色目标。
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

        // 9.6 管线布局 = D3D12 根签名（少了静态采样器，因为它在 Vulkan 中是描述符）：
        //     descriptor set 0（上述布局）+ 一个覆盖 Transform（b0）的 push constant 范围，
        //     64 字节，仅由顶点着色器读取。
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &m_descriptorSetLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 9.7 针对我们的双附件 render pass（D32_FLOAT 深度）组装 VkPipeline（相当于 PSO）。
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
        LOG_INFO("VkPipeline created (texture sampling: LINEAR+WRAP sampler, D32_FLOAT depth, back-face culling)");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // 每帧：在 CPU 上计算 MVP，绑定管线 + 描述符集，然后执行一次索引绘制。
    // （D3D12 逐帧顺序：SetGraphicsRootSignature/SetPipelineState -> SetGraphicsRoot32BitConstants
    //  -> SetDescriptorHeaps + SetGraphicsRootDescriptorTable -> IASetVertexBuffers/IASetIndexBuffer -> draw。）
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        // 变换：与 D3D12 侧使用相同的公式和相同的结合顺序，使两个窗口的画面姿态
        // 精确一致，直到上传矩阵的最后一位。
        // MVP = P * (V * W)（列向量约定，因此最右侧矩阵先作用）。
        const common::float4x4 world = ComputeModelMatrix(time);
        const common::float4x4 view = ComputeViewMatrix();
        const common::float4x4 projection = ComputeProjectionMatrix();
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // 两个清屏值按附件顺序排列：[0] = 颜色，[1] = 深度（1.0 = 最远，即「空」）。
        VkClearValue clears[2]{};
        clears[0].color.float32[0] = common::kClearColor[0];
        clears[0].color.float32[1] = common::kClearColor[1];
        clears[0].color.float32[2] = common::kClearColor[2];
        clears[0].color.float32[3] = common::kClearColor[3];
        clears[1].depthStencil.depth = 1.0f;
        clears[1].depthStencil.stencil = 0;

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_renderPass;
        pass.framebuffer = m_framebuffers[frame.imageIndex]; // {color view, depth view}
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context->Extent();
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

        // descriptor set 0 = { binding 0: 纹理（SAMPLED_IMAGE），binding 1: 采样器（SAMPLER） }。
        // 该 set 在 Init 中写入一次；绑定状态属于命令缓冲，因此每帧都要重新绑定
        // （D3D12 出于同样原因每帧重新绑定 SRV 描述符表）。
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
                                &m_descriptorSet, 0, nullptr);

        // 把本帧 MVP 推入管线布局的 push constant 范围（D3D12：
        // 在根参数 0 上调用 SetGraphicsRoot32BitConstants，传 16 个 DWORD）。
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);

        // 绑定顶点缓冲（binding 0，偏移 0）和索引缓冲（uint16 索引）。
        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        // 36 个索引 -> 12 个三角形；每个顶点只变换一次，并被共享它的面复用。
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // -----------------------------------------------------------------------
    // CPU 侧变换：与 D3D12 侧以及 depth_test 相同（common::CommonMath.h）。
    // -----------------------------------------------------------------------
    common::float4x4 ComputeModelMatrix(float time) const {
        const float angle = time * 0.8f;
        return common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
    }

    common::float4x4 ComputeViewMatrix() const {
        return common::LookAt(common::float3{2.6f, 2.0f, 3.4f},
                              common::float3{0.0f, 0.0f, 0.0f},
                              common::float3{0.0f, 1.0f, 0.0f});
    }

    common::float4x4 ComputeProjectionMatrix() const {
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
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
    // 用于顶点/索引缓冲以及临时上传 staging 缓冲。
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

    // 单图像转换：记录覆盖完整颜色子资源的 VkImageMemoryBarrier（布局 + 阶段/访问掩码）。
    // the full color subresource.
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

    // -----------------------------------------------------------------------
    // 场景数据（与 D3D12 侧共享的冻结契约）
    // -----------------------------------------------------------------------
    static constexpr uint32_t kTextureWidth = 64;
    static constexpr uint32_t kTextureHeight = 64;

    // D3D12 中格式名为 DXGI_FORMAT_R8G8B8A8_UNORM；Vulkan 写作 VK_FORMAT_R8G8B8A8_UNORM。
    static constexpr VkFormat kTextureFormat = VK_FORMAT_R8G8B8A8_UNORM;
    // Vulkan 中 32 位浮点深度格式为 VK_FORMAT_D32_SFLOAT（D3D12：DXGI_FORMAT_D32_FLOAT）。
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 24 个顶点：每个面 4 个独立顶点，使每个面完整映射 0..1 UV 方块。
    // （depth_test 共享 8 个角点，因为它只需要依赖位置的颜色；纹理
    // 需要每个面角独立的 UV，否则侧面/顶面会拉伸同一个投影。）
    // 每个面从外部看按 BL、BR、TR、TL 排列，在右手系中为 CCW
    // （cross(BR-BL, TR-BL) 指向外法线）。UV 遵循左上角原点 / v 向下契约：
    // BL=(0,1)，BR=(1,1)，TR=(1,0)，TL=(0,0) —— 此处逐字使用，不翻转（见文件头）。
    // 从 D3D12 侧逐字复制（冻结契约）。
    static inline const common::VertexPT kCubeVertices[24] = {
        // +Z 面（外法线 +Z，屏幕右 = +X，屏幕上 = +Y）
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -Z 面（外法线 -Z，屏幕右 = -X，屏幕上 = +Y）
        {{ 1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +X 面（外法线 +X，屏幕右 = -Z，屏幕上 = +Y）
        {{ 1.0f, -1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {0.0f, 0.0f}},
        // -X 面（外法线 -X，屏幕右 = +Z，屏幕上 = +Y）
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{-1.0f, -1.0f,  1.0f}, {1.0f, 1.0f}},
        {{-1.0f,  1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // +Y 面（外法线 +Y，屏幕右 = +X，屏幕上 = -Z）
        {{-1.0f,  1.0f,  1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.0f, 1.0f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, -1.0f}, {0.0f, 0.0f}},
        // -Y 面（外法线 -Y，屏幕右 = +X，屏幕上 = +Z）
        {{-1.0f, -1.0f, -1.0f}, {0.0f, 1.0f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.0f, 1.0f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.0f, 0.0f}},
        {{-1.0f, -1.0f,  1.0f}, {0.0f, 0.0f}},
    };

    // 每个面两个三角形：(BL, BR, TR) 和 (BL, TR, TL)，与 depth_test 一样从外侧看为 CCW。
    // 从 D3D12 侧逐字复制（冻结契约）。
    static inline const uint16_t kCubeIndices[36] = {
         0,  1,  2,  0,  2,  3, // +Z
         4,  5,  6,  4,  6,  7, // -Z
         8,  9, 10,  8, 10, 11, // +X
        12, 13, 14, 12, 14, 15, // -X
        16, 17, 18, 16, 18, 19, // +Y
        20, 21, 22, 20, 22, 23, // -Y
    };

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

    VkImage m_textureImage = VK_NULL_HANDLE;
    VkDeviceMemory m_textureMemory = VK_NULL_HANDLE;
    VkImageView m_textureView = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;

    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
};

} // namespace demo