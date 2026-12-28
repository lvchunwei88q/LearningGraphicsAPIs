// ---------------------------------------------------------------------------
// [Blending + MSAA] Vulkan 资源 —— 创建与一次性设置
//
// 与 source/blending_msaa/d3d12/BlendingMsaaResources.h 对应：相同场景、相机、
// 着色器对（shaders/blending_msaa.hlsl）、PSO 固定功能状态和数值。
//
// 场景（固定相机，同 depth_test：LookAt({2.6, 2.0, 3.4}) -> 原点，FOV 0.9）：
//   * OPAQUE      ：depth_test 立方体，缩放到 0.9 并绕 Y + X 旋转，alpha = 1.0，
//                   背面剔除，深度测试 LESS + 深度写入开启，混合关闭。
//   * TRANSPARENT ：5 个半透明四边形（RGBA，alpha 0.45），垂直于视线方向（billboard）
//                   放在递增的视深度上，按远 -> 近存储并绘制：
//                     Q0 深度 5.2（在立方体后面，被立方体深度遮挡），
//                     Q1 3.0、Q2 2.6、Q3 2.2、Q4 1.8（在立方体前方，覆盖其角点）。
//                   透明管线：混合 SRC_ALPHA / INV_SRC_ALPHA + ADD（颜色和 alpha），
//                   深度测试 LESS，深度写入关闭，剔除关闭。
//
// Vulkan 上的 MSAA：多重采样图像 + 单采样目标
// ----------------------------------------------------------------------
// swap chain 图像总是单采样。因此 4x MSAA 颜色 + 深度目标是普通 device-local
// VkImage，samples = VK_SAMPLE_COUNT_4_BIT，由 demo 自己的 render pass 渲染
// （颜色附件 0 = 4x RGBA8，深度附件 1 = 4x D32_SFLOAT），正如 D3D12 渲染到单独的
// SampleDesc{4,0} 纹理。随后 4 个采样必须变成每像素一个采样（resolve）。
//
// 选择的路径：vkCmdResolveImage 到中间单采样图像，再用全屏 POINT pass 送往 swap chain。
//   为什么不用另外两种方案：
//   1) 在 render pass 内 resolve（pResolveAttachments -> swap chain 图像视图）。这是
//      最干净的 Vulkan 做法（一个 pass、vkCmdEndRenderPass 时隐式 resolve、swap chain 图像
//      处于 COLOR_ATTACHMENT 布局），但需要 swap chain 的 VkImageView，而 vk::Context
//      将其设为私有（只暴露 Framebuffer(imageIndex) 和 RenderPass()）。
//   2) vkCmdResolveImage 直接写入 swap chain 图像。需要 swap chain 图像以
//      VK_IMAGE_USAGE_TRANSFER_DST_BIT 创建并能访问 VkImage 句柄；vk::Context 创建 swap chain
//      时只带 COLOR_ATTACHMENT | TRANSFER_SRC（TRANSFER_SRC 用于 --screenshot）。
//      修改 vk::Context 的 imageUsage 属于共享基础改动，这里不做。
//   因此 resolve 写入单采样 RGBA8「resolved」图像（TRANSFER_DST | SAMPLED），
//   全屏三角形用 POINT 采样器把它 1:1 采样到 swap chain。present pass 复用
//   render_to_texture_present.{vs,ps}.spv（SV_VertexID 三角形，采样器在 set 0 binding 1），
//   正如 compute_shader 和 render_to_texture。D3D12 不需要这些，因为其 ResolveSubresource
//   可以直接写后台缓冲（RESOLVE_DEST 状态）。
//
// Vulkan 每帧屏障（括号内为 D3D12 孪生实现）：
//   MSAA 颜色   COLOR_ATTACHMENT_OPTIMAL（render pass 清屏 + 绘制）
//                --BARRIER 1--> TRANSFER_SRC_OPTIMAL          (D3D12: RENDER_TARGET  -> RESOLVE_SOURCE)
//                vkCmdResolveImage 写入 resolved 图像
//                --BARRIER 3--> COLOR_ATTACHMENT_OPTIMAL      (D3D12: RESOLVE_SOURCE -> RENDER_TARGET)
//   resolved     TRANSFER_DST_OPTIMAL（Init 设置一次 / 上一帧 BARRIER 4 返回）
//                --(resolve 写入)--
//                --BARRIER 2--> SHADER_READ_ONLY_OPTIMAL      (present pass 采样它)
//                present pass（全屏三角形 -> swap chain 图像，布局由 vk::Context 处理）
//                --BARRIER 4--> TRANSFER_DST_OPTIMAL          (为下一帧 resolve 准备)
//   MSAA 深度   留在 render pass 内（loadOp CLEAR、storeOp DONT_CARE、initialLayout
//                UNDEFINED、finalLayout DEPTH_STENCIL_ATTACHMENT_OPTIMAL）-> 无逐帧屏障，
//                同 D3D12 的纯 DEPTH_WRITE 深度目标。
//   swap chain  无手动屏障：vk::Context 的 render pass 在进入时把获取的图像从
//                UNDEFINED 转到 COLOR_ATTACHMENT_OPTIMAL，退出时转到 PRESENT_SRC_KHR，
//                vk::Context::EndFrame 在 pass 后录制 --screenshot 拷贝（TRANSFER_SRC）。
//
// Resize：vk::Context 目前没有 swap chain 重建路径（固定尺寸窗口；OUT_OF_DATE 时
// BeginFrame 返回 frame.cmd == NULL 并跳过该帧），因此 MSAA 颜色、深度和 resolved 图像只在
// Init 中按 m_context->Extent() 创建一次，resize 不重建——与 D3D12 孪生实现及仓库中
// 所有其他 Vulkan demo 有相同限制。把它们与 swap chain 一起重建是 resize_swapchain_rebuild 的主题。
//
// 本 demo 的 D3D12 <-> Vulkan 对应：
//   MSAA 颜色纹理 SampleDesc{4,0}，RTV TEXTURE2DMS        <-> VkImage samples=4，COLOR_ATTACHMENT_BIT | TRANSFER_SRC_BIT，视图 = 颜色附件
//   MSAA 深度纹理 SampleDesc{4,0}，DSV TEXTURE2DMS        <-> VkImage samples=4，DEPTH_STENCIL_ATTACHMENT_BIT，D32_SFLOAT
//   MSAA 颜色/深度由 Clear*View 清屏                      <-> render pass 中附件 loadOp = CLEAR（+ VkClearValue）
//   PSO SampleDesc {4,0} + MultisampleEnable               <-> VkPipelineMultisampleStateCreateInfo rasterizationSamples = 4
//   BlendState SRC_ALPHA / INV_SRC_ALPHA，ADD，写 RGBA      <-> VkPipelineColorBlendAttachmentState（相同因子，掩码 RGBA）
//   DepthStencilState 不透明：write ALL / LESS             <-> 不透明管线：depthWriteEnable = TRUE，比较 LESS
//   DepthStencilState 透明：write ZERO / LESS              <-> 透明管线：depthWriteEnable = FALSE，比较 LESS
//   后台缓冲 PSO SampleDesc {1,0}（无此 PSO）              <-> present 管线 rasterizationSamples = 1
//   根签名：b0 16 个 DWORD                                 <-> 管线布局：0 个 set + VkPushConstantRange{VERTEX,0,64}
//   ResolveSubresource(backBuffer, msaaColor, RGBA8_UNORM) <-> vkCmdResolveImage(msaaColor -> resolved RGBA8) + 全屏 POINT present
//   AlphaToCoverageEnable = FALSE                          <-> alphaToCoverageEnable = VK_FALSE，alphaToOneEnable = VK_FALSE
// ---------------------------------------------------------------------------
//   ResolveSubresource(backBuffer, msaaColor, RGBA8_UNORM)     <-> vkCmdResolveImage(msaaColor -> resolved RGBA8) + fullscreen POINT present
//   AlphaToCoverageEnable = FALSE                               <-> alphaToCoverageEnable = VK_FALSE, alphaToOneEnable = VK_FALSE
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include "VkContext.h"

