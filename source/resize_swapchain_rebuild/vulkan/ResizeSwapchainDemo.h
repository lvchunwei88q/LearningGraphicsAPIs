// ---------------------------------------------------------------------------
// [Resize + Swap Chain Rebuild] Vulkan example — frame recording, Resize path, --resize-test
//
// Scene: the depth_test rotating cube (shared shaders/depth_test.hlsl reused unchanged, no copy;
// CMake links this target with `REUSE_SHADER_SET depth_test`, so SHADER_DIR already contains
// depth_test.vs.spv / depth_test.ps.spv and no new shader set is compiled).
// The D3D12 twin is source/resize_swapchain_rebuild/d3d12/ResizeSwapchainDemo.h; read them side by side.
//
// ===========================================================================
// 1. What the Vulkan Resize(width, height) path does (one path for manual drag and --resize-test)
// ===========================================================================
//   Manual window drag:
//     The shared Win32 subclass in common/Window.cpp only records the pending size while the border
//     is dragged (WM_ENTERSIZEMOVE / WM_SIZE) and commits it once on WM_EXITSIZEMOVE (or immediately
//     for maximize/restore); SAFE_MINIMIZED (0x0) is dropped. DemoRunner drains committed requests
//     into demo.Resize(context, width, height). Dragging therefore never rebuilds per pixel.
//   Automated script (--resize-test):
//     Calls the very same Resize(context, width, height) method directly.
//
//   What Resize does, in order:
//     1. width <= 0 || height <= 0 (minimized): log, remember the pending size, return — NOTHING is
//        released; the last valid swap chain, depth target and framebuffers stay alive.
//     2. Same size as context.Extent(): return — same-size requests rebuild nothing.
//     3. context.WaitIdle() — vkDeviceWaitIdle: no command buffer or presentation operation may
//        still reference the old swap chain images / image views / framebuffers we are about to
//        destroy, nor the old VkSwapchainKHR that Context::Resize retires.
//     4. Destroy the demo-owned size-dependent objects BEFORE Context::Resize replaces the swap
//        chain: our framebuffers, our own swap chain color views and the D32_SFLOAT depth
//        image/view/memory. A VkImageView created from a swap chain image must not outlive the
//        VkSwapchainKHR that owns that image.
//     5. context.Resize(width, height): the shared context path (same as D3D12's
//        Context::Resize/ResizeBuffers) — re-query surface capabilities, create a new swap chain
//        with oldSwapchain handover, destroy the old swap chain, recreate its own image views,
//        framebuffers, per-image "render finished" semaphores and the images-in-flight table, and
//        drop the old capture staging resources.
//     6. Recreate the demo-owned objects for the new swap chain and extent: a fresh set of color
//        views from vkGetSwapchainImagesKHR(context.SwapChain()), a fresh D32_SFLOAT depth
//        image/view at context.Extent(), and one framebuffer per new image.
//     7. Next frames set viewport/scissor as DYNAMIC state from context.Extent() and compute the
//        projection aspect from the same extent — no stale 1280x720 viewport can survive a resize.
//
//   What is NOT rebuilt (size-independent, kept across resize):
//     * Our VkRenderPass (two attachments: swap chain color format + D32_SFLOAT; formats, sample
//       count, load/store ops and layouts only — it embeds no pixel extent), and the pipeline.
//     * VkPipeline / VkPipelineLayout (shaders, vertex layout, raster/depth/blend state, viewport
//       and scissor are dynamic state, mvp is a push constant).
//     * Cube vertex/index VkBuffers, the pipeline layout, descriptor-free push constant layout.
//     * Context-owned command pool/buffers, imageAvailable semaphores and in-flight fences.
//
//   Why resizing only the viewport is wrong:
//     The swap chain images still have the old pixel dimensions, so Present scales the old image
//     to the new window (blurry/stretched), the depth attachment's extent no longer matches the
//     color attachment (framebuffer/render-area validation errors), and the cube stretches at
//     non-16:9 sizes unless the projection aspect follows the new extent.
//
//   VK_ERROR_OUT_OF_DATE_KHR / VK_SUBOPTIMAL_KHR versus DXGI:
//     D3D12 has no out-of-date acquire; Present can return DXGI_ERROR_DEVICE_REMOVED/RESET and
//     ResizeBuffers fails with DXGI_ERROR_INVALID_CALL while references remain. In Vulkan,
//     vkAcquireNextImageKHR returning VK_ERROR_OUT_OF_DATE_KHR makes Context::BeginFrame return a
//     Frame with cmd == VK_NULL_HANDLE so the caller skips that frame; vkQueuePresentKHR returning
//     VK_SUCCESS / VK_SUBOPTIMAL_KHR / VK_ERROR_OUT_OF_DATE_KHR is accepted (not an error). This
//     demo does not lazily rebuild from those codes: the shared Window hook delivers the committed
//     resize, and the explicit Resize() path above rebuilds once. A production engine would also
//     set a "rebuild requested" flag on SUBOPTIMAL/OUT_OF_DATE so the next frame rebuilds even
//     without a WM_SIZE (e.g. DPI/monitor move).
//
// ===========================================================================
// 2. --resize-test (automated verification, no human dragging)
// ===========================================================================
//   Script: initial 1280x720 -> 10 frames -> resize(960,540) -> 10 frames ->
//           resize(1600,900) -> 10 frames -> resize(1280,720) -> 10 frames -> exit 0.
//   On the 10th frame of each size the demo requests a one-shot capture through the shared
//   VkContext capture path (vkCmdCopyImageToBuffer of the just-rendered swap chain image before
//   present), cancels the request, checks that the captured image really has the new dimensions
//   and is not blank (same dr+dg+db > 24 criterion as DemoRunner's --self-test) and writes
//   resize_<W>x<H>.ppm. Any failed stage turns ExitOk() false -> exit code 1.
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

