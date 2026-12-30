// ---------------------------------------------------------------------------
// [Deferred MRT] Vulkan 资源 —— 创建与一次性设置
//
// 从 DeferredMrtDemo.h 拆出来（与 RenderToTextureResources.h 及 D3D12 对称端的
// DeferredMrtResources.h 同一模式）：本文件拥有 Init() 里一次性创建的所有东西：
//   1. G-buffer render pass：按索引顺序的三个附件：
//        index 0  albedo : R8G8B8A8_UNORM,       CLEAR + STORE, COLOR_ATTACHMENT_OPTIMAL
//        index 1  normal : R16G16B16A16_SFLOAT,  CLEAR + STORE, COLOR_ATTACHMENT_OPTIMAL
//        index 2  depth  : D32_SFLOAT,           CLEAR + STORE, DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//      深度附件用 storeOp STORE（不同于 depth_test / render_to_texture 中
//      深度之后不再被读）：pass 2 要采样深度图像，所以它的内容必须保留到
//      pass 1 结束之后。
//      颜色附件起始和结束都在 COLOR_ATTACHMENT_OPTIMAL：DeferredMrtDemo.h 里的显式
//      pipeline barrier 把它们切到/切回 SHADER_READ_ONLY_OPTIMAL（D3D12：
//      RENDER_TARGET <-> PIXEL_SHADER_RESOURCE）。深度附件起始和结束都在
//      DEPTH_STENCIL_ATTACHMENT_OPTIMAL，同样的显式 barrier 把它切到/切回
//      SHADER_READ_ONLY_OPTIMAL（D3D12：DEPTH_WRITE <-> PIXEL_SHADER_RESOURCE）。
//   2. G-buffer 图像（extent = 交换链 extent，两个颜色图像 usage 为 COLOR_ATTACHMENT_BIT | SAMPLED_BIT，
//      深度为 DEPTH_STENCIL_ATTACHMENT_BIT | SAMPLED_BIT），每张单一图像上建两个
//      VkImageView，与 D3D12 对称端完全一致（RTV + SRV / DSV + SRV）：
//        * m_colorAttachmentViews[i] —— 绑到 G-buffer framebuffer（即「RTV」）
//        * m_colorSampledViews[i]    —— 写进光照描述符集 binding i（即「SRV」）
//        * m_depthAttachmentView     —— 绑到 G-buffer framebuffer（即「DSV」，aspect DEPTH）
//        * m_depthSampledView        —— 写进光照描述符集 binding 2（即「SRV」：
//                                      D3D12 对 D32_FLOAT 纹理用 DXGI_FORMAT_R32_FLOAT 视图；
//                                      Vulkan 保持 VK_FORMAT_D32_SFLOAT 与 DEPTH aspect，
//                                      采样时深度在 .r 分量里返回，这正是
//                                      `Texture2D<float> gDepth` 读取的内容）
//      每张图像都在 Init 里（一次性命令缓冲）从 UNDEFINED 迁到 render pass 布局，因为
//      render pass 把它们声明为 initialLayout（D3D12：资源创建时
//      就处于 RENDER_TARGET / DEPTH_WRITE 状态）。
//      Framebuffer：{albedo 视图, normal 视图, depth 视图} = render pass 索引 {0, 1, 2}。
//   3. 立方体几何：8 个 common::VertexPC（192 字节）+ 36 个 uint16 索引（72 字节），
//      放在宿主可见且一致的缓冲里，原样照搬 D3D12 侧（depth_test 的立方体）。
//   4. 光照采样器：POINT + CLAMP（min/mag VK_FILTER_NEAREST，mipmap NEAREST，U/V/W 上 CLAMP_TO_EDGE，
//      无各向异性，无比较，minLod 0，maxLod FLT_MAX）。
//      D3D12 对应：光照根签名里的静态采样器 s0（没有采样器堆）。
//   5. 光照描述符集（set 0）：
//        binding 0: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gAlbedo, t0)  阶段 FRAGMENT
//        binding 1: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gNormal, t1)  阶段 FRAGMENT
//        binding 2: VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (gDepth,  t2)  阶段 FRAGMENT
//        binding 3: VK_DESCRIPTOR_TYPE_SAMPLER       (gSampler, s0) 阶段 FRAGMENT
//      D3D12 对应：shader 可见堆里的 t0..t2 SRV 描述符表 + 静态采样器 s0。
//   6. 两个 pipeline，每个 pass 一个：
//        gbuffer  -> G-buffer render pass（2 个颜色附件 + 深度），VertexPC 输入
//                    （binding 0，步长 24，location 0/1），push constants 128 B {mvp, world}
//                    VERTEX | FRAGMENT（b0），BACK 剔除 + VK_FRONT_FACE_COUNTER_CLOCKWISE + LESS
//                    深度测试/写入，2 个颜色混合附件（均关闭混合，RGBA 写入），
//                    pipeline layout 不含任何描述符集。
//        lighting -> VkContext 自带的仅颜色 render pass（交换链格式，CLEAR，最终
//                    PRESENT_SRC_KHR）；空顶点输入（只有 SV_VertexID），剔除 NONE，深度测试
//                    关闭，绑定描述符集 0，无 push constants。
//
// 生命周期：在 Init() 里为固定 1280x720 窗口创建一次，在 Shutdown() 中
// WaitIdle() 之后释放。
//
// 对照表（D3D12 <-> Vulkan）：
//   2 个 RTV + SV_Target0/1                         <-> 2 个颜色附件 + MRT subpass
//   DXGI_FORMAT_R16G16B16A16_FLOAT 法线目标          <-> VK_FORMAT_R16G16B16A16_SFLOAT 附件
//   DSV（D32_FLOAT）+ DEPTH_WRITE                    <-> 深度附件，aspect DEPTH
//   对 D32_FLOAT 深度建 R32_FLOAT SRV                <-> 以 SAMPLED_IMAGE 绑定的 VkImageView（D32_SFLOAT，aspect DEPTH）
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE           <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   DEPTH_WRITE -> PIXEL_SHADER_RESOURCE             <-> DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   t0..t2 SRV 表 + 静态采样器 s0 POINT/CLAMP       <-> set 0 binding 0..2 SAMPLED_IMAGE + binding 3 SAMPLER
//   b0 root constants 128 B（mvp + world）           <-> push constants 128 B，VERTEX | FRAGMENT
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

