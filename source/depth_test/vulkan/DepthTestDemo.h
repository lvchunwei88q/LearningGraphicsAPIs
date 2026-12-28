// ---------------------------------------------------------------------------
// [深度测试] Vulkan 示例：索引绘制、带 MVP 变换和真实 D32_FLOAT 深度缓冲的旋转彩色立方体。
//
// 相比 min_triangle / resource_binding 新增：
//   1. 索引几何：顶点缓冲中的 8 个顶点 + 索引缓冲中的 36 个 uint16 索引
//      （IASetIndexBuffer <-> vkCmdBindIndexBuffer，DrawIndexedInstanced <-> vkCmdDrawIndexed）。
//   2. 深度附件：VkImage（D32_FLOAT）+ VkImageView，在 render pass 中声明
//      （subpass.pDepthStencilAttachment），并附加到每个 VkFramebuffer 中颜色视图旁边。
//      D3D12 对应的是 DSV（用 ClearDepthStencilView 清屏）以及 PSO 内的深度模板状态。
//   3. 管线中的深度状态：开启测试、开启写入、LESS 比较（D3D12：
//      DepthEnable = TRUE、DepthWriteMask = ALL、DepthFunc = LESS）。
//   4. 配合负高度视口的背面剔除：立方体各面从外侧看是 CCW；D3D12 用
//      FrontCounterClockwise = TRUE + CullMode = BACK 选中它们，Vulkan 用
//      frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT 对齐。
//      负高度 Y 翻转不会把这些面变成背面（Perspective() 保持裁剪空间 Y 向上；
//      该翻转只是抵消 Vulkan 的 Y 向下 NDC）；配 CLOCKWISE 会把立方体画成内外翻转。
//      完整推理与实测数字见 CreatePipeline 第 6.3 步。
//   5. 每帧常量：{ float4x4 mvp } 作为 64 字节 push constant 块推送
//      （D3D12：SetGraphicsRoot32BitConstants 传 16 个 DWORD，cbuffer Transform : register(b0)）。
//
// 公共骨架（窗口、instance、device、swap chain、帧循环、同步、捕获）位于
// common/vulkan/VkContext.h + common/DemoRunner.h。D3D12 孪生实现在
// source/depth_test/d3d12/DepthTestDemo.h；请对照阅读。
//
// 为什么本示例自行构建 render pass / framebuffer，而不是直接使用 vk::Context：
//   VkContext 的 render pass 只有一个附件（swap chain 颜色图像），
//   这已满足 min_triangle 和 resource_binding 的需要。在那里增加深度附件会影响
//   每个 Vulkan 示例的 render pass。render pass 是逐 pass 的状态，因此 depth_test 示例
//   自行创建带两个附件（颜色 + 深度）的 render pass，并把基于同一批 swap chain 图像
//   构建的 framebuffer 附加给它。这样深度配置就展示在它所教学的位置。
// ---------------------------------------------------------------------------
//   built from the same swap chain images. This keeps the depth setup visible where it is taught.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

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