// Push constant block: must match `ConstantBuffer<TransformData> Transform : register(b0)` in
// shaders/depth_test.hlsl, 64 bytes. D3D12 passes the same 64 bytes as root constants.
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

class ResizeSwapchainDemo {
public:
    // Tells DemoRunner to create a resizable GLFW window (only this demo opts in).
    static constexpr bool kResizableWindow = true;

    static constexpr int kResizeTestStageCount = 4;
    static constexpr int kResizeTestFramesPerStage = 10;
    // Scripted sizes: initial 1280x720, 960x540, 1600x900, back to 1280x720.
    static constexpr int kResizeTestSizes[kResizeTestStageCount][2] = {
        {1280, 720}, {960, 540}, {1600, 900}, {1280, 720},
    };

    // Same contract expected by common::RunDemo: Init(context) / DrawFrame(context, info) / Shutdown(context).
    void Init(vk::Context& context) {
        m_context = &context;

        // Everything that is size-independent is created exactly once here.
        CreateRenderPass();
        CreateGeometryBuffers();
        CreatePipeline();
        // Size-dependent targets for the startup swap chain (context.Init already created it).
        CreateSwapChainTargets(context);

        const VkExtent2D extent = context.Extent();
        LOG_INFO("[resize] initial swap chain %ux%u, viewport %ux%u, depth target %ux%u",
                 extent.width, extent.height, extent.width, extent.height, extent.width,
                 extent.height);
    }

    // Optional DemoRunner hook: receives the parsed command line options.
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

