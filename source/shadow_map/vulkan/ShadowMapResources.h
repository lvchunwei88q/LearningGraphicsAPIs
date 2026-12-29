// ---------------------------------------------------------------------------
// [阴影贴图] Vulkan 资源 —— 创建与一次性设置
//
// 从 ShadowMapDemo.h 拆出（与 RenderToTextureResources.h 同一模式）：本文件负责
// Init() 中一次性创建的所有对象，以及两个后端共用的静态场景描述；
// ShadowMapDemo.h 负责录制每帧的两个 pass。
//
// 本示例相比之前的 demo 新增：
//   1. 一个仅深度的 pass：从光源视角把场景渲染进离屏深度
//      纹理（阴影贴图）：1024x1024 D32_SFLOAT，清屏 1.0，深度测试 LESS，
//      深度写入开启，无颜色目标。光源是一盏平行光，建模为
//      正交相机：lightViewProj = Orthographic(...) * LookAt(lightEye, target, up)。
//   2. 同一张深度纹理在主 pass 中作为 sampled image、通过比较采样器读回：
//      像素着色器把自己的光源空间深度与阴影贴图中存的深度做比较
//      （SampleCmpLevelZero），固定 3x3 PCF 核。
//
// 新概念的 D3D12 <-> Vulkan 对照：
//   D32_FLOAT 阴影纹理（DEFAULT 堆）+ DSV + R32_FLOAT SRV
//                                       <-> VkImage（VK_FORMAT_D32_SFLOAT，DEPTH_STENCIL_ATTACHMENT |
//                                           SAMPLED 用途）+ 深度附件 VkImageView + 采样
//                                           VkImageView（同一图像，两个视图）
//   D3D12_RESOURCE_STATE_DEPTH_WRITE               <-> VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE     <-> VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
//   仅深度 PSO（仅 VS，NumRenderTargets=0）        <-> 只有一个顶点阶段的图形 pipeline
//                                                      且没有颜色附件
//   静态比较采样器 s0（LESS_EQUAL，POINT，CLAMP）
//                                       <-> VkSampler compareEnable = VK_TRUE，
//                                           compareOp = VK_COMPARE_OP_LESS_OR_EQUAL，
//                                           NEAREST 滤波，U/V/W 上 CLAMP_TO_EDGE
//   b0 root constants（48 个 DWORD = 192 字节）    <-> 192 字节 push constant 块，
//                                                      VK_SHADER_STAGE_VERTEX_BIT
//   两个 PSO 共用一个 root signature               <-> 一个 VkPipelineLayout（set 0 + push constants）
//                                                      供两个 pipeline 共用；阴影 pipeline
//                                                      只是从不绑定 set 0
//
// 阴影贴图的资源时间线（一张图像、两个视图、两种角色）：
//   创建时                     : VK_IMAGE_LAYOUT_UNDEFINED
//   第 1 帧 pass 1 之前        : UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL（一次 barrier）
//   阴影 pass（pass 1）        : 经附件视图写入深度（先清屏为 1.0），
//                                结束时处于 DEPTH_STENCIL_ATTACHMENT_OPTIMAL（finalLayout）
//   barrier                    : DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   主 pass（pass 2）          : 作为 set 0 binding 0（SAMPLED_IMAGE）读取，使用比较
//                                采样器（set 0 binding 1）
//   下一帧 pass 1 之前         : SHADER_READ_ONLY_OPTIMAL -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL
//   所以第 1 帧之后每帧有两次阴影贴图 barrier，与 D3D12 的
//   DEPTH_WRITE -> PIXEL_SHADER_RESOURCE -> DEPTH_WRITE 一对完全对应。
//
// 跨后端逐像素一致契约（与 source/shadow_map/d3d12/ShadowMapResources.h 相同）：
//   * 场景几何：相同的 ShadowVertex { position, color, normal }（36 字节）顶点流，由下面的
//     BuildShadowScene() 生成 —— 从 D3D12 孪生实现原样拷贝。
//   * 光源参数：下面的 kLightEye / kLightTarget / kLightUp / kLightOrthoHalfExtent / kLightNear /
//     kLightFar；shaders/shadow_map.hlsl 把求得的方向镜像为 kLightDir。
//   * 相机：LookAt({4.5, 4.5, 6.5}, {0.0, 0.8, 0.0}, {0, 1, 0})，Perspective(0.9, aspect, 0.1, 100)。
//   * 每物体 world 矩阵：见 ShadowMapDemo.h 的 RenderFrame（地面单位矩阵；旋转立方体
//     Translate(0,1,0) * RotateY(time * 0.8)；柱子 Translate(-2.4,1.5,0.4)；盒子 Translate(2.4,0.6,-1.4)）。
//   * 绘制列表：ground、cube、pillar、box —— 每个 pass 按此顺序 4 次索引绘制。
//   * 阴影 pass：1024x1024 D32_SFLOAT 清屏 1.0，LESS + 写入开启，剔除 BACK，正面 CCW，
//     不使用光栅器深度偏移（偏移量以常量形式放在主 pass 像素着色器里）。
//   * Viewport：两个 pass 都用负高度（项目的 Vulkan Y 翻转）。在阴影 pass 中它让
//     光源 NDC y = +1 落到 texel 行 0 = 纹理 v = 0，正好符合共享
//     像素着色器的 uv = (x * 0.5 + 0.5, 0.5 - y * 0.5) 预期。
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "CommonMath.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "VkContext.h"
#include "Vertex.h"

