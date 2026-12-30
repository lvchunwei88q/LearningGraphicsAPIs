// ---------------------------------------------------------------------------
// [Resource States] Vulkan 资源 —— 创建与一次性设置
//
// 从 ResourceStatesDemo.h 里拆出来（与 DeferredMrtResources.h 及 D3D12 对称端的
// ResourceStatesResources.h 同一模式）。Init() 里一次性创建的所有东西：
//   1. 场景 render pass：一个颜色附件（offscreen）+ 深度：
//         color 0: VK_FORMAT_R8G8B8A8_UNORM,  CLEAR + STORE, initialLayout = finalLayout = COLOR_ATTACHMENT_OPTIMAL
//         depth 2: VK_FORMAT_D32_SFLOAT,       CLEAR + STORE, initialLayout = finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//      颜色附件起始和结束都在 COLOR_ATTACHMENT_OPTIMAL：ResourceStatesDemo.h 里的显式布局
//      迁移每帧把 offscreen 图像依次切到
//      SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL -> GENERAL -> SHADER_READ_ONLY_OPTIMAL ->
//      COLOR_ATTACHMENT_OPTIMAL（D3D12：RENDER_TARGET -> PIXEL_SHADER_RESOURCE ->
//      COPY_SOURCE -> UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE -> RENDER_TARGET）。深度
//      附件在 Init 之后从不离开 DEPTH_STENCIL_ATTACHMENT_OPTIMAL（D3D12：DEPTH_WRITE）。
//   2. 图像（extent = 交换链 extent）：
//        offscreen  : VK_FORMAT_R8G8B8A8_UNORM，VkImageUsageFlags = COLOR_ATTACHMENT_BIT | SAMPLED_BIT |
//                     TRANSFER_SRC_BIT | STORAGE_BIT。同一张图像上三个视图，对应
//                     D3D12 的 RTV / SRV / UAV 拆分：
//                       * m_offscreenAttachmentView —— 绑在场景 framebuffer（即「RTV」）
//                       * m_offscreenSampledView    —— display 描述符集 binding 0（即「SRV」，
//                                                     imageLayout 为 SHADER_READ_ONLY_OPTIMAL）
//                       * m_offscreenStorageView    —— compute 描述符集 binding 0（即「UAV」，
//                                                     imageLayout 为 GENERAL）
//        copyTarget : VK_FORMAT_R8G8B8A8_UNORM，usage 只有 TRANSFER_DST_BIT，不需要视图
//                     （从不被渲染或采样）。在 Init 里一次性从 UNDEFINED 迁到
//                     TRANSFER_DST_OPTIMAL，并全程留在那里 —— 与 D3D12 创建时就在 COPY_DEST
//                     且从不迁移的 copyTarget 完全对称（D3D12 要求拷贝目标为
//                     COPY_DEST；Vulkan 要求为 TRANSFER_DST_OPTIMAL）。
//        depth      : VK_FORMAT_D32_SFLOAT，usage = DEPTH_STENCIL_ATTACHMENT_BIT，一个 DEPTH aspect
//                     视图给场景 framebuffer。
//      三张图像都在 Init 里一次性从 UNDEFINED 迁到各自的起始布局（一次性命令缓冲 + 队列
//      等待），即 D3D12 直接以 RENDER_TARGET / COPY_DEST / DEPTH_WRITE 状态
//      创建资源的 Vulkan 对称实现。
//   3. 立方体几何：8 个 common::VertexPC（192 字节）+ 36 个 uint16 索引（72 字节），
//      放在宿主可见且一致的缓冲里，原样照搬 D3D12 侧（depth_test 的立方体）。
//   4. 显示采样器：POINT + CLAMP（VK_FILTER_NEAREST，U/V/W 上 CLAMP_TO_EDGE，无各向异性，
//      无比较，minLod 0，maxLod FLT_MAX）—— D3D12 静态采样器 s0 的对称实现。
//   5. 两套描述符集 layout / 集（每个消费 pass 一套，因为同一张 offscreen 图像
//      在 display pass 里通过采样图像视图读取、在 compute pass 里通过存储图像
//      视图写入）：
//        display 集（set 0）：binding 0 SAMPLED_IMAGE (gSource, t0) FRAGMENT
//                             binding 1 SAMPLER       (gSampler, s0) FRAGMENT
//        compute 集（set 0）：binding 0 STORAGE_IMAGE (gTarget, u0) COMPUTE
//      D3D12 对应：一个 shader 可见 SRV/UAV 堆，索引 0 = SRV，索引 1 = UAV，外加
//      静态采样器 s0。两个集都在 Init 里写入一次（视图与采样器从不变化）。
//   6. 三条 pipeline / pipeline layout：
//        scene   -> m_sceneRenderPass（offscreen + 深度），VertexPC 输入（binding 0，步长 24，
//                   location 0/1），push constants 64 B {mvp} 仅 VERTEX，BACK 剔除 + CCW，
//                   LESS 深度测试/写入，一个混合附件关闭。
//        display -> m_context->RenderPass()（交换链格式，CLEAR，最终 PRESENT_SRC_KHR），空
//                   顶点输入（SV_VertexID 全屏三角形），剔除 NONE，深度关闭，
//                   描述符集 0 = display 集，无 push constants。
//        compute -> vkCreateComputePipelines（resource_states_compute.cs.spv），描述符集 0 =
//                   compute 集，push constants 8 B {uint width; uint height} 仅 COMPUTE。
//
// 对照表（D3D12 <-> Vulkan），同样内嵌在 ResourceStatesDemo.h 的迁移旁边：
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE       <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> COPY_SOURCE         <-> SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL
//   COPY_SOURCE -> UNORDERED_ACCESS              <-> TRANSFER_SRC_OPTIMAL -> GENERAL
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE    <-> GENERAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> RENDER_TARGET       <-> SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
//   CopyTextureRegion(offscreen -> copyTarget)   <-> vkCmdCopyImage (offscreen -> copyTarget)
//   copyTarget 保持 COPY_DEST                     <-> copyTarget 保持 TRANSFER_DST_OPTIMAL
//   Dispatch 之后的 UAV barrier                  <-> GENERAL -> GENERAL 内存屏障，COMPUTE 写 -> FRAGMENT 读
//   u0 UAV 表（堆索引 1）                        <-> set 0 binding 0 STORAGE_IMAGE（GENERAL 布局）
//   b0 {uint width; uint height}（2 个 DWORD）    <-> push constants 8 字节，COMPUTE 阶段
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