#include <array>
#include <cfloat>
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

// --- 顶点设置与 BlendingMsaaDemo.h 每帧矩阵共用的相机 ---
// 数值与 D3D12 孪生实现相同；只是顶点中的立方体缩小到 0.9。
inline common::float3 CameraEye() { return {2.6f, 2.0f, 3.4f}; }
inline common::float3 CameraTarget() { return {0.0f, 0.0f, 0.0f}; }
inline common::float3 CameraUp() { return {0.0f, 1.0f, 0.0f}; }
inline common::float4x4 CameraView() {
    return common::LookAt(CameraEye(), CameraTarget(), CameraUp());
}
inline common::float4x4 CameraProjection(float aspect) {
    return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
}

// 匹配 shaders/blending_msaa.hlsl 中的 TransformData（b0：float4x4 mvp = 64 字节）。
// 作为 push constant 推送而非 D3D12 的根常量；64 字节是 demo 计算的
// common::float4x4 的逐位拷贝。
struct TransformData {
    common::float4x4 mvp;
};
static_assert(sizeof(TransformData) == 64, "push constant block must match shader b0 (float4x4 mvp = 64 bytes)");

class BlendingMsaaResources {
public:
    // 4x MSAA，匹配两个 MSAA 管线的 rasterizationSamples 和 RTV/DSV 采样数。
    static constexpr uint32_t kSampleCount = 4;
    static constexpr VkSampleCountFlagBits kSampleCountFlag = VK_SAMPLE_COUNT_4_BIT; // D3D12: SampleDesc{4,0}
    // MSAA 颜色格式 == resolved 格式 == R8G8B8A8_UNORM（同 D3D12 kMsaaColorFormat）；
    // present 管线把它作为 RGBA8 采样，写入 B8G8R8A8_UNORM swap chain。
    static constexpr VkFormat kMsaaColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
    static constexpr uint32_t kCubeIndexCount = 36;  // 6 faces * 2 triangles * 3 indices
    static constexpr uint32_t kQuadVertexCount = 30; // 5 quads * 6 vertices (no index buffer)