// push constant 块：必须与 shaders/deferred_mrt_gbuffer.hlsl 里的
// `ConstantBuffer<FrameData> Frame : register(b0)` 一致（128 字节 = mvp + world）。D3D12 把同样的 128 字节作为
// VERTEX | PIXEL 可见的 b0 root constants 传入。
struct FrameData {
    common::float4x4 mvp;   // world * view * projection（模型、视图、投影相乘）
    common::float4x4 world; // 纯旋转；PSMain 用它旋转重建的面法线
};
static_assert(sizeof(FrameData) == 128, "FrameData must be 128 bytes (matches HLSL float4x4 mvp + world)");

class DeferredMrtResources {
public:
    static constexpr VkFormat kAlbedoFormat = VK_FORMAT_R8G8B8A8_UNORM;        // RT0 albedo（反照率）
    static constexpr VkFormat kNormalFormat = VK_FORMAT_R16G16B16A16_SFLOAT;   // RT1 编码后的世界法线
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;             // 深度（以 D32 视图采样）
    static constexpr uint32_t kGbufferTargetCount = 2; // albedo + normal（外加深度附件）
    static constexpr uint32_t kCubeIndexCount = 36;    // 6 个面 * 2 个三角形 * 3 个索引

    // G-buffer 清屏值（必须与 D3D12 对称端的 ClearRenderTargetView / ClearDepthStencilView 一致）：
    //   albedo   : 背景 (0.08, 0.10, 0.14, 1.0)
    //   normal   : 编码后的 +Z (0, 0, 1, 1)，让背景像素也有合法的单位法线
    //   depth    : 1.0（远平面）
    static constexpr float kAlbedoClear[4] = {0.08f, 0.10f, 0.14f, 1.0f};
    static constexpr float kNormalClear[4] = {0.0f, 0.0f, 1.0f, 1.0f};

    // 8 个立方体角点 + 逐顶点颜色，与 depth_test / D3D12 对称端完全相同（冻结契约）。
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