// 场景 pass 的 push constant 块：必须与 shaders/resource_states_scene.hlsl 里的
// `ConstantBuffer<TransformData> Transform : register(b0)` 一致（64 字节 = 一个 float4x4 mvp）。D3D12 把同样的 64
// 字节作为 VERTEX 阶段可见的 16 个 root constants 传入。
struct TransformData {
    common::float4x4 mvp; // world * view * projection（模型、视图、投影相乘）
};
static_assert(sizeof(TransformData) == 64, "TransformData must be 64 bytes (one float4x4)");

// 计算 pass 的 push constant 块：必须与 shaders/resource_states_compute.hlsl 里的
// `ConstantBuffer<ComputeParams> Params : register(b0)` 一致（8 字节）。D3D12 把同样的两个 DWORD 作为 root constants 传入。
struct ComputeParams {
    std::uint32_t width;
    std::uint32_t height;
};
static_assert(sizeof(ComputeParams) == 8, "ComputeParams must be 8 bytes (width, height)");

class ResourceStatesResources {
public:
    static constexpr VkFormat kOffscreenFormat = VK_FORMAT_R8G8B8A8_UNORM; // RT + SRV + UAV + 传输源
    static constexpr VkFormat kCopyTargetFormat = VK_FORMAT_R8G8B8A8_UNORM; // 只作传输目标
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;          // 场景 pass 深度
    static constexpr uint32_t kCubeIndexCount = 36;                         // 6 个面 * 2 个三角形 * 3 个索引
    static constexpr uint32_t kThreadGroupSize = 8;                         // [numthreads(8, 8, 1)]

