// ---------------------------------------------------------------------------
// [阴影贴图] D3D12 资源 —— 创建与一次性设置
//
// 从 ShadowMapDemo.h 拆出（与 RenderToTextureResources.h 同一模式）：本文件负责
// Init() 中一次性创建的所有对象，以及两个后端共用的静态场景描述；
// ShadowMapDemo.h 负责录制每帧的两个 pass。
//
// 本示例相比之前的 demo 新增：
//   1. 一个仅深度的 pass：从光源视角把场景渲染进离屏深度
//      纹理（阴影贴图）：1024x1024 D32_FLOAT，清屏 1.0，深度测试 LESS，
//      深度写入开启，无颜色目标。光源是一盏平行光，建模为
//      正交相机：lightViewProj = Orthographic(...) * LookAt(lightEye, target, up)。
//   2. 同一张深度纹理在主 pass 中作为 t0、通过比较采样器读回：
//      像素着色器把自己的光源空间深度与阴影贴图中存的深度做比较
//      （SampleCmpLevelZero），固定 3x3 PCF 核，并压暗被遮挡的片元。
//
// 阴影贴图的资源时间线（一张纹理、两个视图、两种角色）：
//   创建时                 : DEPTH_WRITE  （在 GPU 上，作为阴影 pass 的 DSV）
//   阴影 pass（pass 1）    : 经由 DSV 写入深度（先清屏为 1.0）
//   barrier                : DEPTH_WRITE -> PIXEL_SHADER_RESOURCE
//   主 pass（pass 2）      : 经由 R32_FLOAT SRV + 比较采样器作为 t0 读取
//   barrier                : PIXEL_SHADER_RESOURCE -> DEPTH_WRITE  （为下一帧做准备）
//   每帧两次 barrier。漏掉任何一个都是资源状态错误，调试层会
//   报出来；D3D12 也会继续按旧状态使用该视图。
//
// 新概念的 D3D12 <-> Vulkan 对照：
//   D32_FLOAT 阴影纹理（DEFAULT 堆）+ DSV + R32_FLOAT SRV
//                                       <-> VkImage（VK_FORMAT_D32_FLOAT，DEPTH_ATTACHMENT |
//                                           SAMPLED 用途）+ 深度 VkImageView + 采样 VkImageView
//   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL <-> DEPTH_WRITE
//   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL         <-> PIXEL_SHADER_RESOURCE
//   仅深度 PSO（仅 VS，NumRenderTargets = 0，DSVFormat = D32_FLOAT）
//                                       <-> 只有一个顶点阶段的图形 pipeline，配合
//                                           VkPipelineDepthStencilStateCreateInfo（测试 LESS、写入开启）
//   静态比较采样器 s0                   <-> VkSampler compareEnable = VK_TRUE，
//                                           compareOp = VK_COMPARE_OP_LESS_OR_EQUAL，NEAREST，CLAMP_TO_EDGE
//   b0 root constants（48 个 DWORD = 192 字节 = 3 个 float4x4）
//                                       <-> 192 字节 push constant 块，VK_SHADER_STAGE_VERTEX_BIT
//
// 跨后端逐像素一致契约（Vulkan 孪生实现必须复现每一项）：
//   * 场景几何：相同的 ShadowVertex { position, color, normal }（36 字节）顶点流，由下面的
//     BuildShadowScene() 生成 —— 原样拷贝该函数及旁边的常量。
//   * 光源参数：下面的 kLightEye / kLightTarget / kLightUp / kLightOrthoHalfExtent / kLightNear /
//     kLightFar；shaders/shadow_map.hlsl 把求得的方向镜像为 kLightDir。
//   * 相机：LookAt({4.5, 4.5, 6.5}, {0.0, 0.8, 0.0}, {0, 1, 0})，Perspective(0.9, aspect, 0.1, 100)。
//   * 每物体 world 矩阵：见 ShadowMapDemo.h 的 RenderFrame（地面单位矩阵；旋转立方体
//     Translate(0,1,0) * RotateY(time * 0.8)；柱子 Translate(-2.4,1.5,0.4)；盒子 Translate(2.4,0.6,-1.4)）。
//   * 绘制列表：ground、cube、pillar、box —— 每个 pass 按此顺序 4 次索引绘制。
//   * 阴影 pass：1024x1024 D32_FLOAT 清屏 1.0，LESS + 写入开启，剔除 BACK，正面 CCW，
//     不使用光栅器深度偏移（偏移量以常量形式放在主 pass 像素着色器里）。
//   * 阴影贴图清屏 1.0 + clamp 采样器 + 共享 HLSL 里的 kShadowBias，共同让深度比较
//     不受驱动默认行为影响。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"

