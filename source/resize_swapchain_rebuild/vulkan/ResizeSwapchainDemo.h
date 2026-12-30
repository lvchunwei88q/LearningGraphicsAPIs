// ---------------------------------------------------------------------------
// [缩放 + 交换链重建] Vulkan 示例 —— 逐帧录制、Resize 路径、--resize-test
//
// 场景：depth_test 的旋转立方体（原样复用共享的 shaders/depth_test.hlsl，没有拷贝；
// CMake 用 `REUSE_SHADER_SET depth_test` 链接这个目标，所以 SHADER_DIR 里已经有
// depth_test.vs.spv / depth_test.ps.spv，不需要编译新的着色器集）。
// D3D12 孪生版本是 source/resize_swapchain_rebuild/d3d12/ResizeSwapchainDemo.h；并排对照着读。
//
// ===========================================================================
// 1. Vulkan 的 Resize(width, height) 路径做了什么（手动拖动和 --resize-test 共用一条路径）
// ===========================================================================
//   手动拖动窗口：
//     common/Window.cpp 里共用的 Win32 子类只在拖边框期间记录挂起的尺寸（WM_ENTERSIZEMOVE /
//     WM_SIZE），并在 WM_EXITSIZEMOVE 时一次性提交（最大化/还原则是立即提交）；SAFE_MINIMIZED（0x0）
//     直接丢弃。DemoRunner 把已提交的请求分发给 demo.Resize(context, width, height)。
//     所以拖动过程中绝不会每像素重建一次。
//   自动化脚本（--resize-test）：
//     直接调用同一个 Resize(context, width, height) 方法。
//
//   Resize 按顺序做的事：
//     1. width <= 0 || height <= 0（最小化）：记日志、记住挂起的尺寸、返回——不释放任何东西；
//        最后一个有效的交换链、深度目标和帧缓冲保持存活。
//     2. 和 context.Extent() 相同：返回——同尺寸请求不重建任何东西。
//     3. context.WaitIdle()（vkDeviceWaitIdle）：任何命令缓冲或呈现操作都不能再引用我们即将销毁的
//        旧交换链图像 / 图像视图 / 帧缓冲，也不能引用 Context::Resize 要退役的旧 VkSwapchainKHR。
//     4. 在 Context::Resize 替换交换链之前，先销毁 demo 自己持有、依赖尺寸的对象：
//        我们的帧缓冲、我们自己的交换链颜色视图，以及 D32_SFLOAT 深度图像/视图/内存。
//        由交换链图像创建的 VkImageView 不能比拥有那张图像的 VkSwapchainKHR 活得更久。
//     5. context.Resize(width, height)：共用的 context 路径（和 D3D12 的
//        Context::Resize/ResizeBuffers 一样）——重新查询 surface 能力，用 oldSwapchain 交接创建
//        新交换链，销毁旧交换链，重建它自己的图像视图、帧缓冲、逐图像「渲染完成」信号量和
//        images-in-flight 表，并丢弃旧的捕获暂存资源。
//     6. 按新交换链和新 extent 重建 demo 自己持有的对象：用
//        vkGetSwapchainImagesKHR(context.SwapChain()) 取一套新的颜色视图，在 context.Extent() 上
//        建新的 D32_SFLOAT 深度图像/视图，每个新图像一个帧缓冲。
//     7. 之后的帧从 context.Extent() 设置动态的视口/裁剪矩形，并从同一个 extent 算投影宽高比——
//        不会残留 1280x720 的旧视口。
//
//   不重建的东西（与尺寸无关，跨缩放保留）：
//     * 我们的 VkRenderPass（两个附件：交换链颜色格式 + D32_SFLOAT；只编码格式、采样数、
//       加载/存储操作和布局——不含像素尺寸），以及管线。
//     * VkPipeline / VkPipelineLayout（着色器、顶点布局、光栅/深度/混合状态；视口和裁剪是
//       动态状态，mvp 是 push constant）。
//     * 立方体的顶点/索引 VkBuffer、管线布局、无描述符的 push constant 布局。
//     * Context 持有的命令池/命令缓冲、imageAvailable 信号量和在途 fence。
//
//   为什么只缩放视口是错的：
//     交换链图像仍然是旧的像素尺寸，Present 会把旧图像缩放到新窗口（模糊/拉伸），深度附件的
//     extent 也不再和颜色附件匹配（帧缓冲/渲染区域校验报错），而且非 16:9 尺寸下立方体会被拉伸，
//     除非投影宽高比跟着新 extent 走。
//
//   VK_ERROR_OUT_OF_DATE_KHR / VK_SUBOPTIMAL_KHR 对比 DXGI：
//     D3D12 没有过期的获取；Present 可能返回 DXGI_ERROR_DEVICE_REMOVED/RESET，ResizeBuffers
//     在还有引用时会以 DXGI_ERROR_INVALID_CALL 失败。在 Vulkan 里，vkAcquireNextImageKHR 返回
//     VK_ERROR_OUT_OF_DATE_KHR 会让 Context::BeginFrame 返回 cmd == VK_NULL_HANDLE 的 Frame，
//     调用方跳过那一帧；vkQueuePresentKHR 返回 VK_SUCCESS / VK_SUBOPTIMAL_KHR /
//     VK_ERROR_OUT_OF_DATE_KHR 都被接受（不算错误）。这个 demo 不会依据这些返回码懒惰重建：
//     共用的 Window 钩子会送来已提交的缩放，上面显式的 Resize() 路径重建一次。生产级引擎还会在
//     SUBOPTIMAL/OUT_OF_DATE 时置一个「请求重建」标志，这样即使没有 WM_SIZE（比如换 DPI/换显示器）
//     下一帧也会重建。
//
// ===========================================================================
// 2. --resize-test（自动化验证，不需要人拖窗口）
// ===========================================================================
//   脚本：初始 1280x720 -> 10 帧 -> resize(960,540) -> 10 帧 ->
//         resize(1600,900) -> 10 帧 -> resize(1280,720) -> 10 帧 -> 退出码 0。
//   在每个尺寸的第 10 帧，demo 通过共用的 VkContext 捕获路径请求一次单帧捕获
//   （在 present 之前用 vkCmdCopyImageToBuffer 拷贝刚渲染完的交换链图像），取消请求，检查捕获到的
//   图像确实是新尺寸且不是空白（和 DemoRunner 的 --self-test 用同样的 dr+dg+db > 24 判据），
//   并写出 resize_<W>x<H>.ppm。任何阶段失败都会让 ExitOk() 变成 false -> 退出码 1。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "Vertex.h"