    void Init(vk::Context& context) {
        m_context = &context;
        CreateSampleTargets();
        CreateOffscreenRenderPass();
        CreateOffscreenFramebuffer();
        CreateGeometryBuffers();
        CreateSamplerAndDescriptor();
        CreatePipelines();
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；按创建相反顺序销毁所有内容。
    void Shutdown() {
        VkDevice device = m_context->Device();

        vkDestroyPipeline(device, m_presentPipeline, nullptr);
        vkDestroyPipeline(device, m_transparentPipeline, nullptr);
        vkDestroyPipeline(device, m_opaquePipeline, nullptr);
        vkDestroyPipelineLayout(device, m_presentPipelineLayout, nullptr);
        vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);

        vkDestroyDescriptorPool(device, m_presentDescriptorPool, nullptr);
        vkDestroyDescriptorSetLayout(device, m_presentSetLayout, nullptr);
        vkDestroySampler(device, m_sampler, nullptr);

        vkDestroyBuffer(device, m_quadVertexBuffer, nullptr);
        vkFreeMemory(device, m_quadVertexMemory, nullptr);
        vkDestroyBuffer(device, m_indexBuffer, nullptr);
        vkFreeMemory(device, m_indexMemory, nullptr);
        vkDestroyBuffer(device, m_cubeVertexBuffer, nullptr);
        vkFreeMemory(device, m_cubeVertexMemory, nullptr);

        vkDestroyFramebuffer(device, m_offscreenFramebuffer, nullptr);
        vkDestroyImageView(device, m_resolvedSampledView, nullptr);
        vkDestroyImageView(device, m_msaaDepthView, nullptr);
        vkDestroyImageView(device, m_msaaColorView, nullptr);
        vkDestroyImage(device, m_resolvedImage, nullptr);
        vkFreeMemory(device, m_resolvedMemory, nullptr);
        vkDestroyImage(device, m_msaaDepthImage, nullptr);
        vkFreeMemory(device, m_msaaDepthMemory, nullptr);
        vkDestroyImage(device, m_msaaColorImage, nullptr);
        vkFreeMemory(device, m_msaaColorMemory, nullptr);
        vkDestroyRenderPass(device, m_renderPass, nullptr);

        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_presentVsBytecode.clear();
        m_presentPsBytecode.clear();
        m_context = nullptr;
    }

    // ---- BlendingMsaaDemo.h 使用的访问器 ----
    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer OffscreenFramebuffer() const { return m_offscreenFramebuffer; }

    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    VkPipeline OpaquePipeline() const { return m_opaquePipeline; }
    VkPipeline TransparentPipeline() const { return m_transparentPipeline; }

    VkPipelineLayout PresentPipelineLayout() const { return m_presentPipelineLayout; }
    VkPipeline PresentPipeline() const { return m_presentPipeline; }
    VkDescriptorSet PresentDescriptorSet() const { return m_presentDescriptorSet; }

    VkBuffer CubeVertexBuffer() const { return m_cubeVertexBuffer; }
    VkBuffer CubeIndexBuffer() const { return m_indexBuffer; }
    VkBuffer QuadVertexBuffer() const { return m_quadVertexBuffer; }

    VkImage MsaaColorImage() const { return m_msaaColorImage; }
    VkImage ResolvedImage() const { return m_resolvedImage; }

    // BARRIER 1 / BARRIER 3：在 render pass 附件布局与 resolve 源布局之间
    // 转换 4x MSAA 颜色图像。
    void RecordMsaaColorBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                                VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_msaaColorImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

    // BARRIER 2 / BARRIER 4：在 resolve 目标布局与 present pass 读取所需的
    // 采样图像布局之间转换单采样 resolved 图像。
    void RecordResolvedBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                               VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                               VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_resolvedImage, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    }