namespace demo {

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// 场景顶点格式（本 demo 本地定义，保持 common/Vertex.h 不动）：
//   position : float3  偏移 0     -> HLSL POSITION
//   color    : float3  偏移 12    -> HLSL COLOR
//   normal   : float3  偏移 24    -> HLSL NORMAL
// 36 字节紧密排列。Vulkan 孪生：属性位于 location 0/1/2，
// VK_FORMAT_R32G32B32_SFLOAT，绑定 stride 36。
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
// 正交半边长 6 覆盖从光源看过去的整块 8x8 地面
// （实测场景的光源视图范围：x ~ [-5.51, 5.51]，y ~ [-4.75, 4.17]）。
// ---------------------------------------------------------------------------
inline constexpr float kLightEye[3] = {-4.0f, 7.0f, 2.5f};
inline constexpr float kLightTarget[3] = {0.0f, 0.5f, 0.0f};
inline constexpr float kLightUp[3] = {0.0f, 1.0f, 0.0f};
inline constexpr float kLightOrthoHalfExtent = 6.0f;
inline constexpr float kLightNear = 1.0f;
inline constexpr float kLightFar = 20.0f;
inline constexpr UINT kShadowMapSize = 1024;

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
// 这是 D3D 的 "OffCenterRH" 正交形式；D32_FLOAT 深度对两个 API 都足够精确。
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
// 与本项目所有相机矩阵的 Multiply() 顺序相同：最右边的先作用。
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
// 把这段原样拷贝进 Vulkan 孪生实现，确保两边上传完全相同的缓冲。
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
// 插值），36 个索引。每个面从外侧看都是 CCW —— 与 depth_test 使用相同的绕序。
// faceColor[6] 按 +X、-X、+Y、-Y、+Z、-Z 的顺序为每个面指定一种 RGB 颜色。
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
    static constexpr DXGI_FORMAT kShadowMapFormat = DXGI_FORMAT_D32_FLOAT; // 与 depth_test 相同的深度格式
    static constexpr DXGI_FORMAT kSceneDepthFormat = DXGI_FORMAT_D32_FLOAT;