namespace demo {

// Push constant 块：必须对应 shaders/depth_test.hlsl 里的
// `ConstantBuffer<TransformData> Transform : register(b0)`，64 字节。D3D12 把同样的 64 字节
// 作为根常量传入。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

class ResizeSwapchainDemo {
public:
    // 告诉 DemoRunner 创建可缩放的 GLFW 窗口（只有这个 demo 启用）。
    static constexpr bool kResizableWindow = true;

    static constexpr int kResizeTestStageCount = 4;
    static constexpr int kResizeTestFramesPerStage = 10;
    // 脚本尺寸：初始 1280x720，960x540，1600x900，再回到 1280x720。
    static constexpr int kResizeTestSizes[kResizeTestStageCount][2] = {
        {1280, 720}, {960, 540}, {1600, 900}, {1280, 720},
    };

    // 和 common::RunDemo 期望的契约相同：Init(context) / DrawFrame(context, info) / Shutdown(context)。
    void Init(vk::Context& context) {
        m_context = &context;

        // 所有与尺寸无关的东西都在这里只创建一次。
        CreateRenderPass();
        CreateGeometryBuffers();
        CreatePipeline();
        // 启动时交换链的依赖尺寸的目标（context.Init 已经建好了交换链）。
        CreateSwapChainTargets(context);

        const VkExtent2D extent = context.Extent();
        LOG_INFO("[resize] initial swap chain %ux%u, viewport %ux%u, depth target %ux%u",
                 extent.width, extent.height, extent.width, extent.height, extent.width,
                 extent.height);
    }