        // 与其他 Vulkan 示例相同的依赖顺序：render pass -> G-buffer 目标 /
        // framebuffer（+ 一次性布局迁移）-> 几何 -> 采样器 -> 描述符 -> pipeline。
        CreateGbufferRenderPass();
        CreateGbufferTargets();
        CreateGeometryBuffers();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    // --- G-buffer pass（pass 1：立方体 -> albedo + normal MRT + 深度）---
    VkRenderPass GbufferRenderPass() const { return m_gbufferRenderPass; }
    VkFramebuffer GbufferFramebuffer() const { return m_gbufferFramebuffer; }
    VkPipelineLayout GbufferPipelineLayout() const { return m_gbufferPipelineLayout; }
    VkPipeline GbufferPipeline() const { return m_gbufferPipeline; }
    VkImage GbufferColorImage(uint32_t index) const { return m_colorImages[index]; }
    VkImage GbufferDepthImage() const { return m_depthImage; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- 光照 pass（pass 2：G-buffer 采样图像 + 深度 -> 后备缓冲）---
    VkPipelineLayout LightingPipelineLayout() const { return m_lightingPipelineLayout; }
    VkPipeline LightingPipeline() const { return m_lightingPipeline; }
    VkDescriptorSet LightingDescriptorSet() const { return m_descriptorSet; }

    // 记录 G-buffer 颜色图像上的布局迁移（COLOR_ATTACHMENT_OPTIMAL <->
    // SHADER_READ_ONLY_OPTIMAL）。DeferredMrtDemo.h 在 G-buffer pass 之后
    // 对 albedo 与 normal 图像调用一次、在光照 pass 之后再次调用 —— 即 D3D12 两对
    // RENDER_TARGET <-> PIXEL_SHADER_RESOURCE ResourceBarrier 的 Vulkan 对称实现。
    void RecordColorBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                            VkImageLayout newLayout, VkPipelineStageFlags srcStage,
                            VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                            VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, oldLayout, newLayout, srcStage,
                           srcAccess, dstStage, dstAccess);
    }

    // 记录 G-buffer 深度图像上的布局迁移（DEPTH_STENCIL_ATTACHMENT_OPTIMAL <->
    // SHADER_READ_ONLY_OPTIMAL）。barrier 只覆盖 DEPTH aspect —— 与
    // DSV 写入、采样视图读取的是同一个子资源 —— 即 D3D12 对深度资源做
    // DEPTH_WRITE <-> PIXEL_SHADER_RESOURCE 迁移的 Vulkan 对称实现。
    void RecordDepthBarrier(VkCommandBuffer cmd, VkImageLayout oldLayout, VkImageLayout newLayout,
                            VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) const {
        RecordImageBarrier(cmd, m_depthImage, VK_IMAGE_ASPECT_DEPTH_BIT, oldLayout, newLayout,
                           srcStage, srcAccess, dstStage, dstAccess);
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 runner 会关闭 context 本身。
    void Shutdown() {
        VkDevice device = m_context->Device();
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序严格相反：pipeline 引用它们的 layout（以及
        // render pass）；光照 layout 引用描述符集 layout；池拥有
        // 描述符集；采样器和三个采样视图曾被写入描述符；
        // framebuffer 引用附件视图；图像释放它们的内存。
        if (m_lightingPipeline) vkDestroyPipeline(device, m_lightingPipeline, nullptr);
        if (m_gbufferPipeline) vkDestroyPipeline(device, m_gbufferPipeline, nullptr);
        if (m_lightingPipelineLayout) vkDestroyPipelineLayout(device, m_lightingPipelineLayout, nullptr);
        if (m_gbufferPipelineLayout) vkDestroyPipelineLayout(device, m_gbufferPipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // 同时释放该描述符集
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        if (m_gbufferFramebuffer) vkDestroyFramebuffer(device, m_gbufferFramebuffer, nullptr);
        if (m_depthAttachmentView) vkDestroyImageView(device, m_depthAttachmentView, nullptr);
        if (m_depthSampledView) vkDestroyImageView(device, m_depthSampledView, nullptr);
        if (m_depthImage) vkDestroyImage(device, m_depthImage, nullptr);
        if (m_depthMemory) vkFreeMemory(device, m_depthMemory, nullptr);
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            if (m_colorAttachmentViews[i]) vkDestroyImageView(device, m_colorAttachmentViews[i], nullptr);
            if (m_colorSampledViews[i]) vkDestroyImageView(device, m_colorSampledViews[i], nullptr);
            if (m_colorImages[i]) vkDestroyImage(device, m_colorImages[i], nullptr);
            if (m_colorMemories[i]) vkFreeMemory(device, m_colorMemories[i], nullptr);
        }
        if (m_gbufferRenderPass) vkDestroyRenderPass(device, m_gbufferRenderPass, nullptr);

        m_lightingPipeline = VK_NULL_HANDLE;
        m_gbufferPipeline = VK_NULL_HANDLE;
        m_lightingPipelineLayout = VK_NULL_HANDLE;
        m_gbufferPipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_gbufferFramebuffer = VK_NULL_HANDLE;
        m_depthAttachmentView = VK_NULL_HANDLE;
        m_depthSampledView = VK_NULL_HANDLE;
        m_depthImage = VK_NULL_HANDLE;
        m_depthMemory = VK_NULL_HANDLE;
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            m_colorAttachmentViews[i] = VK_NULL_HANDLE;
            m_colorSampledViews[i] = VK_NULL_HANDLE;
            m_colorImages[i] = VK_NULL_HANDLE;
            m_colorMemories[i] = VK_NULL_HANDLE;
        }
        m_gbufferRenderPass = VK_NULL_HANDLE;
    }