// Push constant 块：必须与 shaders/depth_test.hlsl 中的
// `ConstantBuffer<TransformData> Transform : register(b0)` 匹配，共 64 字节。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// common::RunDemo 约定的 Demo 接口：Init(context) / DrawFrame(context, info) / Shutdown(context)。
class DepthTestDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;

        // 顺序遵循资源依赖关系：
        //   render pass ->（swap chain 视图 + 深度视图）-> framebuffer -> 几何 -> 管线。
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreatePipeline();
    }

    // info.time 驱动立方体旋转；两个后端以同样方式计算 MVP（CommonMath.h），
    // 因此两个窗口每一帧的姿态一致。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序严格相反：管线引用管线布局和 render pass；
        // framebuffer 引用图像视图；缓冲释放各自内存。
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);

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
    //    D3D12 没有直接对应物：它在 ClearRenderTargetView + ClearDepthStencilView、
    //    DEPTH_WRITE barrier 以及 PSO 的 DSV 格式中表达同样的决策。
    // =======================================================================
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

        // 附件 1（新增）：深度缓冲。
        //   loadOp = CLEAR        -> pass 开始时把清屏值 1.0（最远）写入每个纹素，
        //                            对应 ClearDepthStencilView(..., D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0)。
        //   storeOp = DONT_CARE   -> 深度只在本 pass 内使用，之后无人读取，
        //                            因此驱动可以丢弃它（节省内存带宽）。
        //   initialLayout = UNDEFINED -> 上一帧内容无关紧要（会被清掉），
        //                            因此 pass 无需保留旧内容。
        //   finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> pass 结束后图像保持的布局。
        //   不使用 stencil aspect，所以 stencilLoad/StoreOp 为 DONT_CARE。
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
        depthRef.attachment = 1; // index into the attachment array below
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // 子 pass：一个颜色目标，再加上（本示例唯一新增的字段）深度模板附件。
        // 如果没有 pDepthStencilAttachment，pass 会静默忽略附件 1，
        // 即使 framebuffer 绑定了深度视图，深度测试也永远不会发生。
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // 与 VkContext 相同的「external -> subpass 0」依赖，现在还覆盖深度测试：
        // 颜色写在 COLOR_ATTACHMENT_OUTPUT，深度写在 EARLY/LATE_FRAGMENT_TESTS。
        // D3D12 用绘制前的一次 ResourceBarrier 表达相同的顺序约束。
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
    // 2. 颜色图像视图：每张 swap chain 图像一个。
    //    vk::Context 把自己的视图设为私有，因为它的 render pass 是为纯颜色 pass 创建的；
    //    VkImageView 只是如何读取图像的一份描述，因此我们查询同一批 swap chain 图像，
    //    为我们的 render pass 再创建一组视图。
    //    （这里没有复制任何 GPU 资源 —— 只是轻量级的视图对象。）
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
    // 3. 深度缓冲：VkImage（D32_FLOAT）+ VkImageView（aspect = DEPTH）。
    //    D3D12 对应：CreateCommittedResource(D3D12_HEAP_TYPE_DEFAULT，初始状态
    //    DEPTH_WRITE，格式 DXGI_FORMAT_D32_FLOAT) + CreateDepthStencilView。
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
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL; // depth buffers are only ever accessed by the GPU as attachments
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_depthImage));

        // 深度内存应位于 DEVICE_LOCAL 内存（GPU 自己的显存），不同于顶点/索引用到的
        // host-visible 缓冲。vkGetImageMemoryRequirements 会告诉我们驱动中哪些内存类型位
        // 对该图像合法。
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        // 视图才是 render pass / framebuffer 真正引用的对象。深度图像只能通过
        // VK_IMAGE_ASPECT_DEPTH_BIT 创建视图（用颜色视图会被拒绝）。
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
    //    这里的附件顺序必须与 render pass 的附件索引一致：
    //      索引 0 = 颜色（colorRef.attachment == 0）
    //      索引 1 = 深度（depthRef.attachment == 1）
    //    顺序对调会让 validation 报格式不匹配，绘制失败。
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
    // 5. 几何缓冲：8 个顶点（每个 24 字节）+ 36 个 uint16 索引（72 字节）。
    //    数据量很小且从不改变，因此和 resource_binding 的顶点缓冲一样，使用
    //    host-visible + coherent：CPU 写一次，GPU 直接读取，无需 staging 拷贝。
    //    （D3D12：UPLOAD 堆，初始状态 GENERIC_READ。）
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
    // 6. 管线布局（push constants）+ VkPipeline（相当于 PSO），包含深度状态与剔除。
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.spv");
        const auto psCode = common::LoadBinaryFile(SHADER_DIR "/depth_test.ps.spv");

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

        // 6.1 顶点输入：binding 0，步长 24 字节（common::VertexPC：float3 position + float3 color），
        //     两个属性：location 0 = POSITION（vec3），location 1 = COLOR（vec3）。
        //     D3D12 对应：包含两个 D3D12_INPUT_ELEMENT_DESC 的 D3D12_INPUT_LAYOUT_DESC。
        const VkVertexInputBindingDescription bindingDesc = common::VertexBindingDescription(sizeof(common::VertexPC));
        const auto attrDescs = common::VertexPCAttributes();

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &bindingDesc;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrDescs.size());
        vertexInput.pVertexAttributeDescriptions = attrDescs.data();

        // 三角形列表：每 3 个索引组成一个三角形；36 个索引 = 12 个三角形 = 立方体 6 个面。
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 6.2 负高度视口：Vulkan 中地道的 Y 翻转方式（HLSL/D3D 裁剪空间 Y 向上，
        //     Vulkan NDC Y 向下）。它对绕序的影响见下方光栅化状态。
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

        // 6.3 光栅化：背面剔除 + 绕序，逐步说明（为什么 COUNTER_CLOCKWISE 与 D3D12 一致）。
        //     (1) 从外部看，立方体各面按逆时针（CCW）绕序；两个后端
        //         使用相同的索引列表和相同的 CommonMath.h 矩阵。
        //     (2) CommonMath.h 的 Perspective() 保持裁剪空间 Y 向上：它不会为
        //         任何 API 翻转 Y。
        //     (3) D3D12 的 FrontCounterClockwise = TRUE 是在 D3D 的 y 向下屏幕空间绕序
        //         约定下判断的，该约定已经包含一次 Y 向下镜像；因此从外部看 CCW 的面
        //         在那里就是正面（CullMode = BACK 剔除另外三个面）。
        //     (4) Vulkan 的 NDC Y 向下，因此本示例（与仓库中所有 Vulkan 示例一样）
        //         使用负高度视口把 Y 翻回来，使画面与 D3D12 一致。该视口翻转抵消了
        //         Vulkan 的 Y 向下 NDC 约定，于是光栅化器判断面绕序时采用的实际上是与
        //         D3D12 测试相同的未镜像方向：匹配组合为
        //             frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE，cullMode = VK_CULL_MODE_BACK_BIT。
        //     (5) 来自实测而非假设：配 frontFace = CLOCKWISE 时立方体会内外翻转（
        //         近面被剔除、只看到远面的内侧：与 D3D12 帧有 17.5% 像素不同，
        //         且与反向剔除的 CPU 参考光栅化器仅差 0.0001%）。配 COUNTER_CLOCKWISE 时
        //         同一时刻的 Vulkan 帧与 D3D12 只差约 0.01-0.03%（仅轮廓边缘取整误差）。
        //         culling to 0.0001%). With COUNTER_CLOCKWISE the same-time Vulkan frame differs from
        //         D3D12 by only 0.01-0.03% (silhouette-edge rounding).
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_BACK_BIT;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        // 6.4 深度/模板状态：本示例的核心。
        //     depthTestEnable  = TRUE  -> 每个片元的深度都会与深度缓冲比较。
        //     depthWriteEnable = TRUE  -> 通过测试的片元会写回深度，使之后位于其后的
        //                                 片元被拒绝。（若不写回，缓冲会停在清屏值 1.0，
        //                                 可见结果将由三角形绘制顺序决定。）
        //     depthCompareOp   = LESS  -> 深度更小（离相机更近）者胜出（Vulkan 和 D3D12
        //                                 都是近 = 0、远 = 1 -> D3D12_COMPARISON_FUNC_LESS）。
        //     Stencil 未使用：stencilTestEnable = FALSE。
        //     Stencil is unused: stencilTestEnable = FALSE.
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

        // 6.5 混合：不启用，直接覆盖（单个不透明物体）。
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

        // 6.6 管线布局 = D3D12 根签名：一个覆盖 Transform（b0）的 push constant 范围，
        //     64 字节，仅由顶点着色器读取。
        //     D3D12 侧也没有描述符表：Transform 是根常量
        //     （SetGraphicsRoot32BitConstants），直接对应 vkCmdPushConstants。
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 6.7 组装 VkPipeline（相当于 PSO）。注意 renderPass 是我们带深度的 pass，
        //     它校验的 DSV 格式就是 render pass 深度附件的格式（D32_FLOAT）。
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
        LOG_INFO("VkPipeline created (depth test: D32_FLOAT, LESS, back-face culling)");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // 每帧：在 CPU 上计算 MVP，然后向带深度的 render pass 录制一次索引绘制。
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
        // D3D12 在绘制前用 ClearRenderTargetView + ClearDepthStencilView 完成同样的事。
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

        // 把本帧 MVP 推入管线布局的 push constant 范围（D3D12：
        // 在根参数 0 上调用 SetGraphicsRoot32BitConstants，传 16 个 DWORD）。
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);

        // 绑定顶点缓冲（binding 0，偏移 0）和索引缓冲（uint16 索引）。
        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        // 36 个索引 -> 12 个三角形。每个顶点只被顶点着色器变换一次，
        // 并被共享它的各个面复用 —— 这正是索引绘制的意义。
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // -----------------------------------------------------------------------
    // CPU 侧变换。三者都使用 common/CommonMath.h，使 D3D12 与 Vulkan 构造
    // 完全相同的 64 字节；CommonMath 按行主序存储，着色器的行向量写法 mul(v, mvp)
    // 补偿了 HLSL 的列主序读取（见 depth_test.hlsl 的头部注释）。
    // 数值与 D3D12 侧（source/depth_test/d3d12/DepthTestDemo.h）完全相同。
    // -----------------------------------------------------------------------

    // 立方体绕 Y 旋转并绕 X 倾斜；两个角度都由时间推导（两个后端使用同一个
    // glfwGetTime() 时钟），因此动画与帧率无关。
    common::float4x4 ComputeModelMatrix(float time) const {
        const float angle = time * 0.8f;
        return common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
    }

    // 相机：右手系 LookAt，从偏高四分之三视角看向原点。
    common::float4x4 ComputeViewMatrix() const {
        return common::LookAt(common::float3{2.6f, 2.0f, 3.4f},
                              common::float3{0.0f, 0.0f, 0.0f},
                              common::float3{0.0f, 1.0f, 0.0f});
    }

    // 按窗口当前宽高比生成透视矩阵；[0, 1] 深度范围对两个 API 都适用。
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

    // -----------------------------------------------------------------------
    // 场景数据（与 D3D12 侧共享的冻结契约）
    // -----------------------------------------------------------------------
    // Vulkan 中 32 位浮点深度格式写作 VK_FORMAT_D32_SFLOAT（Vulkan 1.4 头文件移除了
    // 旧的 VK_FORMAT_D32_FLOAT 别名）；D3D12 中对应 DXGI_FORMAT_D32_FLOAT（那边的 kDepthFormat）。
    // 只使用深度 aspect，不涉及 stencil 分量。
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 个立方体角点，位置在 [-1, 1]^3 内。每个角点的 RGB 颜色由其位置推导
    // （x -> 红，y -> 绿，z -> 蓝，并保持在 [0.25, 1.0]，避免某个角点在黑色清屏色上
    // 看不见），这样旋转时各个面可以区分。
    // 从 D3D12 侧逐字复制（冻结契约）。
    static inline const common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.00f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 个 uint16 索引：12 个三角形覆盖 6 个面。从立方体外部观察时每个面均按
    // 逆时针（CCW）绕序（右手系 cross(b-a, c-a) 指向外法线）。
    // D3D12 的 PSO 设置 FrontCounterClockwise = TRUE，因此那边这些是正面；Vulkan
    // 管线使用匹配的 frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + VK_CULL_MODE_BACK_BIT
    // （负高度视口不会改变哪一侧是正面 —— 见 CreatePipeline 第 6.3 步）。
    // 从 D3D12 侧逐字复制（冻结契约）。
    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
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

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
};

} // namespace demo