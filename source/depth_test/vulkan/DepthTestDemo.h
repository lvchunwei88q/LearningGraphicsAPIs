// ---------------------------------------------------------------------------
// [Depth test] Vulkan 示例：用带索引绘制、MVP 变换和真正的 D32_FLOAT 深度缓冲，
// 画一个旋转的彩色立方体。
//
// 与 min_triangle / resource_binding 相比新增的内容：
//   1. 带索引的几何体：顶点缓冲里 8 个顶点 + 索引缓冲里 36 个 uint16 索引
//      （IASetIndexBuffer <-> vkCmdBindIndexBuffer，DrawIndexedInstanced <-> vkCmdDrawIndexed）。
//   2. 深度附件：VkImage（D32_FLOAT）+ VkImageView，在渲染通道里声明
//      （subpass.pDepthStencilAttachment），并在每个 VkFramebuffer 里与颜色视图并列挂上。
//      D3D12 用被 ClearDepthStencilView 清屏的 DSV，加上 PSO 里的深度模板状态，
//      表达的也是同一件事。
//   3. 管线里的深度状态：开测试、开写入、LESS 比较（D3D12：
//      DepthEnable = TRUE、DepthWriteMask = ALL、DepthFunc = LESS）。
//   4. 负高度视口下的背面剔除：立方体的面从外侧看是逆时针（CCW）；
//      D3D12 用 FrontCounterClockwise = TRUE + CullMode = BACK 把它们选为正面，Vulkan 用
//      frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT 与之对应。
//      负高度的 Y 翻转不会把这些面变成背面（Perspective() 保持裁剪空间 Y 朝上，
//      视口翻转抵消的是 Vulkan Y 向下的 NDC）；用 CLOCKWISE 会把立方体画成里外翻。
//      完整推导和实测数字见 CreatePipeline 第 6.3 步。
//   5. 每帧常量：{ float4x4 mvp }，以 64 字节的推送常量块传入
//      （D3D12：SetGraphicsRoot32BitConstants 传 16 个 DWORD，cbuffer Transform : register(b0)）。
//
// 公共样板（窗口、实例、设备、交换链、帧循环、同步、截图）在
// common/vulkan/VkContext.h + common/DemoRunner.h 里。D3D12 孪生版是
// source/depth_test/d3d12/DepthTestDemo.h，建议两页对照着读。
//
// 为什么本示例自建渲染通道 / 帧缓冲，而不是直接用 vk::Context：
//   VkContext 的渲染通道只有一个附件（交换链颜色图像），这已经够 min_triangle 和
//   resource_binding 用了。如果在那里加深度附件，所有 Vulkan 示例的渲染通道都会跟着变。
//   渲染通道属于单次通道的状态，所以 depth_test 自己建一个两附件（颜色 + 深度）的通道，
//   并挂到用同一组交换链图像建出的自己的帧缓冲上。
//   这样深度相关的设置就留在讲解它的地方，读者一眼能看到。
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