    // The one Resize entry point: DemoRunner calls it for committed WM_SIZE/WM_EXITSIZEMOVE
    // requests, and the --resize-test script calls it for its internal size switches.
    void Resize(vk::Context& context, int width, int height) {
        if (width <= 0 || height <= 0) {
            // Minimized / zero client area: never touch the swap chain, image views or depth
            // target. Remember the pending size and wait for the next valid resize.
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
            return; // same size: Context::Resize would refuse as well; leave every view untouched
        }

        // Vulkan's Win32 surface ties the swap chain extent to the window's client area
        // (caps.maxImageExtent == currentExtent on Windows). For a manual drag the window already
        // has the committed size; for the scripted --resize-test the OS window must follow the
        // requested size first, otherwise vkCreateSwapchainKHR cannot pick the scripted extent.
        // glfwSetWindowSize triggers WM_SIZE, which the shared Window subclass commits; the next
        // frame's ConsumeResizeRequest then calls this same Resize() with the size the swap chain
        // already has, which returns immediately above (same-size no-op).
        if (common::Window* window = context.Window();
            window != nullptr && (window->Width() != width || window->Height() != height)) {
            glfwSetWindowSize(window->Native(), width, height);
        }

        // 1) GPU idle before releasing anything the in-flight frames may still reference.
        context.WaitIdle();

        // 2) Release the demo-owned objects that wrap the old swap chain / old extent BEFORE
        //    Context::Resize destroys the old VkSwapchainKHR (views must die before the swap chain).
        DestroySwapChainTargets();

        // 3) Shared context path: new swap chain (oldSwapchain handover), new context views /
        //    framebuffers / per-image semaphores, capture staging resources dropped.
        const bool rebuilt = context.Resize(static_cast<std::uint32_t>(width),
                                            static_cast<std::uint32_t>(height));
        if (!rebuilt) {
            // Context refused (e.g. it still considered the old size current): the swap chain was
            // not replaced, so rebuild our views for the unchanged swap chain and return.
            CreateSwapChainTargets(context);
            return;
        }

        // 4) Demo-owned size-dependent objects for the new swap chain and extent.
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

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation. Our swap chain image views must die before
        // the VkSwapchainKHR they wrap (Context::Shutdown destroys the swap chain afterwards).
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

    // Optional DemoRunner hooks used by --resize-test.
    bool IsFinished() const { return m_resizeTestEnabled && m_resizeTestDone; }
    bool ExitOk() const { return !m_resizeTestFailed; }

private:
    // =======================================================================
    // 1. Render pass with TWO attachments: color (swap chain) + depth (D32_SFLOAT).
    //    Same pass as depth_test Vulkan; it only encodes formats, sample count, load/store ops
    //    and layouts — no pixel extent — so it survives every resize unchanged.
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
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // clear to 1.0 at pass start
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
    // 2. Size-dependent targets: swap chain color views, depth image/view, framebuffers.
    //    Called once at startup and again after every Context::Resize().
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
        // Our swap chain color views must be destroyed before the swap chain itself.
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        m_colorViews.clear();
    }

    // Color image views: one per swap chain image. VkContext keeps its own private views for its
    // color-only pass; a VkImageView is only a description of how to read an image, so we query
    // the same swap chain images from the shared VkSwapchainKHR and make a second set of views
    // for our depth-enabled render pass. No GPU image is duplicated.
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

    // Depth target: a brand-new VkImage (D32_SFLOAT) at the CURRENT extent. A VkImage's extent is
    // fixed at creation, so after every resize the old depth image/view/memory must be destroyed
    // and a new one created — D3D12 does the same in RebuildDepthTarget().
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

    // Framebuffers: one per swap chain image, binding {color view, depth view} at the current
    // extent. VkFramebuffer embeds the concrete attachment views AND width/height, so all of them
    // are recreated after the swap chain and depth target are rebuilt.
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
    // 3. Cube geometry buffers and the graphics pipeline — created ONCE, never rebuilt on resize.
    //    Copied verbatim from the depth_test Vulkan/D3D12 sides (frozen contract).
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

        // Reuses the already compiled depth_test SPIR-V outputs (REUSE_SHADER_SET depth_test in CMake).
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

        // Vertex input: binding 0, stride 24 bytes (common::VertexPC: float3 position + float3 color).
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

