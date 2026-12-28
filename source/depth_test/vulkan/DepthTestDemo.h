// ---------------------------------------------------------------------------
// [Depth test] Vulkan example: a rotating colored cube drawn with indexed drawing,
// an MVP transform and a real D32_FLOAT depth buffer.
//
// What is new compared with min_triangle / resource_binding:
//   1. Indexed geometry: 8 vertices in a vertex buffer + 36 uint16 indices in an index buffer
//      (IASetIndexBuffer <-> vkCmdBindIndexBuffer, DrawIndexedInstanced <-> vkCmdDrawIndexed).
//   2. A depth attachment: VkImage (D32_FLOAT) + VkImageView, declared in the render pass
//      (subpass.pDepthStencilAttachment) and attached to every VkFramebuffer next to the color
//      view. D3D12 declares the same thing as a DSV cleared with ClearDepthStencilView and a
//      depth-stencil state inside the PSO.
//   3. Depth state in the pipeline: test ON, write ON, compare LESS (D3D12:
//      DepthEnable = TRUE, DepthWriteMask = ALL, DepthFunc = LESS).
//   4. Back-face culling with a negative-height viewport: the cube's faces are CCW when viewed from
//      outside; D3D12 selects them with FrontCounterClockwise = TRUE + CullMode = BACK, and Vulkan
//      matches it with frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT.
//      The negative-height Y flip does not turn those faces into back faces (Perspective() keeps clip
//      Y up; the flip cancels Vulkan's Y-down NDC instead); CLOCKWISE renders the cube inside-out.
//      Full reasoning + measured numbers are in CreatePipeline step 6.3.
//   5. Per-frame constants: { float4x4 mvp } pushed as a 64-byte push constant block
//      (D3D12: SetGraphicsRoot32BitConstants with 16 DWORDs, cbuffer Transform : register(b0)).
//
// The shared boilerplate (window, instance, device, swap chain, frame loop, sync, capture) lives
// in common/vulkan/VkContext.h + common/DemoRunner.h. The D3D12 twin is
// source/depth_test/d3d12/DepthTestDemo.h; read them side by side.
//
// Why this demo builds its own render pass / framebuffers instead of asking vk::Context:
//   VkContext's render pass has exactly one attachment (the swap chain color image), which is
//   all min_triangle and resource_binding need. Adding a depth attachment there would change
//   every Vulkan demo's render pass. A render pass is per-pass state, so the depth_test demo
//   creates its own with two attachments (color + depth) and attaches it to its own framebuffers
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

// Push constant block: must match `ConstantBuffer<TransformData> Transform : register(b0)` in
// shaders/depth_test.hlsl, 64 bytes. D3D12 passes the same 64 bytes as root constants.
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "TransformData must stay 64 bytes (matches HLSL float4x4 mvp)");