namespace demo {

// ---------------------------------------------------------------------------
// 场景顶点格式（本 demo 本地定义，保持 common/Vertex.h 不动）：
//   position : float3  偏移 0     -> HLSL POSITION，Vk location 0
//   color    : float3  偏移 12    -> HLSL COLOR，   Vk location 1
//   normal   : float3  偏移 24    -> HLSL NORMAL，  Vk location 2
// 36 字节紧密排列。D3D12 孪生：ShadowMapResources.h 的 ShadowVertex。
// ---------------------------------------------------------------------------
struct ShadowVertex {
    float position[3];
    float color[3];
    float normal[3];
};
static_assert(sizeof(ShadowVertex) == 36, "ShadowVertex must stay tightly packed at 36 bytes");

// ---------------------------------------------------------------------------
// 光源参数（CPU 侧）。数值必须与 shaders/shadow_map.hlsl 的 kLightDir 保持一致：
//   指向光源的方向 = normalize(eye - target) = normalize(-4, 6.5, 2.5)
//                  = (-0.498059, 0.809345, 0.311286)
// 正交半边长 6 覆盖从光源看过去的整块 8x8 地面。
// ---------------------------------------------------------------------------
inline constexpr float kLightEye[3] = {-4.0f, 7.0f, 2.5f};
inline constexpr float kLightTarget[3] = {0.0f, 0.5f, 0.0f};
inline constexpr float kLightUp[3] = {0.0f, 1.0f, 0.0f};
inline constexpr float kLightOrthoHalfExtent = 6.0f;
inline constexpr float kLightNear = 1.0f;
inline constexpr float kLightFar = 20.0f;
inline constexpr uint32_t kShadowMapSize = 1024;

// 按项目行主序/列向量约定（v' = M * v）的平移矩阵：
// 平移量放在最后一列，与 CommonMath.h 中 TransformPoint() 的用法完全一致。
inline common::float4x4 Translation(float x, float y, float z) {
    common::float4x4 r = common::Identity();
    r.m[0][3] = x;
    r.m[1][3] = y;
    r.m[2][3] = z;
    return r;
}

// 深度范围为 [0, 1] 的右手正交投影（D3D12 与 Vulkan 裁剪空间）：
//   x' = 2x/(r-l) - (r+l)/(r-l)
//   y' = 2y/(t-b) - (t+b)/(t-b)
//   z' = (-z_view - n) / (f - n)      （视图朝 -Z 看，所以可见 z_view 在 [-f, -n]）
// 从 D3D12 孪生实现原样拷贝（冻结契约；CommonMath.h 没有 Orthographic()）。
inline common::float4x4 Orthographic(float left, float right, float bottom, float top,
                                     float nearZ, float farZ) {
    common::float4x4 r{};
    r.m[0][0] = 2.0f / (right - left);
    r.m[0][3] = -(right + left) / (right - left);
    r.m[1][1] = 2.0f / (top - bottom);
    r.m[1][3] = -(top + bottom) / (top - bottom);
    r.m[2][2] = -1.0f / (farZ - nearZ);
    r.m[2][3] = -nearZ / (farZ - nearZ);
    r.m[3][3] = 1.0f;
    return r;
}

// 两个 pass 和两个后端必须一致的光源矩阵：
//   lightViewProj = Orthographic(left, right, bottom, top, near, far) * LookAt(eye, target, up)
inline common::float4x4 LightViewProjection() {
    const common::float4x4 view = common::LookAt({kLightEye[0], kLightEye[1], kLightEye[2]},
                                                 {kLightTarget[0], kLightTarget[1], kLightTarget[2]},
                                                 {kLightUp[0], kLightUp[1], kLightUp[2]});
    const common::float4x4 projection =
        Orthographic(-kLightOrthoHalfExtent, kLightOrthoHalfExtent,
                     -kLightOrthoHalfExtent, kLightOrthoHalfExtent, kLightNear, kLightFar);
    return common::Multiply(projection, view);
}

// ---------------------------------------------------------------------------
// 两个后端共用的静态场景描述（纯数据，不含图形 API 类型）。
// 从 D3D12 孪生实现原样拷贝，确保两边上传完全相同的缓冲。
//
// 四个物体，两个 pass 都按此顺序绘制：
//   0 地面          : y = 0 的四边形，x/z 在 [-4, 4]，法线 (0, 1, 0)，从上往下看为 CCW
//   1 旋转立方体    : 以原点为中心的单位立方体（半边 1），各面颜色不同，
//                     由 world 矩阵绕 Y 轴旋转并抬到 y = 1（贴在地面上）
//   2 柱子          : 高静态盒，半边 (0.55, 1.5, 0.55)，位于 (-2.4, 1.5, 0.4)
//   3 低盒          : 静态盒，半边 (0.8, 0.6, 0.8)，位于 (2.4, 0.6, -1.4)
// ---------------------------------------------------------------------------
struct ShadowObjectRange {
    std::uint32_t firstIndex = 0; // offset into ShadowSceneData::indices
    std::uint32_t indexCount = 0;
};

struct ShadowSceneData {
    std::vector<ShadowVertex> vertices;
    std::vector<std::uint16_t> indices;
    ShadowObjectRange objects[4];
};

// 追加一个平面四边形：4 个顶点（四个顶点法线与颜色相同）+ 2 个三角形。
// corners[] 必须从外侧看为逆时针（cross(b-a, c-a) = 朝外的法线）。
inline void AppendQuadFace(std::vector<ShadowVertex>& vertices, std::vector<std::uint16_t>& indices,
                           const float corners[4][3], const float normal[3], const float color[3]) {
    const std::uint16_t base = static_cast<std::uint16_t>(vertices.size());
    for (int i = 0; i < 4; ++i) {
        ShadowVertex vertex{};
        std::memcpy(vertex.position, corners[i], sizeof(vertex.position));
        std::memcpy(vertex.color, color, sizeof(vertex.color));
        std::memcpy(vertex.normal, normal, sizeof(vertex.normal));
        vertices.push_back(vertex);
    }
    const std::uint16_t tri[6] = {
        base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2),
        base, static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3),
    };
    indices.insert(indices.end(), tri, tri + 6);
}