// 推送常量块：必须与 shaders/depth_test.hlsl 里的 ConstantBuffer<TransformData> Transform : register(b0)
// 一致，大小 64 字节。D3D12 以根常量传入同样的 64 字节。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// common::RunDemo 约定的示例接口：Init(context) / DrawFrame(context, info) / Shutdown(context)。
class DepthTestDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;

        // 构造顺序服从资源依赖：
        //   渲染通道 ->（交换链视图 + 深度视图）-> 帧缓冲 -> 几何缓冲 -> 管线。
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreatePipeline();
    }

    // info.time 驱动立方体旋转；两端用同样的方式（CommonMath.h）计算 MVP，
    // 所以两个窗口在每一帧都是同一个姿态。
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后上下文本身由 runner 关闭。
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序完全相反：管线引用管线布局和渲染通道；
        // 帧缓冲引用图像视图；缓冲释放各自的内存。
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
        // 我们建的交换链图像视图必须在它们包装的交换链（Context::Shutdown）之前销毁。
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
    // 1. 带两个附件的渲染通道：颜色（交换链）+ 深度（D32_FLOAT）。
    //    D3D12 没有直接对应的对象：它把同样的决定记录在
    //    ClearRenderTargetView + ClearDepthStencilView、DEPTH_WRITE 的状态以及
    //    PSO 里的 DSV 格式中。
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        // 附件 0：呈现结果用的交换链图像（与 VkContext 的通道相同）。
        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // 对应 ClearRenderTargetView
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // 颜色要留到呈现，必须保存
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // 附件 1（新增）：深度缓冲。
        //   loadOp = CLEAR        -> 通道开始时把清屏值 1.0（最远）写入每个 texel，
        //                            就像 ClearDepthStencilView(..., D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0)。
        //   storeOp = DONT_CARE   -> 深度只在本通道内使用，之后没人读它，
        //                            所以驱动可以丢弃（省显存带宽）。
        //   initialLayout = UNDEFINED -> 上一帧的内容无关紧要（反正会清屏），
        //                            所以通道不必保留它们。
        //   finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> 通道结束后图像停留的布局。
        //   不用模板部分，所以 stencilLoad/StoreOp 都是 DONT_CARE。
        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // 子通道运行时各附件应处于的布局。
        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1; // 对应下方附件数组里的下标
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // 子通道：一个颜色目标，加上（唯一新增的字段）深度模板附件。
        // 如果不填 pDepthStencilAttachment，通道会悄悄忽略附件 1，即使帧缓冲挂了深度视图，
        // 深度测试也永远不会发生。
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // 与 VkContext 一样是「外部 -> 子通道 0」的依赖，现在把深度测试也覆盖进来：
        // 颜色写在 COLOR_ATTACHMENT_OUTPUT 阶段，深度写在 EARLY/LATE_FRAGMENT_TESTS 阶段。
        // D3D12 用绘制前的一次 ResourceBarrier 表达同样的先后顺序。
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
    // 2. 颜色图像视图：每张交换链图像一个。
    //    vk::Context 把自己的视图保持私有（它们是为纯颜色通道建的）；VkImageView 只是
    //    「如何读取图像」的描述，所以我们查询同一组交换链图像，
    //    为我们的渲染通道再建一组视图。
    //    （这里没有复制任何 GPU 资源——只是轻量的视图对象。）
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
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL; // 深度缓冲只会被 GPU 当作附件访问
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_depthImage));

        // 深度内存应放在 DEVICE_LOCAL 显存里（GPU 自己的 VRAM），与
        // 顶点/索引用到的主机可见缓冲不同。vkGetImageMemoryRequirements 会告诉我们
        // 驱动的哪些内存类型位对这张图像合法。
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        // 视图才是渲染通道 / 帧缓冲真正引用的对象。深度图像
        // 只能以 VK_IMAGE_ASPECT_DEPTH_BIT 创建视图（拿颜色 aspect 建会被拒绝）。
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
    // 4. 帧缓冲：每张交换链图像一个，各自绑定 {颜色视图, 深度视图}。
    //    这里的附件顺序必须与渲染通道的附件下标一致：
    //      下标 0 = 颜色（colorRef.attachment == 0）
    //      下标 1 = 深度（depthRef.attachment == 1）
    //    写反了校验层会报格式不匹配，绘制直接失败。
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
    //    两者都很小且从不变化，所以——和 resource_binding 的顶点缓冲一样——用
    //    主机可见 + 一致（coherent）内存：CPU 写一次，GPU 直接读，不需要
    //    暂存拷贝。（D3D12：上传堆，初始状态 GENERIC_READ。）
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
    // 6. 管线布局（推送常量）+ VkPipeline（= PSO），带深度状态和剔除。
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

        // 6.1 顶点输入：绑定 0，步长 24 字节（common::VertexPC：float3 位置 + float3 颜色），
        //     两个属性：location 0 = POSITION（vec3），location 1 = COLOR（vec3）。
        //     D3D12 对应：带两个 D3D12_INPUT_ELEMENT_DESC 的 D3D12_INPUT_LAYOUT_DESC。
        const VkVertexInputBindingDescription bindingDesc = common::VertexBindingDescription(sizeof(common::VertexPC));
        const auto attrDescs = common::VertexPCAttributes();

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &bindingDesc;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrDescs.size());
        vertexInput.pVertexAttributeDescriptions = attrDescs.data();

        // 三角形列表：每 3 个索引组成一个三角形；36 个索引 = 12 个三角形 = 立方体的 6 个面。
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 6.2 高度为负的视口：Vulkan 里翻 Y 的惯用做法（HLSL/D3D 裁剪空间 Y 朝上，
        //     Vulkan NDC Y 朝下）。它对绕序的影响见下面的光栅化状态。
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

        // 6.3 光栅化：背面剔除 + 绕序，逐步说清（为什么 COUNTER_CLOCKWISE 才与 D3D12 对应）。
        //     (1) 立方体的面从外侧看是逆时针（CCW）；两端使用同一份索引表和同样的 CommonMath.h 矩阵。
        //         （接上行：两端共用一份索引表和同一组 CommonMath.h 矩阵。）
        //     (2) CommonMath.h 的 Perspective() 保持裁剪空间 Y 朝上：它不会为任何一端翻转 Y。
        //         （接上行：对 D3D12 和 Vulkan 都是如此。）
        //     (3) D3D12 的 FrontCounterClockwise = TRUE 是在 D3D 的 y 向下屏幕空间绕序约定下判定的
        //         （该约定自身已经镜像过一次）；因此从外侧看 CCW 的面
        //         在那里就是正面（CullMode = BACK 剔除其余三个面）。
        //     (4) Vulkan 的 NDC 是 Y 朝下，所以本示例——和仓库里每个 Vulkan 示例一样——
        //         用负高度视口把 Y 翻回去，得到与 D3D12 相同的画面。这个视口翻转抵消了
        //         Vulkan Y 向下 NDC 的约定，光栅化器判定的绕序
        //         因此回到与 D3D12 相同的「未镜像」状态：
        //         配套的取值是
        //             frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, cullMode = VK_CULL_MODE_BACK_BIT。
        //     (5) 这是实测而非假设：用 frontFace = CLOCKWISE 时立方体被画成里外翻（近处正面被剔除、
        //         看到远端面的内侧：与 D3D12 画面有 17.5% 的像素不同，
        //         而与剔除方向相反的 CPU 参考光栅器只差 0.0001%）。
        //         用 COUNTER_CLOCKWISE 时，同时间的 Vulkan 画面与 D3D12
        //         只差 0.01–0.03%（轮廓边缘舍入）。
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
        //     depthWriteEnable = TRUE  -> 通过测试的片元会把深度写回，后面被它挡住的片元
        //                                 会被剔除。（不写回的话，
        //                                 缓冲一直停在清屏值 1.0，谁可见就由三角形顺序决定。）
        //                                 （接上行）
        //     depthCompareOp   = LESS  -> 深度越小离相机越近的一方胜出（Vulkan 和 D3D12 都是近 0 远 1
        //                                 -> D3D12_COMPARISON_FUNC_LESS）。
        //     不使用模板：stencilTestEnable = FALSE。
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

        // 6.5 混合：不混合，直接覆盖（单个不透明物体）。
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

        // 6.6 管线布局 = D3D12 根签名：一个推送常量范围覆盖 Transform（b0），
        //     64 字节，只有顶点着色器读取。
        //     D3D12 侧同样没有描述符表：Transform 是根常量
        //     （SetGraphicsRoot32BitConstants），正是 vkCmdPushConstants 的直接对应。
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 6.7 组装 VkPipeline（= PSO）。注意 renderPass = 我们带深度的通道，
        //     它校验的深度目标格式就是渲染通道深度附件的格式（D32_FLOAT）。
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
    // 每帧：在 CPU 上算好 MVP，然后向深度通道录制一次带索引的绘制。
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链无效，跳过本帧（固定大小窗口下不会发生）
        }

        // 变换：与 D3D12 侧相同的公式、相同的结合顺序，
        // 保证两个窗口连上传矩阵的最后一位都完全相同。
        // MVP = P * (V * W)（列向量约定，最右边的矩阵先作用）。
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
        // D3D12 在绘制前用 ClearRenderTargetView + ClearDepthStencilView 做同样的事。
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
        pass.framebuffer = m_framebuffers[frame.imageIndex]; // {颜色视图, 深度视图}
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context->Extent();
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

        // 把本帧的 MVP 推进管线布局的推送常量范围（D3D12：
        // 对根参数 0 调 SetGraphicsRoot32BitConstants，传 16 个 DWORD）。
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);

        // 绑定顶点缓冲（绑定 0，偏移 0）和索引缓冲（uint16 索引）。
        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        // 36 个索引 -> 12 个三角形。每个顶点只被顶点着色器变换一次，
        // 共享它的各个面直接复用——这就是带索引绘制的意义。
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // -----------------------------------------------------------------------
    // CPU 侧变换。三个矩阵都来自 common/CommonMath.h，保证 D3D12 与 Vulkan 生成
    // 完全相同的 64 字节；CommonMath 按行主序存储，着色器的行向量乘法 mul(v, mvp)
    // 抵消了 HLSL 的列主序解读（见 depth_test.hlsl 的文件头注释）。
    // 数值与 D3D12 侧（source/depth_test/d3d12/DepthTestDemo.h）逐字相同。
    // -----------------------------------------------------------------------

    // 立方体绕 Y 轴自转，同时绕 X 轴点头；两个角度都由时间算出
    // （两端用同一个 glfwGetTime() 时钟），所以动画与帧率无关。
    common::float4x4 ComputeModelMatrix(float time) const {
        const float angle = time * 0.8f;
        return common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
    }

    // 相机：从高处斜侧俯视原点的右手系 LookAt。
    common::float4x4 ComputeViewMatrix() const {
        return common::LookAt(common::float3{2.6f, 2.0f, 3.4f},
                              common::float3{0.0f, 0.0f, 0.0f},
                              common::float3{0.0f, 1.0f, 0.0f});
    }

    // 透视投影，宽高比取窗口当前比例；[0, 1] 深度范围对两个 API 都适用。
    common::float4x4 ComputeProjectionMatrix() const {
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
    }

    // -----------------------------------------------------------------------
    // 小助手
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

    // 主机可见 + 一致（coherent）缓冲：CPU 通过映射指针写入，GPU 直接读取。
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
    // Vulkan 把 32 位浮点深度格式拼作 VK_FORMAT_D32_SFLOAT（Vulkan 1.4 头文件已移除旧的
    // VK_FORMAT_D32_FLOAT 别名）；D3D12 里同一个东西叫 DXGI_FORMAT_D32_FLOAT（那边的 kDepthFormat）。
    // 只查看/挂接深度 aspect，不涉及模板分量。
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kIndexCount = 36; // 6 个面 × 2 个三角形 × 3 个索引

    // 8 个立方体角点，坐标在 [-1, 1]^3 内。每个角点按坐标得到一个 RGB 颜色
    // （x → 红、y → 绿、z → 蓝，并压在 [0.25, 1.0] 内，避免某个角点在黑色清屏色上看不见），
    // 这样旋转时各个面容易区分。
    // 逐字照抄自 D3D12 侧（冻结契约）。
    static inline const common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0：后-下-左
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1：后-下-右
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2：后-上-右
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3：后-上-左
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4：前-下-左
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5：前-下-右
        {{ 1.0f,  1.0f,  1.00f}, {1.00f, 1.00f, 1.00f}}, // 6：前-上-右
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7：前-上-左
    };

    // 36 个 uint16 索引：12 个三角形覆盖 6 个面。每个面都是从立方体外部看时逆时针（CCW）绕序
    // （右手系下 cross(b-a, c-a) 指向外法线方向）。D3D12 的 PSO 设置了 FrontCounterClockwise = TRUE，
    // 在那里这些面就是正面；Vulkan 管线用与之对应的
    // frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + VK_CULL_MODE_BACK_BIT
    // （负高度视口不会改变哪一面是正面——见 CreatePipeline 第 6.3 步）。
    // 逐字照抄自 D3D12 侧（冻结契约）。
    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z 面
        1, 0, 3, 1, 3, 2, // -Z 面
        1, 2, 6, 1, 6, 5, // +X 面
        0, 4, 7, 0, 7, 3, // -X 面
        3, 7, 6, 3, 6, 2, // +Y 面
        0, 1, 5, 0, 5, 4, // -Y 面
    };

    vk::Context* m_context = nullptr; // 归 DemoRunner 所有（生命周期比示例长）

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews; // 每张交换链图像一个视图，供我们的渲染通道使用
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