        // Dynamic viewport + scissor: the pipeline carries NO pixel extent. Every frame sets the
        // viewport (negative height for the Y flip, same convention as depth_test) and scissor
        // from context.Extent(), so a resize never requires touching the pipeline.
        const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamicState{};
        dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamicState.dynamicStateCount = 2;
        dynamicState.pDynamicStates = dynamicStates;

        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.scissorCount = 1;

        // Rasterization: cull back faces + CCW front faces + negative-height viewport (depth_test's
        // measured matching pair for the shared cube winding).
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

        // Depth state: test ON, write ON, compare LESS (D3D12_COMPARISON_FUNC_LESS).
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

        // Pipeline layout: one 64-byte push constant range (b0 Transform), vertex stage only.
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // VkPipeline (= PSO). Formats: render pass color = swap chain format, depth = D32_SFLOAT;
        // neither the extent nor the concrete images are part of the pipeline.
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
    // 4. Per frame: record one indexed draw into the depth-enabled render pass, using the
    //    CURRENT extent for framebuffer, render area, dynamic viewport/scissor and aspect.
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain out of date (VK_ERROR_OUT_OF_DATE_KHR): skip this frame
        }

        const VkExtent2D extent = m_context->Extent();
        const float angle = time * 0.8f;
        const common::float4x4 world =
            common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
        const common::float4x4 view =
            common::LookAt({2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        // Projection aspect follows the CURRENT extent every frame, like the D3D12 side.
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // Dynamic viewport (negative height = Y flip) + scissor from the current extent.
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
        pass.framebuffer = m_framebuffers[frame.imageIndex]; // rebuilt for the new swap chain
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
    // 5. --resize-test state machine (mirrors the D3D12 demo exactly):
    //    10 frames per size, one-shot capture on the 10th frame, verify + PPM, then Resize().
    // =======================================================================
    void StepResizeTest(vk::Context& context, const common::FrameInfo& info) {
        ++m_frameInStage;
        const bool lastFrameOfStage = (m_frameInStage >= kResizeTestFramesPerStage);
        if (lastFrameOfStage) {
            // Arm a one-shot capture for THIS frame: EndFrame copies the just-rendered swap chain
            // image into a host-visible staging buffer before present, at the current extent.
            context.RequestCapture();
        }
        RenderFrame(info.time);
        if (!lastFrameOfStage) {
            return;
        }
        // One-shot: disarm before the next frame / next stage (VkContext keeps capture armed
        // until cleared, exactly like D3D12Context).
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
        // Same criterion as common::DemoRunner's self-test: corner pixel is the clear color,
        // count pixels whose summed channel difference exceeds the UNORM rounding threshold.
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
        // If no explicit out dir was given but --screenshot points somewhere, place the per-size
        // PPMs next to that screenshot instead of the working directory.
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
    // Small helpers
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
    // Scene data (frozen contract shared with the D3D12 side and depth_test)
    // -----------------------------------------------------------------------
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT; // D3D12: DXGI_FORMAT_D32_FLOAT
    static constexpr uint32_t kIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners, positions in [-1, 1]^3 with position-derived RGB colors (copied verbatim
    // from depth_test / the D3D12 resize demo).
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

    // 36 uint16 indices: 12 triangles, CCW from outside (same winding contract as depth_test).
    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    vk::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

    // Size-independent objects (created once in Init, kept across resize).
    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // Size-dependent objects (rebuilt on every resize rebuild).
    std::vector<VkImageView> m_colorViews; // our own views of the swap chain images
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_framebuffers;

    // Deferred (minimized) size, if any; the swap chain is left untouched while 0x0.
    int m_pendingWidth = 0;
    int m_pendingHeight = 0;

    // --resize-test state.
    bool m_resizeTestEnabled = false;
    bool m_resizeTestDone = false;
    bool m_resizeTestFailed = false;
    int m_stage = 0;
    int m_frameInStage = 0;
    std::string m_resizeOutDir;
    std::string m_screenshotPath;
};

} // namespace demo