private:
    // =======================================================================
    // 1. G-buffer render pass：三个附件 —— albedo（RGBA8，CLEAR + STORE）、normal
    //    （RGBA16F，CLEAR + STORE）和 depth（D32_SFLOAT，CLEAR + STORE）。
    //    颜色附件的 initialLayout 与 finalLayout 都是 COLOR_ATTACHMENT_OPTIMAL：
    //    DeferredMrtDemo.h 里显式的 vkCmdPipelineBarrier 调用在 G-buffer pass 之后
    //    把图像迁到 SHADER_READ_ONLY_OPTIMAL，在光照 pass 之后迁回 COLOR_ATTACHMENT_OPTIMAL
    //    （D3D12 把同样的两次迁移写成 RENDER_TARGET ->
    //    PIXEL_SHADER_RESOURCE -> RENDER_TARGET）。理由同 render_to_texture 的颜色目标：
    //    pass 结束后图像实际所处的布局，正是 barrier 的 oldLayout 所写的，
    //    而 barrier 的 srcAccessMask（COLOR_ATTACHMENT_WRITE）与实际写入匹配。
    //    深度附件的 initialLayout 与 finalLayout 都是
    //    DEPTH_STENCIL_ATTACHMENT_OPTIMAL，理由相同：pass 1 之后的显式 barrier
    //    把它迁到 SHADER_READ_ONLY_OPTIMAL 供采样，pass 2 之后的 barrier 再迁
    //    回来，使下一帧的 pass 1 看到它所承诺的布局（D3D12：DEPTH_WRITE）。
    //    三张图像都在 CreateGbufferTargets() 里一次性从 UNDEFINED 迁到
    //    各自的 render pass 布局，使第一帧 pass 以 initialLayout 承诺的布局开始
    //    （D3D12：资源创建时就处于 RENDER_TARGET / DEPTH_WRITE 状态）。
    // =======================================================================
    void CreateGbufferRenderPass() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription colorAttachments[kGbufferTargetCount]{};
        colorAttachments[0].format = kAlbedoFormat;
        colorAttachments[1].format = kNormalFormat;
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            VkAttachmentDescription& color = colorAttachments[i];
            color.samples = VK_SAMPLE_COUNT_1_BIT;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearRenderTargetView(kAlbedoClear / kNormalClear)
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // 保留结果：pass 2 要采样这些图像
            color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }

        VkAttachmentDescription depth{};
        depth.format = kDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // ClearDepthStencilView(1.0f)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // 保留结果：pass 2 把它作为 gDepth（t2）采样
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRefs[kGbufferTargetCount]{};
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            colorRefs[i].attachment = i; // render pass 索引 = framebuffer 索引 = m_color*Views[i]
            colorRefs[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }

        VkAttachmentReference depthRef{};
        depthRef.attachment = kGbufferTargetCount; // 索引 2
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        // MRT subpass：pColorAttachments 指向两个引用；PS 的 SV_Target0 -> 索引 0（albedo），
        // SV_Target1 -> 索引 1（normal）。D3D12 对应：OMSetRenderTargets(2, {albedo, normal})。
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = kGbufferTargetCount;
        subpass.pColorAttachments = colorRefs;
        subpass.pDepthStencilAttachment = &depthRef;

        // 两个依赖，与 render_to_texture 相同的一对再加上深度写入位：
        //   external -> subpass 0 : 该 pass 的颜色与深度写入等待
        //                           COLOR_ATTACHMENT_OUTPUT / 片元测试，以及附件迁入其附件
        //                           布局的布局迁移。
        //   subpass 0 -> external : 该 pass 的每次颜色/深度写入（包括
        //                           LATE_FRAGMENT_TESTS 里的深度写入，pass 2 会把它作为采样图像读取）
        //                           都对 FRAGMENT_SHADER 读取以及下一帧的
        //                           COLOR_ATTACHMENT_OUTPUT 写入可见，这正是
        //                           vkCmdEndRenderPass 之后手动 barrier 所迁移的。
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

        const VkAttachmentDescription attachments[kGbufferTargetCount + 1] = {
            colorAttachments[0], colorAttachments[1], depth};
        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = kGbufferTargetCount + 1;
        info.pAttachments = attachments;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        info.dependencyCount = 2;
        info.pDependencies = dependencies;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_gbufferRenderPass));
    }

    // =======================================================================
    // 2. G-buffer 图像（albedo + normal + depth），每张图像两个视图，单个
    //    framebuffer，以及一次性到 render pass 布局的布局迁移。
    // =======================================================================
    void CreateGbufferTargets() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

        // --- albedo + normal 颜色图像：COLOR_ATTACHMENT_BIT | SAMPLED_BIT ---
        const VkFormat colorFormats[kGbufferTargetCount] = {kAlbedoFormat, kNormalFormat};
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            VkImageCreateInfo colorInfo{};
            colorInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            colorInfo.imageType = VK_IMAGE_TYPE_2D;
            colorInfo.format = colorFormats[i];
            colorInfo.extent = {extent.width, extent.height, 1};
            colorInfo.mipLevels = 1;
            colorInfo.arrayLayers = 1;
            colorInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            colorInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            colorInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            colorInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            colorInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(device, &colorInfo, nullptr, &m_colorImages[i]));

            VkMemoryRequirements colorRequirements{};
            vkGetImageMemoryRequirements(device, m_colorImages[i], &colorRequirements);
            VkMemoryAllocateInfo colorAlloc{};
            colorAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            colorAlloc.allocationSize = colorRequirements.size;
            colorAlloc.memoryTypeIndex = FindMemoryType(physical, colorRequirements.memoryTypeBits,
                                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(device, &colorAlloc, nullptr, &m_colorMemories[i]));
            VK_CHECK(vkBindImageMemory(device, m_colorImages[i], m_colorMemories[i], 0));

            // 同一张图像上的两个视图（D3D12：RTV + SRV）。格式/aspect/level 相同；刻意保留
            // 为两个独立对象，让代码读起来像 D3D12 对称端（一个视图给附件，
            // 一个视图给描述符），也便于以后各自独立变化。
            auto makeColorView = [device, &colorFormats, i](VkImage image, VkImageView& outView) {
                VkImageViewCreateInfo viewInfo{};
                viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                viewInfo.image = image;
                viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
                viewInfo.format = colorFormats[i];
                viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                viewInfo.subresourceRange.baseMipLevel = 0;
                viewInfo.subresourceRange.levelCount = 1;
                viewInfo.subresourceRange.baseArrayLayer = 0;
                viewInfo.subresourceRange.layerCount = 1;
                VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
            };
            makeColorView(m_colorImages[i], m_colorAttachmentViews[i]);
            makeColorView(m_colorImages[i], m_colorSampledViews[i]);
        }

        // --- 深度图像：D32_SFLOAT，深度附件 + 可采样（采样视图就是同一个
        //     D32_SFLOAT / DEPTH aspect 的视图；采样时深度在 .r 里返回）---
        VkImageCreateInfo depthInfo{};
        depthInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthInfo.imageType = VK_IMAGE_TYPE_2D;
        depthInfo.format = kDepthFormat;
        depthInfo.extent = {extent.width, extent.height, 1};
        depthInfo.mipLevels = 1;
        depthInfo.arrayLayers = 1;
        depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        depthInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthInfo, nullptr, &m_depthImage));

        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device, m_depthImage, &depthRequirements);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthRequirements.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_depthMemory));
        VK_CHECK(vkBindImageMemory(device, m_depthImage, m_depthMemory, 0));

        auto makeDepthView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kDepthFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeDepthView(m_depthImage, m_depthAttachmentView); // framebuffer 附件（"DSV"）
        makeDepthView(m_depthImage, m_depthSampledView);    // 光照描述符 binding 2（"SRV"）

        // --- 唯一的 G-buffer framebuffer：附件顺序 = render pass 索引 {0, 1, 2} ---
        const VkImageView attachments[kGbufferTargetCount + 1] = {
            m_colorAttachmentViews[0], m_colorAttachmentViews[1], m_depthAttachmentView};
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_gbufferRenderPass;
        fbInfo.attachmentCount = kGbufferTargetCount + 1;
        fbInfo.pAttachments = attachments;
        fbInfo.width = extent.width;
        fbInfo.height = extent.height;
        fbInfo.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_gbufferFramebuffer));

        // --- 一次性布局迁移：UNDEFINED -> render pass 的 initialLayout ---
        // G-buffer render pass 对颜色附件声明 initialLayout = COLOR_ATTACHMENT_OPTIMAL，
        // 对深度声明 DEPTH_STENCIL_ATTACHMENT_OPTIMAL，所以第一个 pass 之前
        // 每张图像必须真的处于那个布局。D3D12 通过以 RENDER_TARGET / DEPTH_WRITE
        // 状态创建资源免费获得这一点；Vulkan 图像总是从 UNDEFINED 开始，
        // 需要显式 barrier。一次性命令缓冲 + 队列等待，与
        // texture_sampling / render_to_texture 的纹理上传相同的辅助模式。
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
        for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
            RecordImageBarrier(initCmd, m_colorImages[i], VK_IMAGE_ASPECT_COLOR_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        }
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

        LOG_INFO("[DeferredMRT] G-buffer %ux%u albedo R8G8B8A8_UNORM + normal R16G16B16A16_SFLOAT + D32_SFLOAT depth ready "
                 "(VkImage COLOR_ATTACHMENT|DEPTH_STENCIL_ATTACHMENT + SAMPLED; attachment + sampled views); "
                 "lighting sampler POINT+CLAMP",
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
    // 4. 光照采样器：min/mag POINT，mipmap POINT，U/V/W 上 CLAMP_TO_EDGE。
    // D3D12 把同样的东西作为静态采样器烘焙进光照根签名
    // （D3D12_FILTER_MIN_MAG_MIP_POINT，U/V/W 上 CLAMP，MaxAnisotropy 1，COMPARISON_FUNC_NEVER，
    // LOD bias 0，MinLOD 0，MaxLOD = D3D12_FLOAT32_MAX，BORDER_COLOR_OPAQUE_BLACK）。
    // 为什么用 POINT + CLAMP：pass 2 是对 1280x720 G-buffer texel 的 1:1 全屏查找
    // （一个屏幕像素 = 一个 texel 中心），最近点过滤能精确还原渲染出的 texel，
    // 而 CLAMP 把全屏三角形在边缘处超出 [0, 1] 的 uv 夹回边界。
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
    // 5. 光照 pass 的描述符集 layout + 池 + 集：
    //      binding 0: SAMPLED_IMAGE (gAlbedo, t0)   FRAGMENT
    //      binding 1: SAMPLED_IMAGE (gNormal, t1)   FRAGMENT
    //      binding 2: SAMPLED_IMAGE (gDepth,  t2)   FRAGMENT
    //      binding 3: SAMPLER       (gSampler, s0)  FRAGMENT
    //    与 render_to_texture 相同的分离式 SAMPLED_IMAGE / SAMPLER 绑定（deferred_mrt_lighting.hlsl
    //    声明了三个纹理 + 一个采样器，dxc 会生成 OpTypeImage / OpTypeSampler 变量
    //    位于 [[vk::binding(0..2, 0)]] / [[vk::binding(3, 0)]]）。
    //    D3D12 对应：shader 可见表里的 t0..t2 SRV 描述符 + 静态采样器 s0。
    //    在 Init 里写入一次（G-buffer 视图和采样器从不变化），每帧用
    //    vkCmdBindDescriptorSets 绑定；D3D12 同样只创建一次 SRV + 采样器。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

        VkDescriptorSetLayoutBinding bindings[4]{};
        for (uint32_t i = 0; i < 3; ++i) {
            bindings[i].binding = i;
            bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; // 只有像素着色器对 G-buffer 采样
        }
        bindings[3].binding = 3;
        bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[3].descriptorCount = 1;
        bindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 4;
        layoutInfo.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

        VkDescriptorPoolSize poolSizes[2]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSizes[0].descriptorCount = 3; // albedo、normal、depth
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

        // 光照 pass 读取的三个采样视图（D3D12：t0 albedo、t1 normal、t2 depth SRV）。
        const VkImageView sampledViews[3] = {
            m_colorSampledViews[0], // t0 gAlbedo
            m_colorSampledViews[1], // t1 gNormal
            m_depthSampledView,     // t2 gDepth
        };
        VkDescriptorImageInfo imageInfos[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            imageInfos[i].sampler = VK_NULL_HANDLE; // SAMPLED_IMAGE 下忽略
            imageInfos[i].imageView = sampledViews[i];
            imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // 与 pass 2 前后的 barrier 一致
        }

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // SAMPLER 下忽略 imageView / imageLayout

        VkWriteDescriptorSet writes[4]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = m_descriptorSet;
            writes[i].dstBinding = i;
            writes[i].dstArrayElement = 0;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            writes[i].pImageInfo = &imageInfos[i];
        }
        writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[3].dstSet = m_descriptorSet;
        writes[3].dstBinding = 3;
        writes[3].dstArrayElement = 0;
        writes[3].descriptorCount = 1;
        writes[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[3].pImageInfo = &samplerInfo;
        vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
    }

    // =======================================================================
    // 6. 两个 pipeline，每个 pass 一个。
    //    G-buffer pipeline : 针对 m_gbufferRenderPass；VertexPC 输入（binding 0，步长 24，
    //                        location 0 = POSITION、1 = COLOR）；layout = 仅 push constants
    //                        （128 字节，VERTEX | FRAGMENT，b0 {mvp, world}）；BACK 剔除 + CCW
    //                        正面 + LESS 深度测试/写入；两个颜色混合附件（均
    //                        关闭混合，RGBA 写入）—— 每个 MRT 目标一个。
    //    Lighting pipeline : 针对 VkContext 自带的 RenderPass()（交换链格式，CLEAR，最终
    //                        PRESENT_SRC_KHR）；空顶点输入（只有 SV_VertexID）；剔除 NONE；
    //                        深度测试/写入关闭；layout = 描述符集 0，无 push constants。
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

        // 两个 pipeline 共用的状态 --------------------------------
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        // 负高度 viewport：与 depth_test / texture_sampling /
        // render_to_texture / instancing 相同的 Y 翻转。它让 G-buffer 图像与 D3D12
        // 的左上角原点朝向一致，于是光照 pass（同样的负高度 viewport）
        // 按 D3D12 的顺序采样它们，并在不翻转任何 UV 的情况下把后备缓冲正向写出。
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

        // -------- G-buffer pipeline（立方体 -> albedo + normal MRT + D32 深度）--------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_gbuffer.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_gbuffer.ps.spv");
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

            // 顶点输入：binding 0，步长 24（common::VertexPC），location 0 = POSITION
            // （R32G32B32_SFLOAT @ 0），1 = COLOR（R32G32B32_SFLOAT @ 12）—— 即 dxc
            // 在 deferred_mrt_gbuffer.hlsl 的 VSInput 声明顺序里分配的 location。
            // D3D12 对应：common::VertexPCInputLayout()。
            const VkVertexInputBindingDescription binding =
                common::VertexBindingDescription(sizeof(common::VertexPC));
            const auto attributes = common::VertexPCAttributes();
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 1;
            vertexInput.pVertexBindingDescriptions = &binding;
            vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
            vertexInput.pVertexAttributeDescriptions = attributes.data();

            // 光栅化：与 depth_test 相同的实测绕序规则：面从外侧看为 CCW，
            // 负高度 viewport 抵消了 Vulkan 的 Y 向下 NDC，所以
            // frontFace = COUNTER_CLOCKWISE + cullMode = BACK 剔除正确的面
            // （D3D12：CullMode = BACK，FrontCounterClockwise = TRUE）。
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

            // MRT 混合状态：每个颜色附件一个 VkPipelineColorBlendAttachmentState
            // （attachmentCount = 2），都关闭混合并启用 RGBA 写入。
            // D3D12 对应：BlendState.RenderTarget[0..1]，BlendEnable = FALSE。
            VkPipelineColorBlendAttachmentState blendAttachments[kGbufferTargetCount]{};
            for (uint32_t i = 0; i < kGbufferTargetCount; ++i) {
                blendAttachments[i].blendEnable = VK_FALSE;
                blendAttachments[i].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                blendAttachments[i].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                blendAttachments[i].colorBlendOp = VK_BLEND_OP_ADD;
                blendAttachments[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blendAttachments[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                blendAttachments[i].alphaBlendOp = VK_BLEND_OP_ADD;
                blendAttachments[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            }
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = kGbufferTargetCount;
            blend.pAttachments = blendAttachments;

            // G-buffer pipeline layout = D3D12 G-buffer 根签名：只有 push constants，无
            // 描述符集（mvp + world 经 push constants 传入），128 字节同时被
            // 顶点着色器（mvp）与像素着色器（world，用于面法线）读取。
            VkPushConstantRange pushRange{};
            pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
            pushRange.offset = 0;
            pushRange.size = sizeof(FrameData);
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 0;
            layoutInfo.pSetLayouts = nullptr;
            layoutInfo.pushConstantRangeCount = 1;
            layoutInfo.pPushConstantRanges = &pushRange;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_gbufferPipelineLayout));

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
            info.layout = m_gbufferPipelineLayout;
            info.renderPass = m_gbufferRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_gbufferPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        // -------- lighting pipeline（全屏三角形：G-buffer + 深度 -> 后备缓冲）--------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_lighting.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/deferred_mrt_lighting.ps.spv");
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
            // 三角形，所以不绑定顶点缓冲，也不声明任何 binding/attribute
            // （D3D12：InputLayout = {nullptr, 0}）。
            VkPipelineVertexInputStateCreateInfo vertexInput{};
            vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vertexInput.vertexBindingDescriptionCount = 0;
            vertexInput.pVertexBindingDescriptions = nullptr;
            vertexInput.vertexAttributeDescriptionCount = 0;
            vertexInput.pVertexAttributeDescriptions = nullptr;

            // 剔除 NONE：全屏三角形的绕序取决于 Y 翻转，而且无关紧要，
            // 因为它必须始终覆盖整个视口（D3D12：D3D12_CULL_MODE_NONE）。
            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

            // 光照 pass 完全没有深度缓冲（VkContext 的 render pass 没有深度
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

            // Lighting pipeline layout = D3D12 光照根签名：描述符集 0（三个
            // 采样图像 + 采样器），无 push constants。
            VkPipelineLayoutCreateInfo layoutInfo{};
            layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &m_descriptorSetLayout;
            layoutInfo.pushConstantRangeCount = 0;
            layoutInfo.pPushConstantRanges = nullptr;
            VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_lightingPipelineLayout));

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
            info.layout = m_lightingPipelineLayout;
            // VkContext 自带的 render pass：颜色附件 = 交换链格式，loadOp CLEAR，
            // initialLayout UNDEFINED，finalLayout PRESENT_SRC_KHR —— 每个简单示例
            // 都往其中画的同一个 pass，这里复用于光照 pass（D3D12 用后备缓冲 RTV）。
            info.renderPass = m_context->RenderPass();
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_lightingPipeline));

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }

        LOG_INFO("VkPipeline created (G-buffer pass -> 2 MRT attachments R8G8B8A8_UNORM + R16G16B16A16_SFLOAT + D32_SFLOAT depth, back-face culling; "
                 "lighting pass -> back buffer, 3 sampled images + POINT/CLAMP sampler, no depth)");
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
    // 指定 aspect 的一个 mip 层 / 数组层。与 render_to_texture 相同的辅助函数，只是
    // 把 aspect 作为参数传入，因为 G-buffer 深度图像要通过 DEPTH aspect 迁移。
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

    // G-buffer pass：render pass、两个颜色图像 + 深度图像、每张两个视图、一个 framebuffer。
    VkRenderPass m_gbufferRenderPass = VK_NULL_HANDLE;
    VkImage m_colorImages[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory m_colorMemories[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView m_colorAttachmentViews[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView m_colorSampledViews[kGbufferTargetCount] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImage m_depthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
    VkImageView m_depthAttachmentView = VK_NULL_HANDLE;
    VkImageView m_depthSampledView = VK_NULL_HANDLE;
    VkFramebuffer m_gbufferFramebuffer = VK_NULL_HANDLE;

    // 场景立方体几何。
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // 光照 pass：采样器 + 描述符集 0（albedo、normal、depth + 采样器）。
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    // 两个 pipeline，每个 pass 一个。
    VkPipelineLayout m_gbufferPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_gbufferPipeline = VK_NULL_HANDLE;
    VkPipelineLayout m_lightingPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_lightingPipeline = VK_NULL_HANDLE;
};

} // 命名空间 demo