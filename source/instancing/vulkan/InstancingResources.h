// ---------------------------------------------------------------------------
// [Instancing] Vulkan resources — creation and one-time upload
//
// Split from InstancingDemo.h on purpose (symmetric with the D3D12 twin's InstancingResources.h and
// with texture_sampling): this file owns everything created once in Init() — the two-attachment
// render pass (color + depth), swap chain views, D32_FLOAT depth image, framebuffers, the 8-vertex
// cube buffer, the 36-index buffer, the 125-entry per-instance buffer (matrices + colors are
// generated ONCE and never touched again) and the pipeline. InstancingDemo.h only updates the
// single shared field-rotation matrix and records the frame.
//
// What is new compared with depth_test / texture_sampling:
//   1. TWO vertex input bindings with different step rates:
//        binding 0: common::VertexP   (8 cube corners, stride 12, VK_VERTEX_INPUT_RATE_VERTEX)
//        binding 1: common::InstanceData (125 records, stride 80, VK_VERTEX_INPUT_RATE_INSTANCE)
//      location 0 = POSITION (binding 0), locations 1..4 = INSTANCE0..3 (binding 1, offsets
//      0/16/32/48), location 5 = COLOR (binding 1, offset 64). The locations are exactly what dxc
//      assigns in instancing.hlsl's declaration order (verified with spirv-dis on
//      out/debug/shaders/instancing.vs.spv) and are produced by common::InstancingAttributes();
//      the two bindings come from common::InstancingBindingDescriptions().
//      D3D12 counterpart: two input slots (slot 0 = VertexP per-vertex, slot 1 = InstanceData
//      per-instance with InstanceDataStepRate = 1) in common::VertexPInstancingInputLayout().
//   2. One command buffer binds BOTH vertex buffers at once —
//      vkCmdBindVertexBuffers(cmd, 0, 2, {cubeVB, instanceVB}, {0, 0}) — and issues a single
//      vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0) (= DrawIndexedInstanced(36, 125, 0, 0, 0)): one draw
//      call for all 125 cubes. The input assembler re-reads the 8 vertices for every instance and
//      advances binding 1 by 80 bytes after each instance.
//   3. push constants grew to 128 bytes: SceneData { float4x4 viewProj; float4x4 fieldRotation; }
//      (offset 0 and 64), VERTEX stage, same layout as the HLSL SceneData. Only fieldRotation
//      changes per frame (RotateY(time * 0.25)); viewProj = P * V is fixed, and the 125 instance
//      matrices live in the instance buffer from Init on (zero per-instance CPU cost per frame).
//      D3D12: root constants b0, 32 DWORDs (SetGraphicsRoot32BitConstants(0, 32, &scene, 0)).
//
// Unchanged from depth_test: the two-attachment render pass (color + D32_FLOAT depth, cleared to
// 1.0, LESS, depth writes on), negative-height viewport, back-face culling with
// frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT, and the cube
// corner order / CCW index winding.
//
// Instance generation contract (shared verbatim with the D3D12 twin so both backends produce the
// same 125 cubes and the same screenshot at --freeze-time):
//   * 5x5x5 grid, kGridSpacing = 2.0, centered on the origin: (ix-2)*2, (iy-2)*2, (iz-2)*2 for
//     ix, iy, iz in 0..4 (x fastest: index = (iz * 5 + iy) * 5 + ix).
//   * Deterministic xorshift32 PRNG seeded with 0x12345678u:
//       state ^= state << 13; state ^= state >> 17; state ^= state << 5;
//       nextFloat() = (state & 0x00FFFFFFu) / 16777216.0f   (in [0, 1))
//     Fixed integer PRNG instead of std::rand() so every compiler produces bit-identical values.
//   * Per instance, consume SEVEN randoms in this exact order:
//       scaleX = 0.36 + 0.16 * r0, scaleY = 0.36 + 0.16 * r1, scaleZ = 0.36 + 0.16 * r2,
//       angleY = 2*pi * r3, colorR = 0.25 + 0.75 * r4, colorG = 0.25 + 0.75 * r5, colorB = 0.25 + 0.75 * r6.
//   * CPU model matrix M = T(grid) * RotateY(angleY) * Scale(scaleX, scaleY, scaleZ) (column-vector
//     convention, same as CommonMath). InstanceData.transform stores the four COLUMNS of M as its
//     four float4 rows (the transposed matrix), so instancing.hlsl multiplies row vectors directly:
//       col0 = ( c*sx, 0,  -s*sx, 0 )
//       col1 = ( 0,    sy, 0,      0 )
//       col2 = ( s*sz, 0,  c*sz,  0 )
//       col3 = ( tx,   ty, tz,     1 )
//     color = (colorR, colorG, colorB, 1).
//   * Camera / global constants (also shared with the D3D12 twin):
//       view       = LookAt({9.0, 7.2, 11.5}, {0, 0, 0}, {0, 1, 0})
//       projection = Perspective(0.9 rad, width/height, 0.1, 100)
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
    static constexpr int kGridCenter = static_cast<int>(kGridDim / 2); // index 2 -> coordinate 0
    static constexpr float kFieldSpinSpeed = 0.25f; // rad/s, whole-field rotation around world Y

    // Vulkan spells the 32-bit float depth format VK_FORMAT_D32_SFLOAT (D3D12: DXGI_FORMAT_D32_FLOAT).
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 cube corners in [-1, 1]^3 (same corner order / winding as depth_test). VertexP is
    // position-only: per-instance color + the VS's cheap position shade replace a normal.
    // Copied verbatim from the D3D12 side (frozen contract).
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

    // 36 uint16 indices, every face CCW when seen from OUTSIDE (identical to depth_test). The
    // pipeline keeps frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT,
    // so these are the front faces. Copied verbatim from the D3D12 side (frozen contract).
    static inline const uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // b0 constants, 128 bytes (D3D12 root constants <-> Vulkan push constants). Both matrices are
    // plain CommonMath row-major float4x4 uploaded raw; HLSL's default column-major layout reads
    // them transposed, so the VS multiplies row vectors:
    //   world = mul(mul(localPos, model), fieldRotation); clip = mul(world, viewProj).
    struct SceneConstants {
        common::float4x4 viewProj;      // P * V, fixed (computed once in Init)
        common::float4x4 fieldRotation; // RotateY(time * kFieldSpinSpeed), one matrix per frame
    };
    static_assert(sizeof(SceneConstants) == 128, "SceneConstants must be 128 bytes (32 push constant words)");

    void Init(vk::Context& context) {
        m_context = &context;

        // Same dependency order as depth_test / texture_sampling: render pass -> views/framebuffers
        // -> geometry + instance buffer -> pipeline.
        CreateRenderPass();
        CreateColorImageViews();
        CreateDepthResources();
        CreateFramebuffers();
        CreateGeometryBuffers();
        CreateInstanceBuffer();
        CreatePipeline();
    }

    // Fixed part of the b0 constants: view * projection for this camera. The caller copies this
    // and overwrites fieldRotation each frame before calling vkCmdPushConstants.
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

    // Called by DemoRunner after WaitIdle(); the context itself is shut down afterwards by the runner.
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // Destruction is the exact reverse of creation: the pipeline references the pipeline layout
        // and the render pass; framebuffers reference the image views; buffers free their memory.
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
        // Our swap chain image views must die before the swap chain they wrap (Context::Shutdown).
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
    // =======================================================================
    // Deterministic per-instance data, generated ONCE in Init (CPU per-frame cost for the 125
    // instance matrices is zero afterwards). See the contract at the top of this file; the code is
    // a verbatim copy of demo::InstancingResources in source/instancing/d3d12/InstancingResources.h
    // so both backends upload bit-identical 10,000-byte instance buffers.
    // =======================================================================
    static common::InstanceData MakeInstance(float tx, float ty, float tz,
                                             float sx, float sy, float sz, float angleY,
                                             float r, float g, float b) {
        const float c = std::cos(angleY);
        const float s = std::sin(angleY);

        // Columns of M = T * RotateY(angleY) * S (column-vector convention). Storing the columns
        // as rows makes HLSL's float4x4(INSTANCE0..3) equal M^T, so mul(v, model) == M * v.
        common::InstanceData data{};
        data.transform[0] = c * sx;  data.transform[1] = 0.0f; data.transform[2] = -s * sx; data.transform[3] = 0.0f;
        data.transform[4] = 0.0f;    data.transform[5] = sy;   data.transform[6] = 0.0f;    data.transform[7] = 0.0f;
        data.transform[8] = s * sz;  data.transform[9] = 0.0f; data.transform[10] = c * sz; data.transform[11] = 0.0f;
        data.transform[12] = tx;     data.transform[13] = ty;  data.transform[14] = tz;     data.transform[15] = 1.0f;

        data.color[0] = r;
        data.color[1] = g;
        data.color[2] = b;
        data.color[3] = 1.0f;
        return data;
    }

    static void GenerateInstances(common::InstanceData (&instances)[kInstanceCount]) {
        // xorshift32: tiny, deterministic and integer-only, so every compiler/backend produces the
        // exact same 125 instances (std::rand()'s sequence is implementation-defined).
        std::uint32_t state = 0x12345678u;
        auto nextU32 = [&state]() {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        };
        auto nextFloat = [&nextU32]() {
            return static_cast<float>(nextU32() & 0x00FFFFFFu) / 16777216.0f; // [0, 1)
        };

        std::size_t index = 0;
        for (uint32_t iz = 0; iz < kGridDim; ++iz) {
            for (uint32_t iy = 0; iy < kGridDim; ++iy) {
                for (uint32_t ix = 0; ix < kGridDim; ++ix) {
                    // Seven randoms per instance, fixed order (must match the D3D12 twin).
                    const float scaleX = 0.36f + 0.16f * nextFloat();
                    const float scaleY = 0.36f + 0.16f * nextFloat();
                    const float scaleZ = 0.36f + 0.16f * nextFloat();
                    const float angleY = 6.28318530718f * nextFloat(); // 2*pi: random Y orientation
                    const float r = 0.25f + 0.75f * nextFloat();
                    const float g = 0.25f + 0.75f * nextFloat();
                    const float b = 0.25f + 0.75f * nextFloat();

                    const float tx = static_cast<float>(static_cast<int>(ix) - kGridCenter) * kGridSpacing;
                    const float ty = static_cast<float>(static_cast<int>(iy) - kGridCenter) * kGridSpacing;
                    const float tz = static_cast<float>(static_cast<int>(iz) - kGridCenter) * kGridSpacing;
                    instances[index++] = MakeInstance(tx, ty, tz, scaleX, scaleY, scaleZ, angleY, r, g, b);
                }
            }
        }
    }

    // =======================================================================
    // 1. Render pass with TWO attachments: color (swap chain) + depth (D32_FLOAT).
    //    Identical to depth_test / texture_sampling: 125 overlapping cubes need the depth test.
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

        // Attachment 1: the depth buffer.
        //   loadOp = CLEAR          -> writes the clear value 1.0 (farthest) into every texel first.
        //   storeOp = DONT_CARE     -> depth is only read/written inside this pass, never afterwards.
        //   initialLayout UNDEFINED -> contents from the previous frame are irrelevant (cleared).
        //   finalLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> the layout the image ends the pass in.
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
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // The subpass: one color target plus the depth-stencil attachment. Without
        // pDepthStencilAttachment the pass would silently ignore attachment 1.
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        // "external -> subpass 0" dependency covering color writes and depth tests.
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
    // 2. Color image views: one per swap chain image (see depth_test for why the demo makes its own).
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
    // 3. Depth buffer: VkImage (D32_FLOAT, DEVICE_LOCAL) + VkImageView (aspect = DEPTH).
    //    Same setup as depth_test (VK_FORMAT_D32_SFLOAT, not the D3D spelling D32_FLOAT).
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
    // 4. Framebuffers: one per swap chain image, each binding {color view, depth view}.
    //    The attachment order MUST match the render pass attachment indices (0 = color, 1 = depth).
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
    // 5. Cube geometry (shared by all instances): 8 VertexP (96 bytes) + 36 uint16 indices (72 bytes).
    //    Host-visible + coherent: the CPU writes once and the GPU reads them directly (D3D12: upload heap).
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
    // 6. Instance buffer: 125 x 80 bytes = 10,000 bytes in host-visible coherent memory, written
    //    ONCE. Vulkan has a step rate per vertex binding, so the cube vertices stay on binding 0
    //    (VK_VERTEX_INPUT_RATE_VERTEX) and this buffer is bound as binding 1
    //    (VK_VERTEX_INPUT_RATE_INSTANCE): the input assembler advances it by sizeof(InstanceData)
    //    after each instance (the 1:1 equivalent of D3D12 InstanceDataStepRate = 1).
    //    No per-frame upload, no per-instance draw call.
    // =======================================================================
    void CreateInstanceBuffer() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        common::InstanceData instances[kInstanceCount];
        GenerateInstances(instances);

        const VkDeviceSize bufferSize = sizeof(instances);
        void* mapped = nullptr;
        CreateHostBuffer(device, physical, bufferSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_instanceBuffer, m_instanceMemory, &mapped);
        std::memcpy(mapped, instances, bufferSize);
        vkUnmapMemory(device, m_instanceMemory);

        LOG_INFO("[Instancing] %u instances uploaded (%llu bytes, stride %zu, VK_VERTEX_INPUT_RATE_INSTANCE): "
                 "8-vertex cube + 36 indices -> one vkCmdDrawIndexed per frame",
                 kInstanceCount, static_cast<unsigned long long>(bufferSize),
                 sizeof(common::InstanceData));
    }

    // =======================================================================
    // 7. Pipeline layout (push constants) + VkPipeline (= PSO):
    //    two vertex bindings (binding 0 per-vertex VertexP stride 12, binding 1 per-instance
    //    InstanceData stride 80) and the same rasterizer/depth state as depth_test
    //    (BACK culling, CCW front, D32 LESS + depth write).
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

        // 7.1 Vertex input: the instancing part.
        //     binding 0 (per vertex, stride 12):  location 0 POSITION  R32G32B32_SFLOAT @ 0
        //     binding 1 (per instance, stride 80): location 1..4 INSTANCE0..3 R32G32B32A32_SFLOAT
        //                                          @ 0/16/32/48, location 5 COLOR R32G32B32A32_SFLOAT @ 64
        //     D3D12 counterpart: common::VertexPInstancingInputLayout() (slot 0 per-vertex POSITION,
        //     slot 1 per-instance INSTANCE0..3 + COLOR, InstanceDataStepRate = 1).
        const auto bindings = common::InstancingBindingDescriptions();
        const auto attributes = common::InstancingAttributes();
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size());
        vertexInput.pVertexBindingDescriptions = bindings.data();
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInput.pVertexAttributeDescriptions = attributes.data();

        // Triangle list: 36 indices = 12 triangles per cube, 125 instances.
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 7.2 Viewport with NEGATIVE height: the idiomatic Vulkan Y flip (D3D clip space is Y up,
        //     Vulkan NDC is Y down). Keeping it negative makes the picture match D3D12 pixel for pixel.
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

        // 7.3 Rasterization: same measured winding rule as depth_test.
        //     Faces are CCW when seen from outside; the negative-height viewport cancels Vulkan's
        //     Y-down NDC so the rasterizer judges the same un-mirrored winding as D3D12
        //     (FrontCounterClockwise = TRUE):
        //         frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE + cullMode = VK_CULL_MODE_BACK_BIT.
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

        // 7.4 Depth/stencil: test ON, write ON, LESS comparison, no stencil (same as depth_test).
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;

        // 7.5 Blending: none, the opaque cubes overwrite the color target.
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

        // 7.6 Pipeline layout = D3D12 root signature: NO descriptor sets (instance data arrives
        //     through the input assembler, not descriptors) + one push constant range covering
        //     Scene { viewProj, fieldRotation } (b0): 128 bytes, read by the vertex shader only.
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

        // 7.7 Assemble VkPipeline (= PSO) against our two-attachment render pass (D32_FLOAT depth).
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