// 追加一个以原点为中心、半边为 (hx, hy, hz) 的封闭轴对齐盒：
// 6 个面 x 4 个顶点 = 24 个顶点（每面独占自己的顶点，因此法线/颜色按面平坦
// 插值），36 个索引。每个面从外侧看都是 CCW。faceColor[6] 按
// +X、-X、+Y、-Y、+Z、-Z 的顺序为每个面指定一种 RGB 颜色。
inline void AppendBox(std::vector<ShadowVertex>& vertices, std::vector<std::uint16_t>& indices,
                      float hx, float hy, float hz, const float faceColor[6][3]) {
    const float px[4][3] = {{hx, -hy, hz}, {hx, -hy, -hz}, {hx, hy, -hz}, {hx, hy, hz}};
    const float nx[4][3] = {{-hx, -hy, -hz}, {-hx, -hy, hz}, {-hx, hy, hz}, {-hx, hy, -hz}};
    const float py[4][3] = {{-hx, hy, hz}, {hx, hy, hz}, {hx, hy, -hz}, {-hx, hy, -hz}};
    const float ny[4][3] = {{-hx, -hy, -hz}, {hx, -hy, -hz}, {hx, -hy, hz}, {-hx, -hy, hz}};
    const float pz[4][3] = {{-hx, -hy, hz}, {hx, -hy, hz}, {hx, hy, hz}, {-hx, hy, hz}};
    const float nz[4][3] = {{hx, -hy, -hz}, {-hx, -hy, -hz}, {-hx, hy, -hz}, {hx, hy, -hz}};
    const float nPX[3] = {1.0f, 0.0f, 0.0f};
    const float nNX[3] = {-1.0f, 0.0f, 0.0f};
    const float nPY[3] = {0.0f, 1.0f, 0.0f};
    const float nNY[3] = {0.0f, -1.0f, 0.0f};
    const float nPZ[3] = {0.0f, 0.0f, 1.0f};
    const float nNZ[3] = {0.0f, 0.0f, -1.0f};

    AppendQuadFace(vertices, indices, px, nPX, faceColor[0]);
    AppendQuadFace(vertices, indices, nx, nNX, faceColor[1]);
    AppendQuadFace(vertices, indices, py, nPY, faceColor[2]);
    AppendQuadFace(vertices, indices, ny, nNY, faceColor[3]);
    AppendQuadFace(vertices, indices, pz, nPZ, faceColor[4]);
    AppendQuadFace(vertices, indices, nz, nNZ, faceColor[5]);
}

inline ShadowSceneData BuildShadowScene() {
    ShadowSceneData scene;

    // 0. 地面：单个 y = 0 四边形，x/z 在 [-4, 4]，浅中性灰。
    const float groundColor[3] = {0.52f, 0.52f, 0.55f};
    const float groundNormal[3] = {0.0f, 1.0f, 0.0f};
    const float groundCorners[4][3] = {
        {-4.0f, 0.0f, 4.0f}, {4.0f, 0.0f, 4.0f}, {4.0f, 0.0f, -4.0f}, {-4.0f, 0.0f, -4.0f}};
    scene.objects[0].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendQuadFace(scene.vertices, scene.indices, groundCorners, groundNormal, groundColor);
    scene.objects[0].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[0].firstIndex;

    // 1. 旋转立方体：以原点为中心的单位立方体；每面一种颜色（+X、-X、+Y、-Y、+Z、-Z）。
    const float cubeColors[6][3] = {
        {0.85f, 0.35f, 0.30f}, // +X 红
        {0.35f, 0.75f, 0.40f}, // -X 绿
        {0.85f, 0.78f, 0.38f}, // +Y 黄
        {0.45f, 0.45f, 0.50f}, // -Y 灰（看不到）
        {0.35f, 0.55f, 0.85f}, // +Z 蓝
        {0.72f, 0.45f, 0.78f}, // -Z 紫
    };
    scene.objects[1].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendBox(scene.vertices, scene.indices, 1.0f, 1.0f, 1.0f, cubeColors);
    scene.objects[1].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[1].firstIndex;

    // 2. 柱子：橙色高盒（1.1 x 3.0 x 1.1 世界单位）。
    const float pillarColor[3] = {0.82f, 0.56f, 0.30f};
    const float pillarColors[6][3] = {{pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0] * 1.1f, pillarColor[1] * 1.1f, pillarColor[2] * 1.1f},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]},
                                      {pillarColor[0], pillarColor[1], pillarColor[2]}};
    scene.objects[2].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendBox(scene.vertices, scene.indices, 0.55f, 1.5f, 0.55f, pillarColors);
    scene.objects[2].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[2].firstIndex;

    // 3. 低盒：青色盒（1.6 x 1.2 x 1.6 世界单位）。
    const float boxColor[3] = {0.32f, 0.66f, 0.68f};
    const float boxColors[6][3] = {{boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0] * 1.1f, boxColor[1] * 1.1f, boxColor[2] * 1.1f},
                                   {boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0], boxColor[1], boxColor[2]},
                                   {boxColor[0], boxColor[1], boxColor[2]}};
    scene.objects[3].firstIndex = static_cast<std::uint32_t>(scene.indices.size());
    AppendBox(scene.vertices, scene.indices, 0.8f, 0.6f, 0.8f, boxColors);
    scene.objects[3].indexCount = static_cast<std::uint32_t>(scene.indices.size()) - scene.objects[3].firstIndex;

    return scene;
}