    // 可选的 DemoRunner 钩子：接收解析好的命令行选项。
    void ConfigureResizeTest(bool enabled, const std::string& outDir,
                             const std::string& screenshotPath) {
        m_resizeTestEnabled = enabled;
        m_resizeOutDir = outDir;
        m_screenshotPath = screenshotPath;
        if (m_resizeTestEnabled) {
            m_stage = 0;
            m_frameInStage = 0;
            m_resizeTestDone = false;
            m_resizeTestFailed = false;
            LOG_INFO("[resize-test] script: %dx%d x%d frames -> resize %dx%d -> x%d -> resize %dx%d -> x%d -> resize %dx%d -> x%d -> exit",
                     kResizeTestSizes[0][0], kResizeTestSizes[0][1], kResizeTestFramesPerStage,
                     kResizeTestSizes[1][0], kResizeTestSizes[1][1], kResizeTestFramesPerStage,
                     kResizeTestSizes[2][0], kResizeTestSizes[2][1], kResizeTestFramesPerStage,
                     kResizeTestSizes[3][0], kResizeTestSizes[3][1], kResizeTestFramesPerStage);
        }
    }

    // 唯一的 Resize 入口：DemoRunner 为已提交的 WM_SIZE/WM_EXITSIZEMOVE 请求调用它，
    // --resize-test 脚本也用它来切换内部尺寸。
    void Resize(vk::Context& context, int width, int height) {
        if (width <= 0 || height <= 0) {
            // 最小化 / 零客户区：绝不要碰交换链、图像视图或深度目标。记住挂起的尺寸，
            // 等下一个有效的缩放。
            m_pendingWidth = width;
            m_pendingHeight = height;
            const VkExtent2D extent = context.Extent();
            LOG_INFO("[resize] request %dx%d (minimized/zero size): deferred, keeping swap chain %ux%u and depth %ux%u",
                     width, height, extent.width, extent.height, extent.width, extent.height);
            return;
        }
        m_pendingWidth = 0;
        m_pendingHeight = 0;

        const VkExtent2D current = context.Extent();
        if (static_cast<std::uint32_t>(width) == current.width &&
            static_cast<std::uint32_t>(height) == current.height) {
            return; // 同尺寸：Context::Resize 也会拒绝；所有视图保持不动
        }

        // Vulkan 的 Win32 surface 把交换链 extent 绑在窗口客户区上
        // （Windows 上 caps.maxImageExtent == currentExtent）。手动拖动时窗口已经是提交后的尺寸；
        // 脚本化的 --resize-test 则必须先让操作系统窗口跟上请求的尺寸，否则 vkCreateSwapchainKHR
        // 选不到脚本要求的 extent。glfwSetWindowSize 会触发 WM_SIZE，由共用的 Window 子类提交；
        // 下一帧 ConsumeResizeRequest 会用交换链已有的尺寸再调用一次这个 Resize()，
        // 于是走上面同尺寸的提前返回（无操作）。
        if (common::Window* window = context.Window();
            window != nullptr && (window->Width() != width || window->Height() != height)) {
            glfwSetWindowSize(window->Native(), width, height);
        }

        // 1) 释放任何在途帧可能还在引用的东西之前，先让 GPU 空闲。
        context.WaitIdle();

        // 2) 在 Context::Resize 销毁旧 VkSwapchainKHR 之前，先释放 demo 自己持有的、包着旧交换链 /
        //    旧 extent 的对象（视图必须先于交换链死亡）。
        DestroySwapChainTargets();

        // 3) 共用的 context 路径：新交换链（oldSwapchain 交接）、新的 context 视图 / 帧缓冲 /
        //    逐图像信号量，捕获暂存资源被丢弃。
        const bool rebuilt = context.Resize(static_cast<std::uint32_t>(width),
                                            static_cast<std::uint32_t>(height));
        if (!rebuilt) {
            // context 拒绝了（比如它仍把旧尺寸当成当前尺寸）：交换链没被替换，
            // 那就为没变的交换链重建我们的视图然后返回。
            CreateSwapChainTargets(context);
            return;
        }

        // 4) 为新交换链和新 extent 重建 demo 自己持有的依赖尺寸的对象。
        CreateSwapChainTargets(context);

        const VkExtent2D extent = context.Extent();
        if (extent.width != static_cast<std::uint32_t>(width) ||
            extent.height != static_cast<std::uint32_t>(height)) {
            LOG_ERROR("[resize] size mismatch after rebuild: requested %dx%d, swap chain reports %ux%u",
                      width, height, extent.width, extent.height);
            m_resizeTestFailed = true;
            return;
        }
        LOG_INFO("[resize] viewport/scissor updated to %ux%u, swap chain image views + depth target %ux%u + framebuffers recreated; VkRenderPass, VkPipeline, pipeline layout and vertex/index buffers kept (size-independent)",
                 extent.width, extent.height, extent.width, extent.height);
    }