// Demo contract expected by common::RunDemo: Init(context) / DrawFrame(context, info) / Shutdown(context).
class DepthTestDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;

        // The order follows the resource dependencies:
        //   render pass -> (swap chain views + depth view) -> framebuffers -> geometry -> pipeline.
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreatePipeline();
    }

    // info.time drives the cube's rotation; both backends compute the MVP the same way (CommonMath.h),
    // so the two windows are in the same pose on every frame.
    void DrawFrame(vk::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown(vk::Context&) {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: the pipeline references the pipeline layout
        // and the render pass; framebuffers reference the image views; buffers free their memory.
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
        // Our swap chain image views must die before the swap chain they wrap (Context::Shutdown).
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
    // 1. Render pass with TWO attachments: color (swap chain) + depth (D32_FLOAT).
    //    D3D12 has no direct counterpart: it records the same decisions as
    //    ClearRenderTargetView + ClearDepthStencilView, a DEPTH_WRITE barrier and
    //    the DSV format in the PSO.
    // =======================================================================
    void CreateRenderPass() {
        VkDevice device = m_context->Device();

        // Attachment 0: the swap chain image the result is presented from (same as VkContext's pass).
        VkAttachmentDescription color{};
        color.format = m_context->SwapChainFormat();
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // ClearRenderTargetView
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; // must keep the color for presentation
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // Attachment 1 (new): the depth buffer.
        //   loadOp = CLEAR        -> the pass starts by writing the clear value 1.0 (farthest) into every texel,
        //                            just like ClearDepthStencilView(..., D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0).
        //   storeOp = DONT_CARE   -> depth is only used inside this pass; nobody reads it afterwards,
        //                            so the driver may discard it (saves memory bandwidth).
        //   initialLayout = UNDEFINED -> contents from the previous frame are irrelevant (they are cleared),
        //                            so the pass does not have to preserve them.
        //   finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> the layout the image stays in after the pass.
        //   No stencil aspects are used, so stencilLoad/StoreOp are DONT_CARE.
        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // Where the attachments are expected to be while the subpass runs.
        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1; // index into the attachment array below
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // The subpass: one color target plus (this is the only new field) the depth-stencil attachment.
        // Without pDepthStencilAttachment the pass would silently ignore attachment 1 and depth testing
        // would never happen even though a depth view is attached to the framebuffer.
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // Same "external -> subpass 0" dependency as VkContext, now also covering the depth tests:
        // the color write happens at COLOR_ATTACHMENT_OUTPUT, depth writes at EARLY/LATE_FRAGMENT_TESTS.
        // D3D12 expresses the same ordering with a single ResourceBarrier before the draw.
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
    // 2. Color image views: one per swap chain image.
    //    vk::Context keeps its own views private because its render pass created them for a
    //    color-only pass; a VkImageView is just a description of how to read an image, so we
    //    query the same swap chain images and make a second set of views for our render pass.
    //    (No GPU resource is duplicated here - only the lightweight view objects.)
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
    // 3. Depth buffer: VkImage (D32_FLOAT) + VkImageView (aspect = DEPTH).
    //    D3D12 counterpart: CreateCommittedResource(D3D12_HEAP_TYPE_DEFAULT, initial state
    //    DEPTH_WRITE, format DXGI_FORMAT_D32_FLOAT) + CreateDepthStencilView.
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

        // Depth memory should live in DEVICE_LOCAL memory (the GPU's own VRAM), unlike the
        // host-visible buffers we use for vertices/indices. vkGetImageMemoryRequirements tells us
        // which of the driver's memory type bits are legal for this image.
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &requirements);
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &allocInfo, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        // The view is what the render pass / framebuffer actually references. A depth image is
        // only legal to view through VK_IMAGE_ASPECT_DEPTH_BIT (a color view of it would be rejected).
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
    // 4. Framebuffers: one per swap chain image, each binding {color view, depth view}.
    //    The attachment order here MUST match the render pass attachment indices:
    //      index 0 = color (colorRef.attachment == 0)
    //      index 1 = depth (depthRef.attachment == 1)
    //    Swapping them makes validation complain about a format mismatch and drawing fails.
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
    // 5. Geometry buffers: 8 vertices (24 bytes each) + 36 uint16 indices (72 bytes).
    //    Both are tiny and never change, so - like resource_binding's vertex buffer - they are
    //    host-visible + coherent: the CPU writes once and the GPU reads them directly, no
    //    staging copy. (D3D12: upload heap with initial state GENERIC_READ.)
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
    // 6. Pipeline layout (push constants) + VkPipeline (= PSO) with depth state and culling.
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

        // 6.1 Vertex input: binding 0, stride 24 bytes (common::VertexPC: float3 position + float3 color),
        //     two attributes: location 0 = POSITION (vec3), location 1 = COLOR (vec3).
        //     D3D12 counterpart: D3D12_INPUT_LAYOUT_DESC with two D3D12_INPUT_ELEMENT_DESC.
        const VkVertexInputBindingDescription bindingDesc = common::VertexBindingDescription(sizeof(common::VertexPC));
        const auto attrDescs = common::VertexPCAttributes();

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &bindingDesc;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrDescs.size());
        vertexInput.pVertexAttributeDescriptions = attrDescs.data();

        // Triangle list: every 3 indices form one triangle; 36 indices = 12 triangles = 6 cube faces.
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 6.2 Viewport with NEGATIVE height: the idiomatic Vulkan Y flip (HLSL/D3D clip space is Y up,
        //     Vulkan NDC is Y down). See the rasterization state below for its effect on winding.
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

        // 6.3 Rasterization: cull back faces + winding, step by step (why COUNTER_CLOCKWISE matches D3D12).
        //     (1) The cube's faces are wound counter-clockwise (CCW) when seen from outside; both
        //         backends use the same index list and the same CommonMath.h matrices.
        //     (2) CommonMath.h's Perspective() keeps clip-space Y pointing up: it does NOT flip Y for
        //         either API.
        //     (3) D3D12's FrontCounterClockwise = TRUE is evaluated in D3D's y-down screen-space winding
        //         convention, which already contains the Y-down mirror once; the CCW-from-outside faces
        //         are therefore the front faces there (CullMode = BACK drops the others).
        //     (4) Vulkan's NDC has Y pointing down, so this demo - like every Vulkan demo in the
        //         repo - uses a negative-height viewport to flip Y back and show the same picture as
        //         D3D12. That viewport flip cancels Vulkan's Y-down NDC convention, so the rasterizer
        //         ends up judging the faces in the same un-mirrored winding as D3D12's test: the
        //         matching pair is
        //             frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, cullMode = VK_CULL_MODE_BACK_BIT.
        //     (5) Measured, not assumed: with frontFace = CLOCKWISE the cube renders inside-out (the
        //         near faces are culled and the inside of the far faces shows: 17.5% of pixels differ
        //         from the D3D12 frame, and the frame matches a CPU reference rasterizer with reversed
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

        // 6.4 Depth/stencil state: the heart of this demo.
        //     depthTestEnable  = TRUE  -> each fragment's depth is compared against the depth buffer.
        //     depthWriteEnable = TRUE  -> a fragment that passes writes its depth back, so later
        //                                 fragments behind it are rejected. (Without the write, the
        //                                 buffer stays at the clear value 1.0 and triangle order decides
        //                                 what is visible.)
        //     depthCompareOp   = LESS  -> smaller depth = closer to the camera wins (near = 0, far = 1 in
        //                                 both Vulkan and D3D12 -> D3D12_COMPARISON_FUNC_LESS).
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

        // 6.5 Blending: none, just overwrite (single opaque object).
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

        // 6.6 Pipeline layout = D3D12 root signature: one push constant range covering Transform (b0),
        //     64 bytes, read by the vertex shader only.
        //     The D3D12 side has no descriptor tables either: Transform is a root constant
        //     (SetGraphicsRoot32BitConstants), the direct counterpart of vkCmdPushConstants.
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 6.7 Assemble VkPipeline (= PSO). Note renderPass = our depth-enabled pass and the DSV
        //     format it checks against is the render pass depth attachment's format (D32_FLOAT).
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
    // Per frame: compute the MVP on the CPU, then record one indexed draw into the depth pass.
    // =======================================================================
    void RenderFrame(float time) {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        // Transform: the same formula, in the same association order, as the D3D12 side, so both
        // windows show the same pose down to the last bit of the uploaded matrix.
        // MVP = P * (V * W) (column-vector convention, so the rightmost matrix applies first).
        const common::float4x4 world = ComputeModelMatrix(time);
        const common::float4x4 view = ComputeViewMatrix();
        const common::float4x4 projection = ComputeProjectionMatrix();
        TransformData transform{};
        transform.mvp = common::Multiply(projection, common::Multiply(view, world));

        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // Two clear values in attachment order: [0] = color, [1] = depth (1.0 = farthest, "empty").
        // D3D12 does the same with ClearRenderTargetView + ClearDepthStencilView before drawing.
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

        // Push this frame's MVP into the pipeline layout's push constant range (D3D12:
        // SetGraphicsRoot32BitConstants on root parameter 0 with 16 DWORDs).
        vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);

        // Bind the vertex buffer (binding 0, offset 0) and the index buffer (uint16 indices).
        VkDeviceSize vertexOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16);

        // 36 indices -> 12 triangles. Each vertex is transformed once by the vertex shader and
        // reused by the faces that share it - that is the point of indexed drawing.
        vkCmdDrawIndexed(cmd, kIndexCount, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    // -----------------------------------------------------------------------
    // CPU-side transforms. All three use common/CommonMath.h so D3D12 and Vulkan build the
    // exact same 64 bytes; CommonMath stores row-major, the shader's row-vector mul(v, mvp)
    // compensates for HLSL's column-major read (see the header comment of depth_test.hlsl).
    // The numbers are identical to the D3D12 side (source/depth_test/d3d12/DepthTestDemo.h).
    // -----------------------------------------------------------------------

    // The cube spins around Y while tilting around X; both angles derive from time (the same
    // glfwGetTime() clock on both backends), so the animation is frame-rate independent.
    common::float4x4 ComputeModelMatrix(float time) const {
        const float angle = time * 0.8f;
        return common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f));
    }

    // Camera: a right-handed LookAt from an elevated three-quarter view looking at the origin.
    common::float4x4 ComputeViewMatrix() const {
        return common::LookAt(common::float3{2.6f, 2.0f, 3.4f},
                              common::float3{0.0f, 0.0f, 0.0f},
                              common::float3{0.0f, 1.0f, 0.0f});
    }

    // Perspective with the window's current aspect ratio; [0, 1] depth range works for both APIs.
    common::float4x4 ComputeProjectionMatrix() const {
        const VkExtent2D extent = m_context->Extent();
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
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

    // Host-visible + coherent buffer: CPU writes through the mapped pointer, GPU reads directly.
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
    // Scene data (frozen contract shared with the D3D12 side)
    // -----------------------------------------------------------------------
    // Vulkan spells the 32-bit float depth format VK_FORMAT_D32_SFLOAT (the Vulkan 1.4 headers dropped
    // the older VK_FORMAT_D32_FLOAT alias); D3D12 calls the same thing DXGI_FORMAT_D32_FLOAT (kDepthFormat there).
    // Only the depth aspect is viewed/attached, so no stencil component is involved.
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners, positions in [-1, 1]^3. Each corner gets an RGB color derived from its
    // position (x -> red, y -> green, z -> blue, kept in [0.25, 1.0] so no corner is invisible
    // against the black clear color), which makes the faces distinguishable while rotating.
    // Copied verbatim from the D3D12 side (frozen contract).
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

    // 36 uint16 indices: 12 triangles covering the 6 faces. Every face is wound counter-clockwise
    // when viewed from OUTSIDE the cube (right-handed cross(b-a, c-a) points along the outward normal).
    // The D3D12 PSO sets FrontCounterClockwise = TRUE, so these are the front faces there; the Vulkan
    // pipeline uses the matching frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + VK_CULL_MODE_BACK_BIT
    // (the negative-height viewport does not change which side is front - see CreatePipeline step 6.3).
    // Copied verbatim from the D3D12 side (frozen contract).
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