    // offscreen 图像每帧依次走过的五种布局。[STATE] 日志打印的就是这些
    // 名称（D3D12 的 D3D12_RESOURCE_STATES 名称的 Vulkan 对称实现）。
    static const char* LayoutName(VkImageLayout layout) {
        switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return "COLOR_ATTACHMENT_OPTIMAL";
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return "SHADER_READ_ONLY_OPTIMAL";
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return "TRANSFER_SRC_OPTIMAL";
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return "TRANSFER_DST_OPTIMAL";
        case VK_IMAGE_LAYOUT_GENERAL: return "GENERAL";
        case VK_IMAGE_LAYOUT_UNDEFINED: return "UNDEFINED";
        default: return "UNKNOWN";
        }
    }

    // 8 个立方体角点 + 逐顶点颜色，与 depth_test / D3D12 对称端完全相同。
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0：后-下-左
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1：后-下-右
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2：后-上-右
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3：后-上-左
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4：前-下-左
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5：前-下-右
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6：前-上-右
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}}, // 7：前-上-左
    };

    // 36 个 uint16 索引，每个面从外侧看为逆时针（同 depth_test；frontFace = COUNTER_CLOCKWISE）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z 面
        1, 0, 3, 1, 3, 2, // -Z 面
        1, 2, 6, 1, 6, 5, // +X 面
        0, 4, 7, 0, 7, 3, // -X 面
        3, 7, 6, 3, 6, 2, // +Y 面
        0, 1, 5, 0, 5, 4, // -Y 面
    };

    void Init(vk::Context& context) {
        m_context = &context;

        // 与其他 Vulkan 示例相同的依赖顺序：render pass -> 目标 / framebuffer
        // （+ 一次性布局迁移）-> 几何 -> 采样器 -> 描述符 -> pipeline。
        CreateSceneRenderPass();
        CreateTargets();
        CreateGeometryBuffers();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // --- 场景 pass：立方体 -> offscreen RGBA8 渲染目标 + D32 深度 ---
    VkRenderPass SceneRenderPass() const { return m_sceneRenderPass; }
    VkFramebuffer SceneFramebuffer() const { return m_sceneFramebuffer; }
    VkPipelineLayout ScenePipelineLayout() const { return m_scenePipelineLayout; }
    VkPipeline ScenePipeline() const { return m_scenePipeline; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- 显示 pass（「display 1」与最终 display）：offscreen -> 后备缓冲 ---
    VkPipelineLayout DisplayPipelineLayout() const { return m_displayPipelineLayout; }
    VkPipeline DisplayPipeline() const { return m_displayPipeline; }
    VkDescriptorSet DisplayDescriptorSet() const { return m_displaySet; }

    // --- 计算 pass：offscreen 存储图像（u0）-> 原地给 offscreen 上色 ---
    VkPipelineLayout ComputePipelineLayout() const { return m_computePipelineLayout; }
    VkPipeline ComputePipeline() const { return m_computePipeline; }
    VkDescriptorSet ComputeDescriptorSet() const { return m_computeSet; }

    // 示例在其上记录迁移 / 拷贝的图像。
    VkImage OffscreenImage() const { return m_offscreenImage; }
    VkImage CopyTargetImage() const { return m_copyTargetImage; }

    // 在单张图像上记录一次布局迁移（COLOR aspect，单 mip / 单层）。示例
    // 每行 [STATE] 调用一次 —— D3D12 中负责日志与 ResourceBarrier 的
    // Transition() 辅助函数的 Vulkan 对称实现。
    static void RecordColorTransition(VkCommandBuffer cmd, VkImage image,
                                      VkImageLayout oldLayout, VkImageLayout newLayout,
                                      VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                      VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        RecordImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, oldLayout, newLayout,
                           srcStage, srcAccess, dstStage, dstAccess);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序严格相反：pipeline 引用它们的 layout（以及
        // render pass）；display layout 引用它的描述符集 layout，compute layout
        // 引用 compute 的；池拥有两个集；采样器和两个视图曾被写入
        // 描述符集；framebuffer 引用附件视图；图像释放
        // 它们的内存。
        if (m_computePipeline) vkDestroyPipeline(device, m_computePipeline, nullptr);
        if (m_displayPipeline) vkDestroyPipeline(device, m_displayPipeline, nullptr);
        if (m_scenePipeline) vkDestroyPipeline(device, m_scenePipeline, nullptr);
        if (m_computePipelineLayout) vkDestroyPipelineLayout(device, m_computePipelineLayout, nullptr);
        if (m_displayPipelineLayout) vkDestroyPipelineLayout(device, m_displayPipelineLayout, nullptr);
        if (m_scenePipelineLayout) vkDestroyPipelineLayout(device, m_scenePipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // 同时释放两个描述符集
        if (m_computeSetLayout) vkDestroyDescriptorSetLayout(device, m_computeSetLayout, nullptr);
        if (m_displaySetLayout) vkDestroyDescriptorSetLayout(device, m_displaySetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        if (m_sceneFramebuffer) vkDestroyFramebuffer(device, m_sceneFramebuffer, nullptr);

        if (m_depthView) vkDestroyImageView(device, m_depthView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);

        if (m_offscreenAttachmentView) vkDestroyImageView(device, m_offscreenAttachmentView, nullptr);
        if (m_offscreenSampledView) vkDestroyImageView(device, m_offscreenSampledView, nullptr);
        if (m_offscreenStorageView) vkDestroyImageView(device, m_offscreenStorageView, nullptr);
        if (m_offscreenImage) vkDestroyImage(device, m_offscreenImage, nullptr);
        if (m_offscreenMemory) vkFreeMemory(device, m_offscreenMemory, nullptr);

        if (m_copyTargetImage) vkDestroyImage(device, m_copyTargetImage, nullptr);
        if (m_copyTargetMemory) vkFreeMemory(device, m_copyTargetMemory, nullptr);

        if (m_sceneRenderPass) vkDestroyRenderPass(device, m_sceneRenderPass, nullptr);

        m_computePipeline = VK_NULL_HANDLE;
        m_displayPipeline = VK_NULL_HANDLE;
        m_scenePipeline = VK_NULL_HANDLE;
        m_computePipelineLayout = VK_NULL_HANDLE;
        m_displayPipelineLayout = VK_NULL_HANDLE;
        m_scenePipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_displaySet = VK_NULL_HANDLE;
        m_computeSet = VK_NULL_HANDLE;
        m_computeSetLayout = VK_NULL_HANDLE;
        m_displaySetLayout = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_sceneFramebuffer = VK_NULL_HANDLE;
        m_depthView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        m_offscreenAttachmentView = VK_NULL_HANDLE;
        m_offscreenSampledView = VK_NULL_HANDLE;
        m_offscreenStorageView = VK_NULL_HANDLE;
        m_offscreenImage = VK_NULL_HANDLE;
        m_offscreenMemory = VK_NULL_HANDLE;
        m_copyTargetImage = VK_NULL_HANDLE;
        m_copyTargetMemory = VK_NULL_HANDLE;
        m_sceneRenderPass = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. 场景 render pass：offscreen R8G8B8A8_UNORM 颜色附件 + D32_SFLOAT 深度。
    //    颜色的 initialLayout 与 finalLayout 都是 COLOR_ATTACHMENT_OPTIMAL（ResourceStatesDemo.h 里的显式
    //    barrier 把图像切到其他布局，并在帧尾把它带回
    //    来）；深度全程保持 DEPTH_STENCIL_ATTACHMENT_OPTIMAL。
    // =======================================================================
    void CreateSceneRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription color{};
        color.format = kOffscreenFormat;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearRenderTargetView(offscreenRtv, kClearColor)
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // 结果会在帧内稍后被采样/拷贝/上色
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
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

        // 与其他单 pass 示例相同的两个依赖：该 pass 的颜色/深度写入
        // 等待 COLOR_ATTACHMENT_OUTPUT / 片元测试，退出时它们对
        // FRAGMENT_SHADER 读取和 COLOR_ATTACHMENT_OUTPUT 写入可见（vkCmdEndRenderPass 之后
        // 的显式 barrier 再执行 render pass 无法做的布局迁移）。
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
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_sceneRenderPass));
    }

    // =======================================================================
    // 2. 图像：offscreen（RT + SRV + UAV + 传输源；3 个视图）、copyTarget（只有传输目标，
    //    无视图）、depth（DEPTH 视图）—— 场景 framebuffer 以及到每张图像起始布局的
    //    一次性布局迁移（对应 D3D12 的创建状态）。
    // =======================================================================
    void CreateTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- offscreen（离屏）：R8G8B8A8_UNORM，COLOR_ATTACHMENT | SAMPLED | TRANSFER_SRC | STORAGE ---
        {
            VkImageCreateInfo imageInfo{};
            imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imageInfo.imageType = VK_IMAGE_TYPE_2D;
            imageInfo.format = kOffscreenFormat;
            imageInfo.extent = {extent.width, extent.height, 1};
            imageInfo.mipLevels = 1;
            imageInfo.arrayLayers = 1;
            imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            // 示例在这同一张图像上轮换的所有角色：渲染目标、采样纹理
            // （display）、存储图像（compute，原地）和拷贝源（vkCmdCopyImage）。
            imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_offscreenImage));

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, m_offscreenImage, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_offscreenMemory));
            VK_CHECK(vkBindImageMemory(device, m_offscreenImage, m_offscreenMemory, 0));

            // 同一张图像上的三个视图（D3D12：RTV + SRV + UAV 描述符）。格式与
            // aspect 相同；刻意保留为独立对象，让代码读起来像 D3D12 对称端（每个角色
            // 一个视图），以后改动一个角色也不会影响其他角色。
            auto makeOffscreenView = [device](VkImage image, VkImageView& outView) {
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
            makeOffscreenView(m_offscreenImage, m_offscreenAttachmentView); // 场景 framebuffer（"RTV"）
            makeOffscreenView(m_offscreenImage, m_offscreenSampledView);    // display 集 binding 0（"SRV"）
            makeOffscreenView(m_offscreenImage, m_offscreenStorageView);    // compute 集 binding 0（"UAV"）
        }

        // --- copyTarget：R8G8B8A8_UNORM，只有 TRANSFER_DST；从不被渲染或采样，所以它的
        //     布局一次性迁到 TRANSFER_DST_OPTIMAL 后不再变化（D3D12：COPY_DEST）---
        {
            VkImageCreateInfo imageInfo{};
            imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imageInfo.imageType = VK_IMAGE_TYPE_2D;
            imageInfo.format = kCopyTargetFormat;
            imageInfo.extent = {extent.width, extent.height, 1};
            imageInfo.mipLevels = 1;
            imageInfo.arrayLayers = 1;
            imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT; // 只有 vkCmdCopyImage 写它
            imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_copyTargetImage));

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, m_copyTargetImage, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_copyTargetMemory));
            VK_CHECK(vkBindImageMemory(device, m_copyTargetImage, m_copyTargetMemory, 0));
        }

        // --- depth：D32_SFLOAT，只作深度附件（从不被采样或拷贝）---
        {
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

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, m_depthImage, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = FindMemoryType(physical, req.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_depthMemory));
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

        // --- 场景 framebuffer：附件顺序 = render pass 索引 {0 = offscreen, 1 = 深度} ---
        {
            const VkImageView attachments[2] = {m_offscreenAttachmentView, m_depthView};
            VkFramebufferCreateInfo fbInfo{};
            fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbInfo.renderPass = m_sceneRenderPass;
            fbInfo.attachmentCount = 2;
            fbInfo.pAttachments = attachments;
            fbInfo.width = extent.width;
            fbInfo.height = extent.height;
            fbInfo.layers = 1;
            VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_sceneFramebuffer));
        }

        // --- 一次性布局迁移：UNDEFINED -> 每张图像的起始布局 ---
        // offscreen -> COLOR_ATTACHMENT_OPTIMAL（场景 render pass 的 initialLayout；D3D12 以 RENDER_TARGET
        // 创建），copyTarget -> TRANSFER_DST_OPTIMAL（D3D12 以 COPY_DEST 创建），
        // depth -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL（D3D12 以 DEPTH_WRITE 创建）。一次性
        // 命令缓冲 + 队列等待，与其他 Vulkan 示例相同的辅助模式。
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

        // 只做布局迁移（此时还不写/读任何数据）：srcStage TOP_OF_PIPE / access 0。
        RecordImageBarrier(initCmd, m_offscreenImage, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        RecordImageBarrier(initCmd, m_copyTargetImage, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        RecordImageBarrier(initCmd, m_depthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        VK_CHECK(vkEndCommandBuffer(initCmd));

        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, m_context->GraphicsQueueFamily(), 0, &queue);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &initCmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(queue));
        vkDestroyCommandPool(device, initPool, nullptr); // 同时释放 initCmd

        LOG_INFO("[ResourceStates] offscreen %ux%u R8G8B8A8_UNORM (RT+UAV+sampled+transfer src, initial COLOR_ATTACHMENT_OPTIMAL), "
                 "copyTarget R8G8B8A8_UNORM (TRANSFER_DST_OPTIMAL), depth D32_SFLOAT (DEPTH_STENCIL_ATTACHMENT_OPTIMAL); "
                 "attachment/sampled/storage views + depth view, POINT+CLAMP sampler",
                 extent.width, extent.height);
    }

    // =======================================================================
    // 3. 立方体几何：8 个 VertexPC（192 字节）+ 36 个 uint16 索引（72 字节），同 depth_test。
    // 宿主可见 + 一致：CPU 写一次，GPU 直接读取（D3D12：upload 堆）。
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
    // 4. 显示采样器：min/mag POINT，mipmap POINT，U/V/W 上 CLAMP_TO_EDGE —— D3D12
    //    静态采样器 s0 的对称实现（D3D12_FILTER_MIN_MAG_MIP_POINT，CLAMP x3，MaxAnisotropy 1，
    //    ComparisonFunc NEVER，MinLOD 0，MaxLOD D3D12_FLOAT32_MAX，border OPAQUE_BLACK）。
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;               // D3D12：D3D12_FILTER_MIN_MAG_MIP_POINT
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; // D3D12：D3D12_TEXTURE_ADDRESS_MODE_CLAMP
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;                 // D3D12 MaxAnisotropy = 1 -> 无各向异性
        info.maxAnisotropy = 1.0f;                        // 仍必须是合法值（1.0..16.0）
        info.compareEnable = VK_FALSE;                    // D3D12：D3D12_COMPARISON_FUNC_NEVER
        info.compareOp = VK_COMPARE_OP_NEVER;
        info.minLod = 0.0f;
        info.maxLod = FLT_MAX;                            // D3D12：MaxLOD = D3D12_FLOAT32_MAX（不限制）
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; // CLAMP 下未使用；D3D12 同样用 OPAQUE_BLACK
        info.unnormalizedCoordinates = VK_FALSE;          // UV 是归一化的 [0, 1]
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 5. 描述符集 layout、池与两个集：
    //      display 集（set 0）：binding 0 SAMPLED_IMAGE FRAGMENT (gSource/t0)
    //                           binding 1 SAMPLER       FRAGMENT (gSampler/s0)
    //      compute 集（set 0）：binding 0 STORAGE_IMAGE COMPUTE  (gTarget/u0)
    //    两个集分开，是因为同一张 offscreen 图像在一个 pass 里是采样图像、在另一个 pass 里是
    //    存储图像，描述符类型不同，imageLayout 字段也不同
    //    （SHADER_READ_ONLY_OPTIMAL 与 GENERAL）。D3D12 用两个指向不同描述符的描述符表根
    //    参数对应（堆索引 0 SRV / 索引 1 UAV）。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        // display 集 layout：binding 0 SAMPLED_IMAGE + binding 1 SAMPLER，FRAGMENT 阶段
        VkDescriptorSetLayoutBinding displayBindings[2]{};
        displayBindings[0].binding = 0;
        displayBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        displayBindings[0].descriptorCount = 1;
        displayBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        displayBindings[1].binding = 1;
        displayBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        displayBindings[1].descriptorCount = 1;
        displayBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo displayLayoutInfo{};
        displayLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        displayLayoutInfo.bindingCount = 2;
        displayLayoutInfo.pBindings = displayBindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &displayLayoutInfo, nullptr, &m_displaySetLayout));

        // compute 集 layout：binding 0 STORAGE_IMAGE，COMPUTE 阶段
        VkDescriptorSetLayoutBinding computeBinding{};
        computeBinding.binding = 0;
        computeBinding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        computeBinding.descriptorCount = 1;
        computeBinding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo computeLayoutInfo{};
        computeLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        computeLayoutInfo.bindingCount = 1;
        computeLayoutInfo.pBindings = &computeBinding;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &computeLayoutInfo, nullptr, &m_computeSetLayout));

        // 一个池装下两个集：1 个 SAMPLED_IMAGE + 1 个 SAMPLER + 1 个 STORAGE_IMAGE，maxSets = 2。
        VkDescriptorPoolSize poolSizes[3]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSizes[0].descriptorCount = 1;
        poolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLER;
        poolSizes[1].descriptorCount = 1;
        poolSizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        poolSizes[2].descriptorCount = 1;
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 2;
        poolInfo.poolSizeCount = 3;
        poolInfo.pPoolSizes = poolSizes;
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &m_descriptorPool));

        // 分配两个集：display（m_displaySetLayout）与 compute（m_computeSetLayout）。
        VkDescriptorSetAllocateInfo displayAlloc{};
        displayAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        displayAlloc.descriptorPool = m_descriptorPool;
        displayAlloc.descriptorSetCount = 1;
        displayAlloc.pSetLayouts = &m_displaySetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &displayAlloc, &m_displaySet));

        VkDescriptorSetAllocateInfo computeAlloc{};
        computeAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        computeAlloc.descriptorPool = m_descriptorPool;
        computeAlloc.descriptorSetCount = 1;
        computeAlloc.pSetLayouts = &m_computeSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &computeAlloc, &m_computeSet));

        // display 集：t0 = offscreen 的采样视图（布局 SHADER_READ_ONLY_OPTIMAL ——
        // display pass 采样时图像所处的布局），s0 = POINT+CLAMP 采样器。
        VkDescriptorImageInfo sampledInfo{};
        sampledInfo.sampler = VK_NULL_HANDLE; // SAMPLED_IMAGE 下忽略
        sampledInfo.imageView = m_offscreenSampledView;
        sampledInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // SAMPLER 下忽略 imageView / imageLayout
        VkWriteDescriptorSet displayWrites[2]{};
        displayWrites[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        displayWrites[0].dstSet = m_displaySet;
        displayWrites[0].dstBinding = 0;
        displayWrites[0].descriptorCount = 1;
        displayWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        displayWrites[0].pImageInfo = &sampledInfo;
        displayWrites[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        displayWrites[1].dstSet = m_displaySet;
        displayWrites[1].dstBinding = 1;
        displayWrites[1].descriptorCount = 1;
        displayWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        displayWrites[1].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 2, displayWrites, 0, nullptr);

        // compute 集：u0 = offscreen 的存储视图，imageLayout 为 GENERAL —— 计算着色器
        // 原地读写时图像所处的布局（VK_IMAGE_LAYOUT_GENERAL 是没有格式列表特性时
        // 存储图像唯一允许绑定的布局）。
        VkDescriptorImageInfo storageInfo{};
        storageInfo.sampler = VK_NULL_HANDLE;
        storageInfo.imageView = m_offscreenStorageView;
        storageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet computeWrite{};
        computeWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        computeWrite.dstSet = m_computeSet;
        computeWrite.dstBinding = 0;
        computeWrite.descriptorCount = 1;
        computeWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        computeWrite.pImageInfo = &storageInfo;
        vkUpdateDescriptorSets(device, 1, &computeWrite, 0, nullptr);
    }

    // =======================================================================
    // 6. 三条 pipeline，每个 pass 一条。
    //    scene   : m_sceneRenderPass；VertexPC 输入（binding 0，步长 24，location 0/1）；push
    //              constants 64 B 仅 VERTEX（b0 {mvp}）；BACK + CCW；LESS 深度测试/写入；一个
    //              混合附件关闭。
    //    display : VkContext 自带的 RenderPass()（交换链格式，CLEAR，最终 PRESENT_SRC_KHR）；
    //              空顶点输入（SV_VertexID 全屏三角形）；剔除 NONE；深度关闭；
    //              layout = display 集 layout，无 push constants。
    //    compute : vkCreateComputePipelines；layout = compute 集 layout + push constants 8 B COMPUTE。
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

        // 两条图形 pipeline 共用的状态 -------------------------
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 负高度 viewport（与仓库内其他 Vulkan 示例相同的 Y 翻转）：
        // 它让 offscreen 渲染目标与 D3D12 的左上角朝向一致，于是拷贝、
        // 逐 texel 的计算上色以及两次 display pass 全都对齐，无需任何 UV 翻转。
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

        // -------- 场景 pipeline：立方体 -> offscreen R8G8B8A8_UNORM + D32 深度 --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.ps.spv");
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

            // 顶点输入：binding 0，步长 24（common::VertexPC），location 0 = POSITION @ 0，
            // 1 = COLOR @ 12（D3D12：common::VertexPCInputLayout()）。
            const VkVertexInputBindingDescription binding =
                common::VertexBindingDescription(sizeof(common::VertexPC));
            const auto attributes = common::VertexPCAttributes();
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 1;
            vertexInput.pVertexBindingDescriptions = &binding;
            vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
            vertexInput.pVertexAttributeDescriptions = attributes.data();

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

            // 场景 pipeline layout = D3D12 场景根签名：只有 push constants（64 B {mvp}，
            // VERTEX 阶段），无描述符集。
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
            info.renderPass = m_sceneRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_scenePipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- display pipeline：全屏三角形采样 offscreen -> 后备缓冲 --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.ps.spv");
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

            // 空顶点输入：VSMain 把 SV_VertexID（gl_VertexIndex）0..2 变成全屏
            // 三角形（D3D12：InputLayout = {nullptr, 0}）。
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE; // D3D12：D3D12_CULL_MODE_NONE
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            // display pass 完全没有深度缓冲（VkContext 的 render pass 没有深度
            // 附件；D3D12：DSVFormat = UNKNOWN，DepthEnable = FALSE）。
            VkPipelineDepthStencilStateCreateInfo depthStencil{};
            depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            depthStencil.depthTestEnable = VK_FALSE;
            depthStencil.depthWriteEnable = VK_FALSE;
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.depthBoundsTestEnable = VK_FALSE;
            depthStencil.stencilTestEnable = VK_FALSE;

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

            // display pipeline layout = D3D12 显示根签名：描述符集 0（一个采样
            // 图像 + 一个采样器），无 push constants。
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_displaySetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_displayPipelineLayout));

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
            info.layout = m_displayPipelineLayout;
            // VkContext 自带的 render pass：颜色附件 = 交换链格式，loadOp CLEAR，
            // initialLayout UNDEFINED，finalLayout PRESENT_SRC_KHR —— 本帧的两次 display pass
            // 都复用它（copy/compute 之前的 display 1，以及它们之后的最终 display）。
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_displayPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- 计算 pipeline：8x8 组原地给 offscreen 图像上色（u0）--------
        {
            const auto csCode = common::LoadBinaryFile(SHADER_DIR "/resource_states_compute.cs.spv");
            VkShaderModule cs = makeShaderModule(csCode);

            // 计算 pipeline layout = D3D12 计算根签名：描述符集 0（一个存储
            // 图像）+ push constants 8 B {uint width; uint height}，仅 COMPUTE 可见。
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(ComputeParams);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_computeSetLayout;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_computePipelineLayout));

            VkComputePipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            info.stage.module = cs;
            info.stage.pName = "main"; // dxc 把 HLSL 入口 CSMain 保留为 SPIR-V 名字 "main"
            info.layout = m_computePipelineLayout;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_computePipeline));

            vkDestroyShaderModule(device, cs, nullptr);
        }

        LOG_INFO("VkPipeline created (scene -> offscreen R8G8B8A8_UNORM + D32_SFLOAT depth; "
                 "display -> back buffer, 1 sampled image + POINT/CLAMP sampler; "
                 "compute -> storage image, 8x8 groups)");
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

    // 宿主可见 + 一致的缓冲：CPU 通过映射指针写入，GPU 直接读取。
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

    // 单图像迁移：记录一个 VkImageMemoryBarrier（布局 + 阶段/访问掩码），覆盖
    // 指定 aspect 的一个 mip 层 / 数组层。
    static void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspectMask,
                                   VkImageLayout oldLayout, VkImageLayout newLayout,
                                   VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                   VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = aspectMask;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    vk::Context* m_context = nullptr; // 由 DemoRunner 所有（生命周期长于示例）

    // 场景 pass：render pass、framebuffer（offscreen 附件视图 + 深度视图）。
    VkRenderPass m_sceneRenderPass = VK_NULL_HANDLE;
    VkFramebuffer m_sceneFramebuffer = VK_NULL_HANDLE;

    // offscreen 图像（RT + SRV + UAV + 传输源）及其三个角色视图。
    VkImage m_offscreenImage = VK_NULL_HANDLE;
    VkDeviceMemory m_offscreenMemory = VK_NULL_HANDLE;
    VkImageView m_offscreenAttachmentView = VK_NULL_HANDLE;
    VkImageView m_offscreenSampledView = VK_NULL_HANDLE;
    VkImageView m_offscreenStorageView = VK_NULL_HANDLE;

    // 拷贝目标图像（只有传输目标，永远保持 TRANSFER_DST_OPTIMAL；无视图）。
    VkImage m_copyTargetImage = VK_NULL_HANDLE;
    VkDeviceMemory m_copyTargetMemory = VK_NULL_HANDLE;

    // 深度附件（永远保持 DEPTH_STENCIL_ATTACHMENT_OPTIMAL）。
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthView = VK_NULL_HANDLE;

    // 场景立方体几何。
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // 显示采样器 + display 集（t0 采样图像 + s0 采样器）与 compute 集（u0 存储图像）。
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_displaySetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_displaySet = VK_NULL_HANDLE;
    VkDescriptorSet m_computeSet = VK_NULL_HANDLE;

    // 三条 pipeline，每个 pass 一条。
    VkPipelineLayout m_scenePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_scenePipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_displayPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_displayPipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_computePipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_computePipeline = VK_NULL_HANDLE;
};

} // 命名空间 demo