    void DrawFrame(vk::Context& context, const common::FrameInfo& info) {
        if (m_resizeTestEnabled && !m_resizeTestDone) {
            StepResizeTest(context, info);
            return;
        }
        RenderFrame(info.time);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 context 由 runner 自己关闭。
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序正好和创建相反。我们的交换链图像视图必须先于它们包裹的 VkSwapchainKHR 死亡
        // （Context::Shutdown 之后才会销毁交换链）。
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        DestroySwapChainTargets();
        if (m_renderPass) vkDestroyRenderPass(device, m_renderPass, nullptr);

        m_pipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_renderPass = VK_NULL_HANDLE;
        m_context = nullptr;
    }

    // --resize-test 用到的可选 DemoRunner 钩子。
    bool IsFinished() const { return m_resizeTestEnabled && m_resizeTestDone; }
    bool ExitOk() const { return !m_resizeTestFailed; }

private:
    // =======================================================================
    // 1. 带两个附件的 render pass：颜色（交换链）+ 深度（D32_SFLOAT）。
    //    和 depth_test Vulkan 是同一个 pass；它只编码格式、采样数、加载/存储操作和布局——
    //    不含像素尺寸——所以每次缩放都能原样保留。
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // pass 开始时清成 1.0
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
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
    // 2. 依赖尺寸的目标：交换链颜色视图、深度图像/视图、帧缓冲。
    //    启动时调用一次，每次 Context::Resize() 之后再次调用。
    // =======================================================================
    void CreateSwapChainTargets(vk::Context& context) {
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        (void)context;
    }