class ShadowMapResources {
public:
    static constexpr VkFormat kShadowMapFormat = VK_FORMAT_D32_SFLOAT; // D3D12：DXGI_FORMAT_D32_FLOAT
    static constexpr VkFormat kSceneDepthFormat = VK_FORMAT_D32_SFLOAT;

    // push constant 块，192 字节，必须与两份共享 HLSL 里的 ShadowConstants 一致：
    //   struct ShadowConstants { float4x4 viewProj; float4x4 lightViewProj; float4x4 world; };
    // D3D12 root constants <-> Vulkan push constants（两者都把字节内联在命令流里）。
    struct ShadowConstants {
        common::float4x4 viewProj;      // camera view * projection (main pass VS)
        common::float4x4 lightViewProj; // light view * orthographic (shadow pass VS + main pass VS)
        common::float4x4 world;         // per-object model matrix (both VS)
    };
    static_assert(sizeof(ShadowConstants) == 192, "ShadowConstants must stay 192 bytes (48 DWORDs)");

    void Init(vk::Context& context) {
        m_context = &context;
        CreateShadowMap();
        CreateShadowRenderPassAndFramebuffer();
        CreateMainRenderPassAndFramebuffers();
        CreateSceneGeometry();
        CreateSampler();
        CreateDescriptorResources();
        CreatePipelines();
    }

    void Shutdown() {
        VkDevice device = m_context ? m_context->Device() : VK_NULL_HANDLE;
        if (device == VK_NULL_HANDLE) {
            return;
        }

        // 销毁顺序与创建顺序严格相反。
        if (m_mainPipeline) vkDestroyPipeline(device, m_mainPipeline, nullptr);
        if (m_shadowPipeline) vkDestroyPipeline(device, m_shadowPipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        if (m_descriptorPool) vkDestroyDescriptorPool(device, m_descriptorPool, nullptr); // 同时释放 m_descriptorSet
        if (m_descriptorSetLayout) vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, nullptr);
        if (m_sampler) vkDestroySampler(device, m_sampler, nullptr);

        if (m_vertexBuffer) vkDestroyBuffer(device, m_vertexBuffer, nullptr);
        if (m_vertexMemory) vkFreeMemory(device, m_vertexMemory, nullptr);
        if (m_indexBuffer) vkDestroyBuffer(device, m_indexBuffer, nullptr);
        if (m_indexMemory) vkFreeMemory(device, m_indexMemory, nullptr);

        for (VkFramebuffer framebuffer : m_mainFramebuffers) {
            if (framebuffer) vkDestroyFramebuffer(device, framebuffer, nullptr);
        }
        for (VkImageView view : m_colorViews) {
            if (view) vkDestroyImageView(device, view, nullptr);
        }
        if (m_sceneDepthView) vkDestroyImageView(device, m_sceneDepthView, nullptr);
        if (m_sceneDepthImage) vkDestroyImage(device, m_sceneDepthImage, nullptr);
        if (m_sceneDepthMemory) vkFreeMemory(device, m_sceneDepthMemory, nullptr);
        if (m_mainRenderPass) vkDestroyRenderPass(device, m_mainRenderPass, nullptr);

        if (m_shadowFramebuffer) vkDestroyFramebuffer(device, m_shadowFramebuffer, nullptr);
        if (m_shadowSampledView) vkDestroyImageView(device, m_shadowSampledView, nullptr);
        if (m_shadowAttachmentView) vkDestroyImageView(device, m_shadowAttachmentView, nullptr);
        if (m_shadowImage) vkDestroyImage(device, m_shadowImage, nullptr);
        if (m_shadowMemory) vkFreeMemory(device, m_shadowMemory, nullptr);
        if (m_shadowRenderPass) vkDestroyRenderPass(device, m_shadowRenderPass, nullptr);

        m_mainPipeline = VK_NULL_HANDLE;
        m_shadowPipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
        m_descriptorPool = VK_NULL_HANDLE;
        m_descriptorSet = VK_NULL_HANDLE;
        m_descriptorSetLayout = VK_NULL_HANDLE;
        m_sampler = VK_NULL_HANDLE;
        m_vertexBuffer = VK_NULL_HANDLE;
        m_vertexMemory = VK_NULL_HANDLE;
        m_indexBuffer = VK_NULL_HANDLE;
        m_indexMemory = VK_NULL_HANDLE;
        m_mainFramebuffers.clear();
        m_colorViews.clear();
        m_sceneDepthView = VK_NULL_HANDLE;
        m_sceneDepthImage = VK_NULL_HANDLE;
        m_sceneDepthMemory = VK_NULL_HANDLE;
        m_mainRenderPass = VK_NULL_HANDLE;
        m_shadowFramebuffer = VK_NULL_HANDLE;
        m_shadowSampledView = VK_NULL_HANDLE;
        m_shadowAttachmentView = VK_NULL_HANDLE;
        m_shadowImage = VK_NULL_HANDLE;
        m_shadowMemory = VK_NULL_HANDLE;
        m_shadowRenderPass = VK_NULL_HANDLE;
        m_scene = ShadowSceneData{};
        m_context = nullptr;
    }