    // root constant 块，192 字节，必须与两份共享 HLSL 里的 ShadowConstants 一致：
    //   struct ShadowConstants { float4x4 viewProj; float4x4 lightViewProj; float4x4 world; };
    // D3D12 root constants <-> Vulkan push constants（两者都把字节内联在命令流里）。
    struct ShadowConstants {
        common::float4x4 viewProj;      // camera view * projection (main pass VS)
        common::float4x4 lightViewProj; // light view * orthographic (shadow pass VS + main pass VS)
        common::float4x4 world;         // per-object model matrix (both VS)
    };
    static_assert(sizeof(ShadowConstants) == 192, "ShadowConstants must stay 192 bytes (48 DWORDs)");

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateShadowMap();
        CreateSceneDepthBuffer();
        CreateSceneGeometry();
        CreatePipelineStates();
        CreateCommandList();
    }

    // 为当前帧槽位重置 demo 的命令列表。重置后的命令列表会忘记 root
    // signature、PSO、描述符堆和 IA 状态，所以 ShadowMapDemo.h 每个 pass 都重新绑定。
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_mainPipelineState.Reset();
        m_shadowPipelineState.Reset();
        m_rootSignature.Reset();
        m_srvHeap.Reset();
        m_shadowDsvHeap.Reset();
        m_shadowMap.Reset();
        m_sceneDsvHeap.Reset();
        m_sceneDepthBuffer.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_shadowVsBytecode.clear();
        m_mainVsBytecode.clear();
        m_mainPsBytecode.clear();
        m_scene = ShadowSceneData{};
        m_context = nullptr;
    }

    // --- 两个 pass 共用 ---
    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    const ShadowSceneData& Scene() const { return m_scene; }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- 阴影 pass（pass 1：从光源渲染深度） ---
    ID3D12PipelineState* ShadowPipelineState() const { return m_shadowPipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE ShadowDsvHandle() const {
        return m_shadowDsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    ID3D12Resource* ShadowMap() const { return m_shadowMap.Get(); }

    // --- 主 pass（pass 2：相机视角，采样阴影贴图） ---
    ID3D12PipelineState* MainPipelineState() const { return m_mainPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE ShadowSrvTableHandle() const {
        return m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SceneDsvHandle() const {
        return m_sceneDsvHeap->GetCPUDescriptorHandleForHeapStart();
    }

private:
    // ShadowVertex 的输入布局，本 demo 本地定义（不动 common/Vertex.h）：
    // POSITION（偏移 0）+ COLOR（偏移 12）+ NORMAL（偏移 24），全为 R32G32B32_FLOAT，slot 0。
    // 阴影 PSO 也用这套完整布局，尽管它的 VS 只读 POSITION —— 两个 PSO 共用一份
    // 布局让两个 pipeline 可以互换。
    static D3D12_INPUT_LAYOUT_DESC InputLayout() {
        static const D3D12_INPUT_ELEMENT_DESC elements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
             static_cast<UINT>(offsetof(ShadowVertex, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
             static_cast<UINT>(offsetof(ShadowVertex, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
             static_cast<UINT>(offsetof(ShadowVertex, normal)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        return D3D12_INPUT_LAYOUT_DESC{elements,
                                       static_cast<UINT>(sizeof(elements) / sizeof(elements[0]))};
    }

    // UPLOAD 堆缓冲：CPU 写入，GPU 直接读。适合这种静态、几 KB 的
    // 几何（不需要 staging 拷贝）。
    void CreateUploadBuffer(std::uint64_t size, ID3D12Resource** outResource) {
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        HR(m_context->Device()->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(outResource)));
    }

    // 填写两个 PSO 共用的固定 D3D12 混合状态：不透明、不混合。即使关闭混合，D3D12 也要求
    // 每个字段都是合法枚举值（调试层会检查）。
    static void FillOpaqueBlendState(D3D12_BLEND_DESC& blend) {
        blend.AlphaToCoverageEnable = FALSE;
        blend.IndependentBlendEnable = FALSE;
        D3D12_RENDER_TARGET_BLEND_DESC& rt = blend.RenderTarget[0];
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    // 填写两个 PSO 共用的光栅器状态：实心填充、背面剔除、CCW 为正面
    // （自 depth_test 以来的项目约定），任何地方都不使用光栅器深度偏移。
    static void FillRasterizerState(D3D12_RASTERIZER_DESC& raster) {
        raster.FillMode = D3D12_FILL_MODE_SOLID;
        raster.CullMode = D3D12_CULL_MODE_BACK;
        raster.FrontCounterClockwise = TRUE;
        raster.DepthBias = 0;
        raster.DepthBiasClamp = 0.0f;
        raster.SlopeScaledDepthBias = 0.0f;
        raster.DepthClipEnable = TRUE;
        raster.MultisampleEnable = FALSE;
        raster.AntialiasedLineEnable = FALSE;
        raster.ForcedSampleCount = 0;
        raster.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    }

    // 填写两个 PSO 共用的深度模板状态：深度测试 LESS + 深度写入开启，
    // 模板关闭。阴影 pass 中它保留离光源最近的片元；主 pass 中
    // 就是 depth_test 里普通的相机深度测试。
    static void FillDepthStencilState(D3D12_DEPTH_STENCIL_DESC& depth) {
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        depth.StencilEnable = FALSE;
        depth.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        depth.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        D3D12_DEPTH_STENCILOP_DESC keepOp{};
        keepOp.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        depth.FrontFace = keepOp;
        depth.BackFace = keepOp;
    }

    // =======================================================================
    // 1. root signature（两个 PSO 共用）：
    //      b0 : 48 个 root 32 位常量 = 192 字节 = ShadowConstants（3 个 float4x4）
    //           对所有阶段可见（两个 pass 的 VS 都读它；PS 不读）。
    //      参数 1 : 描述符表，含一个位于 t0 = gShadowMap 的 SRV 范围（仅 PIXEL）
    //      s0 : 烘焙进 root signature 的静态比较采样器（LESS_EQUAL，POINT，CLAMP）
    //           —— D3D12 不需要采样器堆，也不需要绑定调用。主 pass 的 PS
    //           只绑 t0 表；阴影 pass 两个都不绑。
    // =======================================================================
    void CreateRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0; // shaders/shadow_map.hlsl 中的 register(t0) gShadowMap
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0; // register(b0) ShadowConstants
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 48; // 192 字节 / 4
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; // 只有主 pass 的 PS 采样 t0

        // 静态比较采样器（s0）：阴影贴图用 SampleCmpLevelZero 采样，所以
        // 滤波器必须是 COMPARISON 类（这里用 POINT：每个采样点 0/1，由 shader 中的 3x3 核
        // 做平滑），比较函数是 LESS_EQUAL（"refDepth <= storedDepth"
        // 通过 = 受光），CLAMP 让图外采样点落到 1.0 清屏值（受光）。
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0; // register(s0) gShadowSampler
        sampler.RegisterSpace = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. 阴影贴图：1024x1024 D32_FLOAT 纹理，创建于 DEPTH_WRITE，清屏值 1.0。
    //    一张纹理，两个视图：
    //      * DSV（仅 CPU 堆）                 -> 阴影 pass 通过它写深度
    //      * SRV（SHADER_VISIBLE 堆，R32_FLOAT） -> 主 pass 把它作为 t0 读取
    //    资源绝不能带 D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE 创建（这里没有），
    //    否则 SRV 无效。深度资源对视图来说是无类型（typeless），而
    //    DXGI 没有 "D32_FLOAT" SRV 格式：SRV 格式是 DXGI_FORMAT_R32_FLOAT。
    //    堆标志：DSV 堆非 shader 可见，SRV 堆是 SHADER_VISIBLE。
    // =======================================================================
    void CreateShadowMap() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT; // 阴影深度留在 GPU 本地内存

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kShadowMapSize;
        desc.Height = kShadowMapSize;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = kShadowMapFormat;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kShadowMapFormat;
        clearValue.DepthStencil = {1.0f, 0}; // 1.0 = 离光源最远

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clearValue, IID_PPV_ARGS(&m_shadowMap)));

        // DSV：由阴影 pass 写入。
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_shadowDsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kShadowMapFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_shadowMap.Get(), &dsvDesc,
                                       m_shadowDsvHeap->GetCPUDescriptorHandleForHeapStart());

        // SRV：由主 pass（t0）采样。必须位于 SHADER_VISIBLE 堆。
        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 1;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT; // 无类型深度资源 -> R32_FLOAT SRV
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_shadowMap.Get(), &srvDesc,
                                         m_srvHeap->GetCPUDescriptorHandleForHeapStart());

        LOG_INFO("[ShadowMap] %ux%u D32_FLOAT shadow map created (DSV for the shadow pass + R32_FLOAT SRV for the main pass)",
                 kShadowMapSize, kShadowMapSize);
    }

    // =======================================================================
    // 3. 主 pass（相机视角）的场景深度缓冲 + DSV —— 与 depth_test 相同：
    //    窗口尺寸的 D32_FLOAT，创建于 DEPTH_WRITE，只作为 DSV 使用，所以永远
    //    不需要 barrier。
    // =======================================================================
    void CreateSceneDepthBuffer() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = m_context->Width();
        depthDesc.Height = m_context->Height();
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kSceneDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kSceneDepthFormat;
        clearValue.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clearValue, IID_PPV_ARGS(&m_sceneDepthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        heapDesc.NumDescriptors = 1;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_sceneDsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kSceneDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_sceneDepthBuffer.Get(), &dsvDesc,
                                       m_sceneDsvHeap->GetCPUDescriptorHandleForHeapStart());
    }

    // =======================================================================
    // 4. 场景几何：BuildShadowScene() 把 4 个物体生成到一对顶点/索引缓冲中
    //    （76 顶点 x 36 字节，114 个 uint16 索引），Init 中上传一次。每次 draw 使用
    //    ShadowSceneData::objects 里各自的索引范围（firstIndex / indexCount）。
    // =======================================================================
    void CreateSceneGeometry() {
        m_scene = BuildShadowScene();

        const UINT vbSize = static_cast<UINT>(m_scene.vertices.size() * sizeof(ShadowVertex));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, m_scene.vertices.data(), vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(ShadowVertex); // 36 字节

        const UINT ibSize = static_cast<UINT>(m_scene.indices.size() * sizeof(std::uint16_t));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, m_scene.indices.data(), ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT; // 一个索引 = 2 字节

        LOG_INFO("[ShadowMap] scene uploaded: %zu vertices (%zu bytes), %zu indices, 4 draw objects (ground, cube, pillar, box)",
                 m_scene.vertices.size(), sizeof(ShadowVertex), m_scene.indices.size());
    }

    // =======================================================================
    // 5. 两个 PSO：
    //      shadow : 仅 VS（PS = null），NumRenderTargets = 0，DSVFormat = D32_FLOAT
    //               -> 把深度渲染进阴影贴图，完全没有颜色输出
    //      main   : VS + PS，RTVFormats[0] = 后备缓冲格式，DSVFormat = D32_FLOAT
    //               -> 普通相机 pass，在 PS 中采样阴影贴图
    //    两者共用 root signature、输入布局、光栅器（BACK/CCW）和深度状态
    //    （LESS + 写入 ALL）。阴影 pass 故意让光栅器深度偏移为 0：
    //    抗 acne 的偏移是 shadow_map.hlsl 中 shader 侧的 kShadowBias，两个后端完全一致。
    // =======================================================================
    void CreatePipelineStates() {
        m_shadowVsBytecode = common::LoadBinaryFile(SHADER_DIR "/shadow_map_depth.vs.cso");
        m_mainVsBytecode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.vs.cso");
        m_mainPsBytecode = common::LoadBinaryFile(SHADER_DIR "/shadow_map.ps.cso");

        // --- 阴影 pass PSO：仅深度，无像素着色器 ---
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_shadowVsBytecode.data(), m_shadowVsBytecode.size()};
            desc.PS = {nullptr, 0}; // 仅深度 pass：不绑定 PS（shader 的 PSMain 从未使用）
            desc.InputLayout = InputLayout();
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            FillRasterizerState(desc.RasterizerState);
            FillOpaqueBlendState(desc.BlendState);
            FillDepthStencilState(desc.DepthStencilState);
            desc.NodeMask = 0;
            desc.SampleMask = UINT_MAX;
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 0; // 无颜色目标；RTVFormats 保持全 UNKNOWN
            desc.DSVFormat = kShadowMapFormat;
            desc.pRootSignature = m_rootSignature.Get();
            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_shadowPipelineState)));
            LOG_INFO("Shadow PSO created (depth-only, VS %zu bytes, DSVFormat D32_FLOAT)",
                     m_shadowVsBytecode.size());
        }

        // --- 主 pass PSO：VS + PS，配合场景深度缓冲绘制到后备缓冲 ---
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_mainVsBytecode.data(), m_mainVsBytecode.size()};
            desc.PS = {m_mainPsBytecode.data(), m_mainPsBytecode.size()};
            desc.InputLayout = InputLayout();
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            FillRasterizerState(desc.RasterizerState);
            FillOpaqueBlendState(desc.BlendState);
            FillDepthStencilState(desc.DepthStencilState);
            desc.NodeMask = 0;
            desc.SampleMask = UINT_MAX;
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
            desc.DSVFormat = kSceneDepthFormat;
            desc.pRootSignature = m_rootSignature.Get();
            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_mainPipelineState)));
            LOG_INFO("Main PSO created (VS %zu bytes, PS %zu bytes, comparison sampler s0 LESS_EQUAL/POINT/CLAMP)",
                     m_mainVsBytecode.size(), m_mainPsBytecode.size());
        }
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_shadowPipelineState;
    ComPtr<ID3D12PipelineState> m_mainPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_shadowMap;
    ComPtr<ID3D12DescriptorHeap> m_shadowDsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    ComPtr<ID3D12Resource> m_sceneDepthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_sceneDsvHeap;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};
    ShadowSceneData m_scene;

    std::vector<std::uint8_t> m_shadowVsBytecode;
    std::vector<std::uint8_t> m_mainVsBytecode;
    std::vector<std::uint8_t> m_mainPsBytecode;
};

} // namespace demo