    void DestroySwapChainTargets() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }
        for (VkFramebuffer framebuffer : m_framebuffers) {
            if (framebuffer) vkDestroyFramebuffer(device, framebuffer, nullptr);
        }
        m_framebuffers.clear();
        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        // 我们自己的交换链颜色视图必须在交换链本身之前销毁。
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        m_colorViews.clear();
    }

    // 颜色图像视图：每个交换链图像一个。VkContext 为它自己的纯颜色 pass 保留了一套私有视图；
    // VkImageView 只是「如何读取一张图像」的描述，所以我们从共用的 VkSwapchainKHR 查询同一批
    // 交换链图像，再为带深度的 render pass 造第二套视图。没有任何 GPU 图像被复制。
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

    // 深度目标：在当前 extent 上全新创建一个 VkImage（D32_SFLOAT）。VkImage 的 extent 在创建时
    // 就固定了，所以每次缩放之后都要销毁旧的深度图像/视图/内存并建新的——
    // D3D12 在 RebuildDepthTarget() 里也是这么做的。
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

    // 帧缓冲：每个交换链图像一个，在当前 extent 上绑定 {颜色视图, 深度视图}。
    // VkFramebuffer 内嵌了具体的附件视图以及宽度/高度，所以在交换链和深度目标重建之后，
    // 所有帧缓冲都要重建。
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
    // 3. 立方体几何缓冲和图形管线 —— 只创建一次，缩放时永不重建。
    //    逐字拷自 depth_test 的 Vulkan/D3D12 两侧（冻结的契约）。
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

    void CreatePipeline() {
        VkDevice device = m_context->Device();

        // 复用已经编译好的 depth_test SPIR-V 产物（CMake 里的 REUSE_SHADER_SET depth_test）。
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

        // 顶点输入：binding 0，跨距 24 字节（common::VertexPC：float3 位置 + float3 颜色）。
        const VkVertexInputBindingDescription bindingDesc =
            common::VertexBindingDescription(sizeof(common::VertexPC));
        const auto attrDescs = common::VertexPCAttributes();

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &bindingDesc;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrDescs.size());
        vertexInput.pVertexAttributeDescriptions = attrDescs.data();

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 动态视口 + 裁剪：管线里不含任何像素尺寸。每一帧从 context.Extent() 设置视口
        // （负高度做 Y 翻转，和 depth_test 同一约定）和裁剪矩形，所以缩放从不需要碰管线。
        const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamicState{};
        dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamicState.dynamicStateCount = 2;
        dynamicState.pDynamicStates = dynamicStates;

        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.scissorCount = 1;

        // 光栅化：背面剔除 + CCW 正面 + 负高度视口（这是 depth_test 针对共享立方体绕序实测出的
        // 匹配组合）。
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

        // 深度状态：测试开、写入开、比较 LESS（D3D12_COMPARISON_FUNC_LESS）。
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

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

        // 管线布局：一个 64 字节 push constant 范围（b0 Transform），只给顶点阶段。
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // VkPipeline（= PSO）。格式：render pass 颜色 = 交换链格式，深度 = D32_SFLOAT；
        // extent 和具体图像都不属于管线的一部分。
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
        info.pDynamicState = &dynamicState;
        info.layout = m_pipelineLayout;
        info.renderPass = m_renderPass;
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline created once from depth_test shaders (dynamic viewport/scissor, D32_SFLOAT depth, LESS, back-face culling); it has no size dependency and is reused across resize rebuilds");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // 4. 逐帧：往带深度的 render pass 里录制一次索引绘制，帧缓冲、渲染区域、
    //    动态视口/裁剪矩形和宽高比都使用当前 extent。
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链过期（VK_ERROR_OUT_OF_DATE_KHR）：跳过这一帧
        }

        const VkExtent2D extent = m_context->Extent();
        const float angle = time * 0.8f;
        const common::float4x4 world =
            common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
        const common::float4x4 view =
            common::LookAt({2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        // 投影宽高比每帧都跟着当前 extent 走，和 D3D12 侧一样。
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // 动态视口（负高度 = Y 翻转）+ 当前 extent 的裁剪矩形。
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
        pass.framebuffer = m_framebuffers[frame.imageIndex]; // 为新交换链重建过
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = extent;
        pass.clearValueCount = 2;
        pass.pClearValues = clears;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform),
                           &transform);

        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // =======================================================================
    // 5. --resize-test 状态机（和 D3D12 demo 完全一致）：
    //    每个尺寸 10 帧，第 10 帧做一次单帧捕获，校验 + 写 PPM，然后 Resize()。
    // =======================================================================
    void StepResizeTest(vk::Context& context, const common::FrameInfo& info) {
        ++m_frameInStage;
        const bool lastFrameOfStage = (m_frameInStage >= kResizeTestFramesPerStage);
        if (lastFrameOfStage) {
            // 为这一帧启用一次单帧捕获：EndFrame 会在 present 之前，按当前 extent 把刚渲染完的
            // 交换链图像拷进主机可见的暂存缓冲。
            context.RequestCapture();
        }
        RenderFrame(info.time);
        if (!lastFrameOfStage) {
            return;
        }
        // 一次性：在下一帧 / 下一阶段之前解除（VkContext 会一直保持捕获启用直到被清除，
        // 和 D3D12Context 完全一样）。
        context.CancelCaptureRequest();

        VerifyStage(context);
        AdvanceStage(context);
    }

    static std::size_t CountNonBackgroundPixels(const std::vector<std::uint8_t>& rgba,
                                                std::uint32_t width, std::uint32_t height) {
        if (width == 0 || height == 0 ||
            rgba.size() != static_cast<std::size_t>(width) * height * 4) {
            return 0;
        }
        // 和 common::DemoRunner 的自检用同一判据：角上的像素是清屏色，
        // 统计通道差之和超过 UNORM 舍入阈值的像素数。
        const int backgroundR = rgba[0];
        const int backgroundG = rgba[1];
        const int backgroundB = rgba[2];
        std::size_t differing = 0;
        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        for (std::size_t i = 0; i < pixelCount; ++i) {
            const int dr = std::abs(static_cast<int>(rgba[i * 4 + 0]) - backgroundR);
            const int dg = std::abs(static_cast<int>(rgba[i * 4 + 1]) - backgroundG);
            const int db = std::abs(static_cast<int>(rgba[i * 4 + 2]) - backgroundB);
            if (dr + dg + db > 24) {
                ++differing;
            }
        }
        return differing;
    }

    void VerifyStage(vk::Context& context) {
        const int expectedW = kResizeTestSizes[m_stage][0];
        const int expectedH = kResizeTestSizes[m_stage][1];

        std::vector<std::uint8_t> rgba;
        std::uint32_t capturedW = 0;
        std::uint32_t capturedH = 0;
        const bool captured = context.CaptureBackBuffer(rgba, capturedW, capturedH);
        const std::size_t differing =
            captured ? CountNonBackgroundPixels(rgba, capturedW, capturedH) : 0;
        const VkExtent2D extent = context.Extent();

        const bool dimensionsMatch = captured && capturedW == static_cast<std::uint32_t>(expectedW) &&
                                     capturedH == static_cast<std::uint32_t>(expectedH) &&
                                     extent.width == capturedW && extent.height == capturedH;
        const bool pass = dimensionsMatch && differing > 0;

        if (!pass) {
            LOG_ERROR("[resize-test] stage %d/%d %dx%d: FAIL (captured=%d capturedSize=%ux%u swapChain=%ux%u viewport=%ux%u differingPixels=%zu)",
                      m_stage + 1, kResizeTestStageCount, expectedW, expectedH, captured ? 1 : 0,
                      capturedW, capturedH, extent.width, extent.height, extent.width, extent.height,
                      differing);
            m_resizeTestFailed = true;
            return;
        }

        LOG_INFO("[resize-test] stage %d/%d %dx%d: back buffer actual %ux%u, viewport %ux%u, self-test PASS: %zu pixels differ from clear color",
                 m_stage + 1, kResizeTestStageCount, expectedW, expectedH, extent.width,
                 extent.height, extent.width, extent.height, differing);

        WriteStagePpm(rgba, capturedW, capturedH);
    }

    void WriteStagePpm(const std::vector<std::uint8_t>& rgba, std::uint32_t width,
                       std::uint32_t height) {
        std::filesystem::path directory = m_resizeOutDir.empty()
                                              ? std::filesystem::path(".")
                                              : std::filesystem::path(m_resizeOutDir);
        // 如果没有显式给输出目录但 --screenshot 指向了某个位置，就把各尺寸的 PPM 放在那张截图的
        // 旁边，而不是当前工作目录。
        if (m_resizeOutDir.empty() && !m_screenshotPath.empty()) {
            const std::filesystem::path parent =
                std::filesystem::path(m_screenshotPath).parent_path();
            if (!parent.empty()) {
                directory = parent;
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        const std::filesystem::path path =
            directory / ("resize_" + std::to_string(width) + "x" + std::to_string(height) + ".ppm");

        std::ofstream out(path, std::ios::binary);
        if (!out) {
            LOG_ERROR("[resize-test] failed to open %s for writing", path.string().c_str());
            m_resizeTestFailed = true;
            return;
        }
        char header[64];
        const int headerLength = std::snprintf(header, sizeof(header), "P6\n%u %u\n255\n", width, height);
        out.write(header, headerLength);

        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        std::vector<std::uint8_t> rgb(pixelCount * 3);
        for (std::size_t i = 0; i < pixelCount; ++i) {
            rgb[i * 3 + 0] = rgba[i * 4 + 0];
            rgb[i * 3 + 1] = rgba[i * 4 + 1];
            rgb[i * 3 + 2] = rgba[i * 4 + 2];
        }
        out.write(reinterpret_cast<const char*>(rgb.data()),
                  static_cast<std::streamsize>(rgb.size()));
        if (!out.good()) {
            LOG_ERROR("[resize-test] write failed for %s", path.string().c_str());
            m_resizeTestFailed = true;
            return;
        }
        LOG_INFO("[resize-test] screenshot saved: %s (%ux%u, PPM P6 RGBA->RGB)",
                 path.string().c_str(), width, height);
    }

    void AdvanceStage(vk::Context& context) {
        const int nextStage = m_stage + 1;
        if (nextStage >= kResizeTestStageCount) {
            m_resizeTestDone = true;
            LOG_INFO("[resize-test] finished: %d sizes x %d frames verified, result=%s",
                     kResizeTestStageCount, kResizeTestFramesPerStage,
                     m_resizeTestFailed ? "FAIL" : "PASS");
            return;
        }
        m_stage = nextStage;
        m_frameInStage = 0;
        const int targetWidth = kResizeTestSizes[nextStage][0];
        const int targetHeight = kResizeTestSizes[nextStage][1];
        LOG_INFO("[resize-test] scripted resize (same Resize() path as WM_SIZE/WM_EXITSIZEMOVE): -> %dx%d",
                 targetWidth, targetHeight);
        Resize(context, targetWidth, targetHeight);
    }

    // -----------------------------------------------------------------------
    // 小辅助函数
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
    // 场景数据（与 D3D12 侧和 depth_test 共享的冻结契约）
    // -----------------------------------------------------------------------
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT; // D3D12：DXGI_FORMAT_D32_FLOAT
    static constexpr uint32_t kIndexCount = 36; // 6 个面 * 2 个三角形 * 3 个索引

    // 8 个立方体角点，位置在 [-1, 1]^3 内，颜色由位置推出（逐字拷自 depth_test /
    // D3D12 resize demo）。
    static inline const common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}},
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}},
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}},
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}},
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}},
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}},
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}},
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}},
    };

    // 36 个 uint16 索引：12 个三角形，从外侧看是 CCW（与 depth_test 相同的绕序契约）。
    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z 面
        1, 0, 3, 1, 3, 2, // -Z 面
        1, 2, 6, 1, 6, 5, // +X 面
        0, 4, 7, 0, 7, 3, // -X 面
        3, 7, 6, 3, 6, 2, // +Y 面
        0, 1, 5, 0, 5, 4, // -Y 面
    };

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有（比 demo 活得更久）

    // 与尺寸无关的对象（在 Init 里创建一次，跨缩放保留）。
    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // 依赖尺寸的对象（每次缩放重建时都重做）。
    std::vector<VkImageView> m_colorViews; // 我们自己的交换链图像视图
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_framebuffers;

    // 被推迟的（最小化时）尺寸（如果有）；0x0 期间交换链保持不动。
    int m_pendingWidth = 0;
    int m_pendingHeight = 0;

    // --resize-test 状态。
    bool m_resizeTestEnabled = false;
    bool m_resizeTestDone = false;
    bool m_resizeTestFailed = false;
    int m_stage = 0;
    int m_frameInStage = 0;
    std::string m_resizeOutDir;
    std::string m_screenshotPath;
};

} // namespace demo