    // --- 两个 pass 共用 ---
    VkPipelineLayout PipelineLayout() const { return m_pipelineLayout; }
    const ShadowSceneData& Scene() const { return m_scene; }
    VkBuffer VertexBuffer() const { return m_vertexBuffer; }
    VkBuffer IndexBuffer() const { return m_indexBuffer; }

    // --- 阴影 pass（pass 1：从光源渲染深度） ---
    VkPipeline ShadowPipeline() const { return m_shadowPipeline; }
    VkRenderPass ShadowRenderPass() const { return m_shadowRenderPass; }
    VkFramebuffer ShadowFramebuffer() const { return m_shadowFramebuffer; }
    VkImage ShadowMapImage() const { return m_shadowImage; }

    // --- 主 pass（pass 2：相机视角，采样阴影贴图） ---
    VkPipeline MainPipeline() const { return m_mainPipeline; }
    VkRenderPass MainRenderPass() const { return m_mainRenderPass; }
    const std::vector<VkFramebuffer>& MainFramebuffers() const { return m_mainFramebuffers; }
    VkDescriptorSet DescriptorSet() const { return m_descriptorSet; }

private:
    // =======================================================================
    // 1. 阴影贴图：1024x1024 D32_SFLOAT 设备本地图像，创建于 UNDEFINED。
    //    一张图像，两个视图：
    //      * m_shadowAttachmentView -> 阴影 pass 的深度附件（framebuffer）
    //      * m_shadowSampledView    -> 主 pass 在 set 0 binding 0 的 SAMPLED_IMAGE
    //    图像 usage 必须同时包含 DEPTH_STENCIL_ATTACHMENT_BIT（pass 1 写它）
    //    和 SAMPLED_BIT（pass 2 读它）；缺少 SAMPLED_BIT 会让描述符校验失败，
    //    并且采样结果未定义。
    // =======================================================================
    void CreateShadowMap() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kShadowMapFormat;
        imageInfo.extent = {kShadowMapSize, kShadowMapSize, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &imageInfo, nullptr, &m_shadowImage));

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, m_shadowImage, &requirements);
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = requirements.size;
        alloc.memoryTypeIndex = FindMemoryType(physical, requirements.memoryTypeBits,
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &alloc, nullptr, &m_shadowMemory));
        VK_CHECK(vkBindImageMemory(device, m_shadowImage, m_shadowMemory, 0));

        auto makeShadowView = [device](VkImage image, VkImageView& outView) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = image;
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = kShadowMapFormat;
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &outView));
        };
        makeShadowView(m_shadowImage, m_shadowAttachmentView);
        makeShadowView(m_shadowImage, m_shadowSampledView);

        LOG_INFO("[ShadowMap] %ux%u D32_SFLOAT shadow map created (depth attachment view for the shadow pass + sampled view for the main pass)",
                 kShadowMapSize, kShadowMapSize);
    }

    // =======================================================================
    // 2. 阴影 pass 的 render pass：只有一个附件（阴影贴图深度），没有颜色附件。
    //    D3D12 孪生：OMSetRenderTargets(0, nullptr, &shadowDsv) + ClearDepthStencilView(..., 1.0f)。
    //      loadOp  = CLEAR       -> 每帧从 1.0（最远）开始
    //      storeOp = STORE       -> 深度必须保留到 pass 之后；主 pass 要采样它
    //      模板操作 DONT_CARE    -> 不使用模板分量
    //      initialLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL（本帧第一次 barrier 已把它
    //                      转到这里），finalLayout 保持 DEPTH_STENCIL_ATTACHMENT_OPTIMAL；
    //                      ShadowMapDemo.h 中的显式 barrier 随后把它转到 SHADER_READ_ONLY。
    //    子 pass 的 colorAttachmentCount = 0、pColorAttachments = nullptr，并带深度引用。
    //    这里不需要子 pass 依赖：外部 -> 子 pass 的先后顺序由命令缓冲中阴影贴图
    //    读写之间的显式 barrier 表达。
    // =======================================================================
    void CreateShadowRenderPassAndFramebuffer() {
        VkDevice device = m_context->Device();

        VkAttachmentDescription depth{};
        depth.format = kShadowMapFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 0; // 深度附件是此 pass 中的附件索引 0
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 0;
        subpass.pColorAttachments = nullptr;
        subpass.pDepthStencilAttachment = &depthRef;

        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 1;
        info.pAttachments = &depth;
        info.subpassCount = 1;
        info.pSubpasses = &subpass;
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_shadowRenderPass));

        const VkImageView attachment = m_shadowAttachmentView;
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_shadowRenderPass;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &attachment;
        fbInfo.width = kShadowMapSize;
        fbInfo.height = kShadowMapSize;
        fbInfo.layers = 1;
        VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_shadowFramebuffer));
    }

    // =======================================================================
    // 3. 主 pass：独立的 render pass，两个附件 —— 交换链颜色 + 场景深度 ——
    //    与 depth_test 完全一致，用交换链图像上的视图构建。
    //    D3D12 孪生：OMSetRenderTargets(1, &rtv, &sceneDsv) + ClearRenderTargetView + ClearDepthStencilView。
    //    场景深度是窗口尺寸的 D32_SFLOAT，只用作深度附件。
    // =======================================================================
    void CreateMainRenderPassAndFramebuffers() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();
        const VkExtent2D extent = m_context->Extent();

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
        depth.format = kSceneDepthFormat;
        depth.samples = VK_SAMPLE_COUNT_1_BIT;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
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
                                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; // 阴影贴图被 PS 读取
        dependency.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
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
        VK_CHECK(vkCreateRenderPass(device, &info, nullptr, &m_mainRenderPass));

        // 场景深度资源（仅作附件）。
        VkImageCreateInfo depthImageInfo{};
        depthImageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        depthImageInfo.imageType = VK_IMAGE_TYPE_2D;
        depthImageInfo.format = kSceneDepthFormat;
        depthImageInfo.extent = {extent.width, extent.height, 1};
        depthImageInfo.mipLevels = 1;
        depthImageInfo.arrayLayers = 1;
        depthImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        depthImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        depthImageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depthImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        depthImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vkCreateImage(device, &depthImageInfo, nullptr, &m_sceneDepthImage));

        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device, m_sceneDepthImage, &depthRequirements);
        VkMemoryAllocateInfo depthAlloc{};
        depthAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAlloc.allocationSize = depthRequirements.size;
        depthAlloc.memoryTypeIndex = FindMemoryType(physical, depthRequirements.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkAllocateMemory(device, &depthAlloc, nullptr, &m_sceneDepthMemory));
        VK_CHECK(vkBindImageMemory(device, m_sceneDepthImage, m_sceneDepthMemory, 0));

        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = m_sceneDepthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = kSceneDepthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthViewInfo.subresourceRange.baseMipLevel = 0;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.baseArrayLayer = 0;
        depthViewInfo.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(device, &depthViewInfo, nullptr, &m_sceneDepthView));

        // 交换链图像上的颜色视图（与 depth_test 相同）。
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, nullptr));
        std::vector<VkImage> images(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, m_context->SwapChain(), &count, images.data()));

        m_colorViews.resize(images.size(), VK_NULL_HANDLE);
        m_mainFramebuffers.resize(images.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < images.size(); ++i) {
            VkImageViewCreateInfo viewInfo{};
            viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            viewInfo.image = images[i];
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
            viewInfo.format = m_context->SwapChainFormat();
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            viewInfo.subresourceRange.baseMipLevel = 0;
            viewInfo.subresourceRange.levelCount = 1;
            viewInfo.subresourceRange.baseArrayLayer = 0;
            viewInfo.subresourceRange.layerCount = 1;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &m_colorViews[i]));

            const VkImageView framebufferAttachments[2] = {m_colorViews[i], m_sceneDepthView};
            VkFramebufferCreateInfo fbInfo{};
            fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbInfo.renderPass = m_mainRenderPass;
            fbInfo.attachmentCount = 2;
            fbInfo.pAttachments = framebufferAttachments;
            fbInfo.width = extent.width;
            fbInfo.height = extent.height;
            fbInfo.layers = 1;
            VK_CHECK(vkCreateFramebuffer(device, &fbInfo, nullptr, &m_mainFramebuffers[i]));
        }
    }

    // =======================================================================
    // 4. 场景几何：BuildShadowScene() 把 4 个物体生成到一对顶点/索引缓冲中
    //    （76 顶点 x 36 字节，114 个 uint16 索引），Init 中一次性上传到 host-visible +
    //    coherent 内存（D3D12：UPLOAD 堆缓冲）。
    // =======================================================================
    void CreateSceneGeometry() {
        VkDevice device = m_context->Device();
        VkPhysicalDevice physical = m_context->PhysicalDevice();

        m_scene = BuildShadowScene();

        const VkDeviceSize vbSize = m_scene.vertices.size() * sizeof(ShadowVertex);
        void* mapped = nullptr;
        CreateHostBuffer(device, physical, vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         m_vertexBuffer, m_vertexMemory, &mapped);
        std::memcpy(mapped, m_scene.vertices.data(), static_cast<size_t>(vbSize));
        vkUnmapMemory(device, m_vertexMemory);

        const VkDeviceSize ibSize = m_scene.indices.size() * sizeof(std::uint16_t);
        mapped = nullptr;
        CreateHostBuffer(device, physical, ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         m_indexBuffer, m_indexMemory, &mapped);
        std::memcpy(mapped, m_scene.indices.data(), static_cast<size_t>(ibSize));
        vkUnmapMemory(device, m_indexMemory);

        LOG_INFO("[ShadowMap] scene uploaded: %zu vertices (%zu bytes), %zu indices, 4 draw objects (ground, cube, pillar, box)",
                 m_scene.vertices.size(), sizeof(ShadowVertex), m_scene.indices.size());
    }

    // =======================================================================
    // 5. 比较采样器（set 0 binding 1；D3D12：root signature 里的静态采样器 s0）：
    //      magFilter/minFilter = NEAREST，mipmapMode = NEAREST  （D3D12：COMPARISON_..._POINT）
    //      addressMode U/V/W   = CLAMP_TO_EDGE                  （D3D12：CLAMP）
    //      compareEnable = VK_TRUE，compareOp = LESS_OR_EQUAL   （D3D12：COMPARISON_FUNC_LESS_EQUAL）
    //      关闭各向异性，maxAnisotropy 1.0
    //    为什么滤波必须是 NEAREST：开启 compareEnable 后，采样器逐 texel 做一次深度比较；
    //    共享 HLSL 的 3x3 SampleCmpLevelZero 循环已经完成了 PCF，所以每个采样点
    //    返回 0/1，滤波就是 9 点平均。CLAMP + 清屏值 1.0 让图外的采样点
    //    保持为「受光」。
    // =======================================================================
    void CreateSampler() {
        VkDevice device = m_context->Device();
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.magFilter = VK_FILTER_NEAREST;
        info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        info.compareEnable = VK_TRUE;                      // 深度比较采样器
        info.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;      // refDepth <= storedDepth -> 受光（1.0）
        info.minLod = 0.0f;
        info.maxLod = 0.0f;                                // 单 mip：只有 LOD 0
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        info.unnormalizedCoordinates = VK_FALSE;
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &m_sampler));
    }

    // =======================================================================
    // 6. 主 pass 的描述符 set 布局 + 池 + set：
    //      binding 0: SAMPLED_IMAGE（gShadowMap，[[vk::binding(0, 0)]]）FRAGMENT
    //      binding 1: SAMPLER      （gShadowSampler，[[vk::binding(1, 0)]]）FRAGMENT
    //    两个独立 binding，不是 combined image sampler：HLSL 把 Texture2D 和
    //    SamplerComparisonState 声明成两个对象，dxc 会生成 OpTypeImage + OpTypeSampler。
    //    D3D12 孪生：shader 可见描述符表里的 t0 SRV + 静态采样器 s0。
    // =======================================================================
    void CreateDescriptorResources() {
        VkDevice device = m_context->Device();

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
        VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &m_descriptorSetLayout));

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

        VkDescriptorImageInfo imageInfo{};
        imageInfo.sampler = VK_NULL_HANDLE; // 对 SAMPLED_IMAGE 忽略
        imageInfo.imageView = m_shadowSampledView;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // 与 pass 1 之后的 barrier 一致

        VkDescriptorImageInfo samplerInfo{};
        samplerInfo.sampler = m_sampler; // 对 SAMPLER 忽略 imageView / imageLayout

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
    // 7. 一个 pipeline layout + 两个 pipeline：
    //      shadow : 只有顶点阶段（shaders/shadow_map_depth.vs.spv），render pass = 阴影
    //               render pass（仅深度，0 个颜色附件），viewport 1024x1024，深度测试
    //               LESS + 写入开启，剔除 BACK + 正面 CCW，不混合。
    //      main   : VS + PS（shaders/shadow_map.vs.spv / shadow_map.ps.spv），render pass = 主
    //               render pass（交换链颜色 + 场景深度），viewport = 窗口尺寸，相同
    //               光栅/深度状态、不透明混合状态。
    //    共用布局：对 VERTEX 可见的 192 字节 push constants + 描述符 set 0（set 布局中
    //    两个阶段都写 FRAGMENT）。阴影 pipeline 用同一布局，但从不
    //    绑定 set 0 —— 类似 D3D12 的单一 root signature，其 SRV 表只在 pass 2 绑定。
    //    顶点输入，binding 0，stride 36（ShadowVertex）：
    //      主 pipeline（mainVertexInput）：   location 0 = POSITION @ 0，
    //                                           location 1 = COLOR    @ 12，
    //                                           location 2 = NORMAL   @ 24
    //      阴影 pipeline（shadowVertexInput）：只有 location 0 = POSITION @ 0。深度 VS 从不
    //          读 color/normal，dxc 会把它们从 SPIR-V 输入列表里裁掉，声明未使用的
    //          属性会让校验层在创建 pipeline 时报 WARN。
    //    两个 pipeline 绑定同一个 36 字节 stride 的顶点缓冲，所以阴影 VS 与主 pass
    //    从相同的顶点计算光源裁剪坐标。
    // =======================================================================
    void CreatePipelines() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(ShadowConstants);
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &m_descriptorSetLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        auto makeShaderModule = [device](const std::vector<std::uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
            return module;
        };

        // --- 共用 pipeline 状态 ---
        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        const VkVertexInputBindingDescription vertexBinding =
            common::VertexBindingDescription(sizeof(ShadowVertex));
        const VkVertexInputAttributeDescription mainAttributes[3] = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, position))},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, color))},
            {2, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, normal))},
        };
        VkPipelineVertexInputStateCreateInfo mainVertexInput{};
        mainVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        mainVertexInput.vertexBindingDescriptionCount = 1;
        mainVertexInput.pVertexBindingDescriptions = &vertexBinding;
        mainVertexInput.vertexAttributeDescriptionCount = 3;
        mainVertexInput.pVertexAttributeDescriptions = mainAttributes;

        // 阴影 VS（shaders/shadow_map_depth.hlsl）只声明 POSITION。
        const VkVertexInputAttributeDescription shadowAttributes[1] = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(ShadowVertex, position))},
        };
        VkPipelineVertexInputStateCreateInfo shadowVertexInput{};
        shadowVertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        shadowVertexInput.vertexBindingDescriptionCount = 1;
        shadowVertexInput.pVertexBindingDescriptions = &vertexBinding;
        shadowVertexInput.vertexAttributeDescriptionCount = 1;
        shadowVertexInput.pVertexAttributeDescriptions = shadowAttributes;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.sampleShadingEnable = VK_FALSE;

        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;

        // -------- 阴影 pipeline：仅深度、仅 VS、1024x1024 viewport --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/shadow_map_depth.vs.spv");
            VkShaderModule vs = makeShaderModule(vsCode);

            VkPipelineShaderStageCreateInfo stage{};
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
            stage.module = vs;
            stage.pName = "main";

            // 负高度 viewport（项目约定）：光源 NDC y = +1 -> texel 行 0 = v 0。
            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = static_cast<float>(kShadowMapSize);
            viewport.width = static_cast<float>(kShadowMapSize);
            viewport.height = -static_cast<float>(kShadowMapSize);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{};
            scissor.offset = {0, 0};
            scissor.extent = {kShadowMapSize, kShadowMapSize};
            VkPipelineViewportStateCreateInfo viewportState{};
            viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_BACK_BIT;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE; // 偏移放在共享 PS 的 kShadowBias 里
            raster.lineWidth = 1.0f;

            // 阴影 render pass 没有颜色附件：混合附件数为 0，也没有
            // 片元阶段。深度仍然走上面的深度测试/写入状态。
            VkPipelineColorBlendStateCreateInfo blend{};
            blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            blend.logicOpEnable = VK_FALSE;
            blend.attachmentCount = 0;
            blend.pAttachments = nullptr;

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 1;
            info.pStages = &stage;
            info.pVertexInputState = &shadowVertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_pipelineLayout;
            info.renderPass = m_shadowRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_shadowPipeline));
            LOG_INFO("Shadow PSO created (Vulkan depth-only pipeline, VS %zu bytes, format D32_SFLOAT)",
                     vsCode.size());

            vkDestroyShaderModule(device, vs, nullptr);
        }

        // -------- 主 pipeline：VS + PS，交换链颜色 + 场景深度 --------
        {
            const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.vs.spv");
            const auto psCode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.ps.spv");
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

            VkPipelineRasterizationStateCreateInfo raster{};
            raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            raster.depthClampEnable = VK_FALSE;
            raster.rasterizerDiscardEnable = VK_FALSE;
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_BACK_BIT;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.depthBiasEnable = VK_FALSE;
            raster.lineWidth = 1.0f;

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

            VkGraphicsPipelineCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &mainVertexInput;
            info.pInputAssemblyState = &inputAssembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depthStencil;
            info.pColorBlendState = &blend;
            info.layout = m_pipelineLayout;
            info.renderPass = m_mainRenderPass;
            info.subpass = 0;
            info.basePipelineHandle = VK_NULL_HANDLE;
            info.basePipelineIndex = -1;
            VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_mainPipeline));
            LOG_INFO("Main PSO created (Vulkan VS %zu bytes, PS %zu bytes, comparison sampler LESS_EQUAL/NEAREST/CLAMP)",
                     vsCode.size(), psCode.size());

            vkDestroyShaderModule(device, vs, nullptr);
            vkDestroyShaderModule(device, ps, nullptr);
        }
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

    // 阴影贴图：一张图像、两个视图、一个仅深度 render pass + framebuffer。
    VkImage m_shadowImage = VK_NULL_HANDLE;
    VkDeviceMemory m_shadowMemory = VK_NULL_HANDLE;
    VkImageView m_shadowAttachmentView = VK_NULL_HANDLE;
    VkImageView m_shadowSampledView = VK_NULL_HANDLE;
    VkRenderPass m_shadowRenderPass = VK_NULL_HANDLE;
    VkFramebuffer m_shadowFramebuffer = VK_NULL_HANDLE;

    // 主 pass：交换链颜色视图 + 场景深度 + render pass + framebuffers。
    VkRenderPass m_mainRenderPass = VK_NULL_HANDLE;
    std::vector<VkImageView> m_colorViews;
    VkImage m_sceneDepthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_sceneDepthMemory = VK_NULL_HANDLE;
    VkImageView m_sceneDepthView = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_mainFramebuffers;

    // 场景几何。
    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    VkBuffer m_indexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_indexMemory = VK_NULL_HANDLE;

    // 主 pass：比较采样器 + 描述符 set 0（阴影贴图 sampled image + sampler）。
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descriptorSet = VK_NULL_HANDLE;

    // 一个共用布局，两个 pipeline。
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_shadowPipeline = VK_NULL_HANDLE;
    VkPipeline m_mainPipeline = VK_NULL_HANDLE;

    ShadowSceneData m_scene;
};

} // namespace demo