private:
    // =======================================================================
    // 几何——常量与 source/blending_msaa/d3d12/BlendingMsaaResources.h 完全一致。
    // =======================================================================
    // 不透明立方体：与 depth_test 完全相同的立方体（相同角点、颜色和 36 个 CCW 索引），
    // 只缩放到半边长 0.9，使周围透明四边形仍在视野内。
    static constexpr common::VertexPCA kCubeVertices[8] = {
        {{-0.9f, -0.9f, -0.9f}, {0.25f, 0.25f, 0.25f, 1.0f}}, // 0: back-bottom-left
        {{ 0.9f, -0.9f, -0.9f}, {1.00f, 0.25f, 0.25f, 1.0f}}, // 1: back-bottom-right
        {{ 0.9f,  0.9f, -0.9f}, {1.00f, 1.00f, 0.25f, 1.0f}}, // 2: back-top-right
        {{-0.9f,  0.9f, -0.9f}, {0.25f, 1.00f, 0.25f, 1.0f}}, // 3: back-top-left
        {{-0.9f, -0.9f,  0.9f}, {0.25f, 0.25f, 1.00f, 1.0f}}, // 4: front-bottom-left
        {{ 0.9f, -0.9f,  0.9f}, {1.00f, 0.25f, 1.00f, 1.0f}}, // 5: front-bottom-right
        {{ 0.9f,  0.9f,  0.9f}, {1.00f, 1.00f, 1.00f, 1.0f}}, // 6: front-top-right
        {{-0.9f,  0.9f,  0.9f}, {0.25f, 1.00f, 1.00f, 1.0f}}, // 7: front-top-left
    };

    // 与 depth_test 相同的 36 个 uint16 索引：从外侧看 CCW；frontFace COUNTER_CLOCKWISE。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // 一个透明四边形，在 VIEW 空间中描述（完整说明见 D3D12 孪生实现）。
    struct QuadSpec {
        float depth;
        float offsetX;
        float offsetY;
        float halfW;
        float halfH;
        float rotation;
        float color[4];
    };

    // 固定顺序 FAR -> NEAR；必须与 D3D12 孪生实现逐值一致。
    static constexpr QuadSpec kQuads[5] = {
        {5.2f,  0.000f,  0.000f, 1.400f, 0.980f,  0.15f, {0.65f, 0.30f, 0.95f, 0.45f}}, // Q0 violet, behind cube
        {3.0f,  0.564f,  0.242f, 0.423f, 0.274f,  0.25f, {1.00f, 0.28f, 0.22f, 0.45f}}, // Q1 red,    cube upper-right
        {2.6f,  0.000f,  0.192f, 0.366f, 0.237f, -0.35f, {0.22f, 0.95f, 0.35f, 0.45f}}, // Q2 green,  cube top-center
        {2.2f,  0.310f, -0.177f, 0.325f, 0.207f,  0.40f, {0.28f, 0.46f, 1.00f, 0.45f}}, // Q3 blue,   cube lower-right
        {1.8f, -0.230f, -0.145f, 0.271f, 0.174f, -0.18f, {1.00f, 0.82f, 0.26f, 0.45f}}, // Q4 amber,  cube lower-left
    };

    // 在 WORLD 空间构建 5 个四边形（每个 2 个三角形 = 6 个顶点），垂直于相机
    // 前向轴；数学与 D3D12 孪生实现完全一致，使两个后端上传逐位相同的
    // VertexPCA 数据。
    static std::array<common::VertexPCA, kQuadVertexCount> BuildQuadVertices() {
        const common::float3 eye = CameraEye();
        const common::float3 forward = common::Normalize(CameraTarget() - eye);
        const common::float3 right = common::Normalize(common::Cross(forward, CameraUp()));
        const common::float3 up = common::Cross(right, forward);

        static constexpr float kCornerLocal[6][2] = {
            {-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f},
            {-1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f},
        };

        std::array<common::VertexPCA, kQuadVertexCount> vertices{};
        for (int q = 0; q < 5; ++q) {
            const QuadSpec& spec = kQuads[q];
            const common::float3 center = eye + forward * spec.depth +
                                          right * spec.offsetX + up * spec.offsetY;
            const float c = std::cos(spec.rotation);
            const float s = std::sin(spec.rotation);
            for (int v = 0; v < 6; ++v) {
                const float dx = kCornerLocal[v][0] * spec.halfW;
                const float dy = kCornerLocal[v][1] * spec.halfH;
                const float rx = c * dx - s * dy;
                const float ry = s * dx + c * dy;
                const common::float3 world = center + right * rx + up * ry;
                common::VertexPCA& out = vertices[static_cast<std::size_t>(q * 6 + v)];
                out.position[0] = world.x;
                out.position[1] = world.y;
                out.position[2] = world.z;
                out.color[0] = spec.color[0];
                out.color[1] = spec.color[1];
                out.color[2] = spec.color[2];
                out.color[3] = spec.color[3];
            }
        }
        return vertices;
    }

    // =======================================================================
    // 1. 4x MSAA 颜色 + 深度目标、单采样 resolved 图像，以及一次性布局转换
    //    （D3D12 直接在 RENDER_TARGET / DEPTH_WRITE 状态创建资源并解析到后台缓冲；
    //    Vulkan 图像总是从 UNDEFINED 开始）。
    // =======================================================================
    void CreateSampleTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- 4x MSAA 颜色图像：R8G8B8A8_UNORM，samples = 4，COLOR_ATTACHMENT | TRANSFER_SRC ---
        // 它在 render pass 内写入（COLOR_ATTACHMENT_BIT），并被 vkCmdResolveImage 作为
        // resolve 源读取（TRANSFER_SRC_BIT + VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL）。缺少
        // TRANSFER_SRC_BIT 会让 validation 同时标记进入 TRANSFER_SRC_OPTIMAL 的屏障
        // （VUID-VkImageMemoryBarrier-oldLayout-01212）和 vkCmdResolveImage 本身
        // （VUID-vkCmdResolveImage-srcImage-06762）。它从不被采样：present pass 采样的是
        // 单采样 resolved 图像（SAMPLED_BIT 在那里）。
        VkImageCreateInfo colorInfo{};
        colorInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        colorInfo.imageType = VK_IMAGE_TYPE_2D;
        colorInfo.format = kMsaaColorFormat;
        colorInfo.extent = {extent.width, extent.height, 1};
        colorInfo.mipLevels = 1;
        colorInfo.arrayLayers = 1;
        colorInfo.samples = kSampleCountFlag; // D3D12: SampleDesc {4, 0}
        colorInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        colorInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        colorInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        colorInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &colorInfo, nullptr, &m_msaaColorImage));

        VkMemoryRequirements colorReq{};
        vkGetImageMemoryRequirements(device, m_msaaColorImage, &colorReq);
        VkMemoryAllocateInfo colorAlloc{};
        colorAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        colorAlloc.allocationSize = colorReq.size;
        colorAlloc.memoryTypeIndex = FindMemoryType(physical, colorReq.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &colorAlloc, nullptr, &m_msaaColorMemory));
        VK_CHECK(vkBindImageMemory(device, m_msaaColorImage, m_msaaColorMemory, 0));

        VkImageViewCreateInfo colorViewInfo{};
        colorViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        colorViewInfo.image = m_msaaColorImage;
        colorViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        colorViewInfo.format = kMsaaColorFormat;
        colorViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        colorViewInfo.subresourceRange.levelCount = 1;
        colorViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &colorViewInfo, nullptr, &m_msaaColorView));

        // --- 4x MSAA 深度图像：D32_SFLOAT，samples = 4 ---
        // 深度附件的采样数必须等于颜色附件（都为 4x），且它在 render pass 外从不使用
        // -> loadOp CLEAR、storeOp DONT_CARE，无逐帧屏障（D3D12：整个生命周期 DEPTH_WRITE）。
        // barrier (D3D12: DEPTH_WRITE for its whole life).
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = kDepthFormat;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = kSampleCountFlag;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depthInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthInfo, nullptr, &m_msaaDepthImage));

        VkMemoryRequirements depthReq{};
        vkGetImageMemoryRequirements(device, m_msaaDepthImage, &depthReq);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthReq.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthReq.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_msaaDepthMemory));
        VK_CHECK(vkBindImageMemory(device, m_msaaDepthImage, m_msaaDepthMemory, 0));

        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = m_msaaDepthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = kDepthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &depthViewInfo, nullptr, &m_msaaDepthView));

        // --- 单采样 RESOLVED 图像：R8G8B8A8_UNORM，TRANSFER_DST | SAMPLED ---
        // vkCmdResolveImage 写入它（目标），present 管线采样它（POINT，1:1）。
        VkImageCreateInfo resolvedInfo{};
        resolvedInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        resolvedInfo.imageType = VK_IMAGE_TYPE_2D;
        resolvedInfo.format = kMsaaColorFormat;
        resolvedInfo.extent = {extent.width, extent.height, 1};
        resolvedInfo.mipLevels = 1;
        resolvedInfo.arrayLayers = 1;
        resolvedInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        resolvedInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        resolvedInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        resolvedInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        resolvedInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &resolvedInfo, nullptr, &m_resolvedImage));

        VkMemoryRequirements resolvedReq{};
        vkGetImageMemoryRequirements(device, m_resolvedImage, &resolvedReq);
        VkMemoryAllocateInfo resolvedAlloc{};
        resolvedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        resolvedAlloc.allocationSize = resolvedReq.size;
        resolvedAlloc.memoryTypeIndex = FindMemoryType(physical, resolvedReq.memoryTypeBits,
                                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &resolvedAlloc, nullptr, &m_resolvedMemory));
        VK_CHECK(vkBindImageMemory(device, m_resolvedImage, m_resolvedMemory, 0));

        VkImageViewCreateInfo resolvedViewInfo{};
        resolvedViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        resolvedViewInfo.image = m_resolvedImage;
        resolvedViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        resolvedViewInfo.format = kMsaaColorFormat;
        resolvedViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        resolvedViewInfo.subresourceRange.levelCount = 1;
        resolvedViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &resolvedViewInfo, nullptr, &m_resolvedSampledView));

        // --- 一次性转换：UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL（MSAA 颜色）以及
        //     UNDEFINED -> TRANSFER_DST_OPTIMAL（resolved 图像）---
        // D3D12 直接在 D3D12_RESOURCE_STATE_RENDER_TARGET 创建 m_msaaColor；Vulkan 图像
        // 总是从 UNDEFINED 开始，因此 render pass 声明的 initialLayout 必须先用显式屏障
        // 到达一次。resolved 图像在这里一次性设为「resolve 目标」布局；之后每个周期
        // 通过 demo 中的 BARRIER 2 和 BARRIER 4 闭环。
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

        RecordImageBarrier(initCmd, m_msaaColorImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        RecordImageBarrier(initCmd, m_resolvedImage,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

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

        LOG_INFO("[MSAA] %ux%u targets: color RGBA8_UNORM %ux (VkImage COLOR_ATTACHMENT|TRANSFER_SRC) + depth D32_FLOAT %ux (DEPTH_STENCIL_ATTACHMENT), initial -> COLOR_ATTACHMENT_OPTIMAL; single-sampled resolved RGBA8 (TRANSFER_DST|SAMPLED) initial -> TRANSFER_DST_OPTIMAL; resolve via vkCmdResolveImage + fullscreen POINT present (swap chain stays single-sampled COLOR_ATTACHMENT)",
                 extent.width, extent.height, kSampleCount, kSampleCount);
    }

    // =======================================================================
    // 2. 离屏 render pass：2 个附件，1 个 subpass
    //      附件 0：4x MSAA 颜色（loadOp CLEAR，storeOp STORE，进出都是 COLOR_ATTACHMENT_OPTIMAL）
    //      附件 1：4x 深度（loadOp CLEAR，storeOp DONT_CARE，UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL）
    //    D3D12 没有 render pass 对象：OMSetRenderTargets + ClearRenderTargetView/ClearDepthStencilView
    //    + PSO 的 RTVFormats/DSVFormat/SampleDesc 描述相同内容。
    // =======================================================================
    void CreateOffscreenRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = kMsaaColorFormat;
        color.samples = kSampleCountFlag;                 // 4x MSAA color attachment
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;       // ClearRenderTargetView(kClearColor)
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;     // keep it for vkCmdResolveImage after the pass
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = kSampleCountFlag;                 // must equal the color attachment's sample count
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;       // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; // depth is never read after the pass
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // contents discarded by the clear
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

        // 与 render_to_texture / depth_test vulkan 相同的双依赖对：pass 等待
        // 颜色 + 早期深度写入；pass 后所有颜色/深度写入对 resolve（TRANSFER）和下一帧的
        // COLOR_ATTACHMENT_OUTPUT 写入可见，随后 BlendingMsaaDemo.h 中的手动屏障负责转换。
        // manual barriers in BlendingMsaaDemo.h then transition.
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
        dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT |
                                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT |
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
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_renderPass));
    }

    // =======================================================================
    // 3. 一个离屏 framebuffer（MSAA 颜色视图 + MSAA 深度视图）。与 present pass 不同，
    //    这里只有一个 framebuffer（不是每张 swap chain 图像一个），因为目标不是 swap chain 图像。
    //    D3D12：OM 渲染目标通过 OMSetRenderTargets 每次绘制绑定。
    // =======================================================================
    void CreateOffscreenFramebuffer() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();
        const VkImageView attachments[2] = {m_msaaColorView, m_msaaDepthView};

        VkFramebufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = m_renderPass;
        info.attachmentCount = 2;
        info.pAttachments = attachments;
        info.width = extent.width;
        info.height = extent.height;
        info.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &info, nullptr, &m_offscreenFramebuffer));
    }

    // =======================================================================
    // 4. 几何缓冲（host-visible + coherent，CPU 写一次，GPU 直接读）：
    //    立方体顶点 8 x VertexPCA（224 B），立方体索引 36 x uint16（72 B），
    //    四边形顶点 30 x VertexPCA（840 B，世界空间，远 -> 近）。
    // =======================================================================
    void CreateGeometryBuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        void* cubeMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_cubeVertexBuffer, m_cubeVertexMemory, &cubeMapped);
        std::memcpy(cubeMapped, kCubeVertices, sizeof(kCubeVertices));
        vkUnmapMemory(device, m_cubeVertexMemory);

        void* indexMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(kCubeIndices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &indexMapped);
        std::memcpy(indexMapped, kCubeIndices, sizeof(kCubeIndices));
        vkUnmapMemory(device, m_indexMemory);

        const std::array<common::VertexPCA, kQuadVertexCount> quadVertices = BuildQuadVertices();
        void* quadMapped = nullptr;
        CreateHostBuffer(device, physical, sizeof(quadVertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_quadVertexBuffer, m_quadVertexMemory, &quadMapped);
        std::memcpy(quadMapped, quadVertices.data(), sizeof(quadVertices));
        vkUnmapMemory(device, m_quadVertexMemory);

        LOG_INFO("[Blending] geometry: opaque cube 8 vertices + %u indices (half-extent 0.9, alpha 1.0); transparent %u world-space quad vertices (5 quads, alpha 0.45, fixed far->near order: depths 5.2, 3.0, 2.6, 2.2, 1.8)",
                 kCubeIndexCount, kQuadVertexCount);
    }

    // =======================================================================
    // 5. Present 采样器（POINT + CLAMP）及其描述符集（set 0：binding 0 SAMPLED_IMAGE =
    //    resolved 图像，binding 1 SAMPLER），同 render_to_texture / compute_shader 的 present
    //    资源。MSAA 管线完全不用描述符（只用 push constants），因此 demo 只有这一个描述符集。
    // =======================================================================
    // =======================================================================
    void CreateSamplerAndDescriptor() {
        VkDevice device = m_context->Device();

        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.magFilter = VK_FILTER_NEAREST;
        samplerInfo.minFilter = VK_FILTER_NEAREST;
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerInfo.mipLodBias = 0.0f;
        samplerInfo.anisotropyEnable = VK_FALSE;
        samplerInfo.maxAnisotropy = 1.0f;
        samplerInfo.compareEnable = VK_FALSE;
        samplerInfo.compareOp = VK_COMPARE_OP_NEVER;
        samplerInfo.minLod = 0.0f;
        samplerInfo.maxLod = FLT_MAX;
        samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        samplerInfo.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &samplerInfo, nullptr, &m_sampler));

        // 描述符集布局：set 0，binding 0 SAMPLED_IMAGE（HLSL 中的 t0），binding 1 SAMPLER（s0）。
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

        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = m_presentDescriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &m_presentSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &allocInfo, &m_presentDescriptorSet));

        VkDescriptorImageInfo imageInfos[2]{};
        imageInfos[0].sampler = VK_NULL_HANDLE;
        imageInfos[0].imageView = m_resolvedSampledView;
        imageInfos[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        imageInfos[1].sampler = m_sampler;
        imageInfos[1].imageView = VK_NULL_HANDLE;
        imageInfos[1].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = m_presentDescriptorSet;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = &imageInfos[0];
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = m_presentDescriptorSet;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = &imageInfos[1];
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    }

    // =======================================================================
    // 6. 管线：同一对着色器创建两个 MSAA 图形管线 + 一个 present 管线。
    //
    //    OPAQUE 管线（D3D12 PSO：BlendEnable FALSE，DepthWriteMask ALL，CullMode BACK）
    //      关闭混合，深度测试 LESS + 开启深度写入，cullMode BACK，frontFace COUNTER_CLOCKWISE
    //    TRANSPARENT 管线（D3D12 PSO：BlendEnable TRUE SRC_ALPHA/INV_SRC_ALPHA + ADD，深度写入 ZERO，CullMode NONE）
    //      开启混合（颜色和 alpha），深度测试 LESS + 关闭深度写入，cullMode NONE
    //    两者：rasterizationSamples = 4，alphaToCoverageEnable = FALSE，alphaToOneEnable = FALSE，
    //          VertexPCA 输入（POSITION float3 + COLOR float4），renderPass = 4x MSAA render pass。
    //
    //    两者的管线布局：0 个描述符集，一个 VkPushConstantRange { VERTEX, 0, 64 }。
    //    （D3D12：只含一个 b0 32 位常量参数、VERTEX 可见性的根签名。）
    //
    //    PRESENT 管线（复用 render_to_texture_present.{vs,ps}.spv）：无顶点输入，cull NONE，
    //    关闭深度测试/写入，关闭混合，rasterizationSamples = 1，布局 = present set 0 SAMPLED_IMAGE
    //    + SAMPLER，renderPass = vk::Context 的 swap-chain render pass。
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.vs.spv");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.ps.spv");
        VkShaderModule vsModule = MakeShaderModule(device, m_vsBytecode);
        VkShaderModule psModule = MakeShaderModule(device, m_psBytecode);

        // ---- MSAA 管线布局：0 个描述符集 + 1 个 push constant range（64 B，VERTEX）----
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT; // only the VS reads mvp, same as D3D12 visibility VERTEX
        pushRange.offset = 0;
        pushRange.size = sizeof(TransformData);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 0;
        layoutInfo.pSetLayouts = nullptr;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // ---- 顶点输入：binding 0，VertexPCA 步长 28，属性来自 common/Vertex.h ----
        const VkVertexInputBindingDescription binding = common::VertexBindingDescription(sizeof(common::VertexPCA));
        const std::array<VkVertexInputAttributeDescription, 2> attributes = common::VertexPCAAttributes();
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
        vertexInput.pVertexAttributeDescriptions = attributes.data();

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 负高度视口：Vulkan framebuffer 原点与 D3D12 一样在左上角，但裁剪空间
        // Y 轴翻转；负高度把裁剪空间 +Y 映射到屏幕下方，因此立方体和四边形
        // 的朝向与 D3D12 孪生实现相同（与本仓库每个 Vulkan demo 约定一致）。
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
        multisample.rasterizationSamples = kSampleCountFlag; // 4x MSAA (D3D12: SampleDesc{4,0} + MultisampleEnable)
        multisample.sampleShadingEnable = VK_FALSE;          // PS runs once per pixel, not per sample
        multisample.alphaToCoverageEnable = VK_FALSE;        // D3D12: BlendState.AlphaToCoverageEnable = FALSE
        multisample.alphaToOneEnable = VK_FALSE;

        const VkColorComponentFlags kWriteRgba = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        VkPipelineColorBlendAttachmentState blendOpaque{};
        blendOpaque.blendEnable = VK_FALSE; // writes the cube color unchanged
        blendOpaque.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blendOpaque.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        blendOpaque.colorBlendOp = VK_BLEND_OP_ADD;
        blendOpaque.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blendOpaque.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        blendOpaque.alphaBlendOp = VK_BLEND_OP_ADD;
        blendOpaque.colorWriteMask = kWriteRgba;

        VkPipelineColorBlendAttachmentState blendTransparent = blendOpaque;
        blendTransparent.blendEnable = VK_TRUE; // alpha blending ON (D3D12: BlendEnable = TRUE)
        blendTransparent.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blendTransparent.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blendTransparent.colorBlendOp = VK_BLEND_OP_ADD;
        // Alpha 通道遵循同一方程（匹配 D3D12 SrcBlendAlpha/DestBlendAlpha）。
        blendTransparent.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blendTransparent.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blendTransparent.alphaBlendOp = VK_BLEND_OP_ADD;
        blendTransparent.colorWriteMask = kWriteRgba;

        // 两个 MSAA 管线共享的图形状态；只有混合 / 深度写入 / 剔除不同。
        auto createMsaaPipeline = [&](const VkPipelineColorBlendAttachmentState& blend, VkCullModeFlags cullMode,
                                      VkBool32 depthWriteEnable) {
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = cullMode; // BACK for opaque, NONE for transparent (D3D12 CullMode BACK / NONE)
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; // D3D12: FrontCounterClockwise = TRUE
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_TRUE;             // both passes test depth LESS
            depthStencil.depthWriteEnable = depthWriteEnable;   // opaque ON (ALL), transparent OFF (ZERO)
            depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;   // D3D12: D3D12_COMPARISON_FUNC_LESS
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

            VkPipelineColorBlendStateCreateInfo colorBlend{};
            colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            colorBlend.logicOpEnable = VK_FALSE;
            colorBlend.attachmentCount = 1;
            colorBlend.pAttachments = &blend;

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vsModule;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = psModule;
            stages[1].pName = "main";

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
            info.pColorBlendState = &colorBlend;
            info.layout = m_pipelineLayout;
            info.renderPass = m_renderPass; // the 4x MSAA offscreen render pass
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;

            VkPipeline pipeline = VK_NULL_HANDLE;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
            return pipeline;
        };

        m_opaquePipeline = createMsaaPipeline(blendOpaque, VK_CULL_MODE_BACK_BIT, VK_TRUE);
        m_transparentPipeline = createMsaaPipeline(blendTransparent, VK_CULL_MODE_NONE, VK_FALSE);

        vkDestroyShaderModule(device, psModule, nullptr);
        vkDestroyShaderModule(device, vsModule, nullptr);

        // ---- Present 管线布局：1 个 set = m_presentSetLayout，无 push constants ----
        VkPipelineLayoutCreateInfo presentLayoutInfo{};
        presentLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        presentLayoutInfo.setLayoutCount = 1;
        presentLayoutInfo.pSetLayouts = &m_presentSetLayout;
        presentLayoutInfo.pushConstantRangeCount = 0;
        VK_CHECK(vkCreatePipelineLayout(device, &presentLayoutInfo, nullptr, &m_presentPipelineLayout));

        // ---- Present 管线：复用 render_to_texture_present.{vs,ps}.spv，全屏三角形 ----
        m_presentVsBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.spv");
        m_presentPsBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.spv");
        VkShaderModule presentVs = MakeShaderModule(device, m_presentVsBytecode);
        VkShaderModule presentPs = MakeShaderModule(device, m_presentPsBytecode);

        VkPipelineVertexInputStateCreateInfo presentVertexInput{};
        presentVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        presentVertexInput.vertexBindingDescriptionCount = 0;
        presentVertexInput.vertexAttributeDescriptionCount = 0;

        VkPipelineInputAssemblyStateCreateInfo presentInputAssembly{};
        presentInputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        presentInputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineRasterizationStateCreateInfo presentRaster{};
        presentRaster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        presentRaster.depthClampEnable = VK_FALSE;
        presentRaster.rasterizerDiscardEnable = VK_FALSE;
        presentRaster.polygonMode = VK_POLYGON_MODE_FILL;
        presentRaster.cullMode = VK_CULL_MODE_NONE;
        presentRaster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        presentRaster.depthBiasEnable = VK_FALSE;
        presentRaster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo presentMultisample{};
        presentMultisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        presentMultisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT; // the swap chain is single-sampled
        presentMultisample.sampleShadingEnable = VK_FALSE;
        presentMultisample.alphaToCoverageEnable = VK_FALSE;
        presentMultisample.alphaToOneEnable = VK_FALSE;

        VkPipelineDepthStencilStateCreateInfo presentDepthStencil{};
        presentDepthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        presentDepthStencil.depthTestEnable = VK_FALSE;
        presentDepthStencil.depthWriteEnable = VK_FALSE;
        presentDepthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        presentDepthStencil.depthBoundsTestEnable = VK_FALSE;
        presentDepthStencil.stencilTestEnable = VK_FALSE;

        VkPipelineColorBlendAttachmentState presentBlend{};
        presentBlend.blendEnable = VK_FALSE;
        presentBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        presentBlend.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        presentBlend.colorBlendOp = VK_BLEND_OP_ADD;
        presentBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        presentBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        presentBlend.alphaBlendOp = VK_BLEND_OP_ADD;
        presentBlend.colorWriteMask = kWriteRgba;
        VkPipelineColorBlendStateCreateInfo presentColorBlend{};
        presentColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        presentColorBlend.logicOpEnable = VK_FALSE;
        presentColorBlend.attachmentCount = 1;
        presentColorBlend.pAttachments = &presentBlend;

        VkPipelineShaderStageCreateInfo presentStages[2]{};
        presentStages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        presentStages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        presentStages[0].module = presentVs;
        presentStages[0].pName = "main";
        presentStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        presentStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        presentStages[1].module = presentPs;
        presentStages[1].pName = "main";

        VkGraphicsPipelineCreateInfo presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        presentInfo.stageCount = 2;
        presentInfo.pStages = presentStages;
        presentInfo.pVertexInputState = &presentVertexInput;
        presentInfo.pInputAssemblyState = &presentInputAssembly;
        presentInfo.pViewportState = &viewportState; // same negative-height full-window viewport
        presentInfo.pRasterizationState = &presentRaster;
        presentInfo.pMultisampleState = &presentMultisample;
        presentInfo.pDepthStencilState = &presentDepthStencil;
        presentInfo.pColorBlendState = &presentColorBlend;
        presentInfo.layout = m_presentPipelineLayout;
        presentInfo.renderPass = m_context->RenderPass(); // vk::Context's swap-chain render pass
        presentInfo.subpass = 0;
        presentInfo.basePipelineHandle = VK_NULL_HANDLE;
        presentInfo.basePipelineIndex = -1;
        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &presentInfo, nullptr, &m_presentPipeline));

        vkDestroyShaderModule(device, presentPs, nullptr);
        vkDestroyShaderModule(device, presentVs, nullptr);

        LOG_INFO("VkPipelines created (1 shader pair: blending_msaa.vs %zu B / .ps %zu B; 4x MSAA rasterizationSamples=4: opaque blend off + depth write on + cull BACK; transparent SRC_ALPHA/INV_SRC_ALPHA + ADD + depth write off + cull NONE; present: reused render_to_texture_present.hlsl, POINT+CLAMP, samples=1)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    // ---- 小工具函数 ----
    static VkShaderModule MakeShaderModule(VkDevice device, const std::vector<std::uint8_t>& bytes) {
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = bytes.size();
        info.pCode = reinterpret_cast<const std::uint32_t*>(bytes.data());
        VkShaderModule module = VK_NULL_HANDLE;
        VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
        return module;
    }

    static uint32_t FindMemoryType(VkPhysicalDevice physical, uint32_t typeBits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        throw std::runtime_error("no compatible memory type");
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

    // 覆盖完整颜色子资源的单图像转换（布局 + 阶段/访问掩码）。用于
    // MSAA 颜色图像（附件 <-> resolve 源）和 resolved 图像（resolve
    // 目标 <-> 采样图像）。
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

    // 4x MSAA 离屏目标 + render pass/framebuffer + 单采样 resolved 图像。
    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    VkImage m_msaaColorImage = VK_NULL_HANDLE;
    VkDeviceMemory m_msaaColorMemory = VK_NULL_HANDLE;
    VkImageView m_msaaColorView = VK_NULL_HANDLE;
    VkImage m_msaaDepthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_msaaDepthMemory = VK_NULL_HANDLE;
    VkImageView m_msaaDepthView = VK_NULL_HANDLE;
    VkImage m_resolvedImage = VK_NULL_HANDLE;
    VkDeviceMemory m_resolvedMemory = VK_NULL_HANDLE;
    VkImageView m_resolvedSampledView = VK_NULL_HANDLE;
    VkFramebuffer m_offscreenFramebuffer = VK_NULL_HANDLE;

    // 几何（VertexPCA：POSITION float3 + COLOR float4，28 字节）。
    VkBuffer m_cubeVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_cubeVertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;
    VkBuffer m_quadVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_quadVertexMemory = VK_NULL_HANDLE;

    // MSAA 管线（不透明 + 透明，一对着色器，一个 push constant 布局）。
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_opaquePipeline = VK_NULL_HANDLE;
    VkPipeline m_transparentPipeline = VK_NULL_HANDLE;

    // Present pass：POINT 采样器 + 描述符 set 0（resolved 图像 + 采样器）+ 管线。
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_presentDescriptorSet = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
    std::vector<std::uint8_t> m_presentVsBytecode;
    std::vector<std::uint8_t> m_presentPsBytecode;
};

} // namespace demo