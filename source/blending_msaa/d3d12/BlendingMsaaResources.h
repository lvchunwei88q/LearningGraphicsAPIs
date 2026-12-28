// ---------------------------------------------------------------------------
// [Blending + MSAA] D3D12 资源 —— 创建与一次性设置
//
// 本示例讲解两件容易出错且常被问到的事情：
//   1. alpha 混合 —— 透明表面按从后到前顺序叠加在不透明场景上
//   2. 4x MSAA   —— 渲染到多重采样颜色 + 深度目标，再在 Present 前解析到
//                   单采样后台缓冲
//
// 场景（固定相机，同 depth_test：LookAt({2.6, 2.0, 3.4}) -> 原点，FOV 0.9，宽高比 16/9）：
//   * OPAQUE      ：depth_test 立方体，缩放到 0.9 并绕 Y + X 旋转，alpha = 1.0，
//                   背面剔除，深度测试 LESS + 深度写入开启，混合关闭。
//   * TRANSPARENT ：5 个半透明四边形（RGBA，alpha 0.45），垂直于视线方向（billboard）
//                   放在递增的视深度上，每个在视平面内旋转使边缘呈对角（抗锯齿在边缘可见）。
//                   它们按远 -> 近存储并绘制：
//                     Q0 深度 5.2（在立方体后面：立方体通过深度测试遮挡其中心）
//                     Q1 3.0、Q2 2.6、Q3 2.2、Q4 1.8（都在立方体前方，互相重叠）
//                   它们共享透明 PSO：混合 SRC_ALPHA / INV_SRC_ALPHA，深度测试 LESS，
//                   深度写入关闭，剔除关闭。
//
// 为什么 MSAA 要离屏渲染再解析（本示例的选择）：
//   DXGI/D3D12 flip-model swap chain 只支持单采样后台缓冲，因此后台缓冲不能用
//   SampleDesc {4, 0} 创建，4x 目标必须是单独的 multisampled 纹理。D3D12 在 Present 时
//   也没有隐式 resolve：绘制后多重采样颜色目标转到 RESOLVE_SOURCE，单采样后台缓冲转到
//   RESOLVE_DEST，ResolveSubresource 一次性平均每个像素的 4 个采样，再把两者转回。
//   另一种做法（这里为简单起见省略）是解析到单独的单采样纹理再拷贝/blit 到后台缓冲；
//   直接解析到后台缓冲少一个全屏 pass，且合法，因为两者都是 R8G8B8A8_UNORM、同尺寸。
//
// 一帧中的资源状态：
//   MSAA 颜色：RENDER_TARGET（清屏 + 不透明 + 透明绘制）
//               -(barrier)-> RESOLVE_SOURCE -> ResolveSubresource -> RESOLVE_SOURCE
//               -(barrier)-> RENDER_TARGET（为下一帧准备）
//   MSAA 深度：DEPTH_WRITE（清屏 + 深度测试/写入；从不作他用 -> 无需屏障）
//   后台缓冲：PRESENT -(barrier)-> RESOLVE_DEST -> ResolveSubresource -> RESOLVE_DEST
//               -(barrier)-> PRESENT（供 EndFrame -> Present）
//
// D3D12 <-> Vulkan 对应（Vulkan 孪生实现在 source/blending_msaa/vulkan/）：
//   MSAA 颜色纹理  SampleDesc{4,0}，RTV 视图 TEXTURE2DMS   <-> VkImage samples=4，VkImageView 2D + 颜色附件
//   MSAA 深度纹理  SampleDesc{4,0}，DSV 视图 TEXTURE2DMS   <-> VkImage samples=4，D32_FLOAT 深度附件
//   PSO SampleDesc {4,0} + MultisampleEnable TRUE          <-> VkPipelineMultisampleStateCreateInfo rasterizationSamples=4
//   BlendState SRC_ALPHA / INV_SRC_ALPHA，ADD，写 RGBA      <-> VkPipelineColorBlendAttachmentState（相同因子，掩码 RGBA）
//   DepthStencilState 不透明：write ALL / LESS             <-> 不透明深度测试 LESS，写入开启
//   DepthStencilState 透明：write ZERO / LESS              <-> 透明深度测试 LESS，写入关闭
//   ResolveSubresource(backBuffer, msaaColor, RGBA8_UNORM) + barriers <-> vkCmdResolveImage（msaa -> swapchain 图像，
//                                                                 颜色附件 -> resolve 附件 / transfer 屏障）
//   无 alpha-to-coverage（BlendState.AlphaToCoverageEnable=FALSE）<-> alphaToCoverageEnable=VK_FALSE，alphaToOneEnable=VK_FALSE
// ---------------------------------------------------------------------------
//   ResolveSubresource(backBuffer, msaaColor, RGBA8_UNORM) + barriers <-> vkCmdResolveImage (msaa -> swapchain image,
//                                                                    color attachment -> resolve attachment / transfer barriers)
//   No alpha-to-coverage (BlendState.AlphaToCoverageEnable=FALSE)<-> alphaToCoverageEnable=VK_FALSE, alphaToOneEnable=VK_FALSE
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

// --- 顶点设置与 BlendingMsaaDemo.h 每帧矩阵共用的相机 ---
// 与 depth_test 相同的位置/目标/上方向/FOV；只是顶点中的立方体缩小到 0.9。
inline common::float3 CameraEye() { return {2.6f, 2.0f, 3.4f}; }
inline common::float3 CameraTarget() { return {0.0f, 0.0f, 0.0f}; }
inline common::float3 CameraUp() { return {0.0f, 1.0f, 0.0f}; }
inline common::float4x4 CameraView() {
    return common::LookAt(CameraEye(), CameraTarget(), CameraUp());
}
inline common::float4x4 CameraProjection(float aspect) {
    return common::Perspective(0.9f, aspect, 0.1f, 100.0f);
}

class BlendingMsaaResources {
public:
    // 4x MSAA，匹配 PSO SampleDesc {4, 0} 和 Vulkan rasterizationSamples = 4。
    static constexpr UINT kSampleCount = 4;
    // MSAA 颜色格式 == 后台缓冲格式（RGBA8_UNORM），因此 ResolveSubresource 无需格式
    // 转换，现有 DemoRunner 截图路径（读取后台缓冲）也能工作。
    static constexpr DXGI_FORMAT kMsaaColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
    static constexpr UINT kCubeIndexCount = 36;   // 6 faces * 2 triangles * 3 indices
    static constexpr UINT kQuadVertexCount = 30;  // 5 quads * 6 vertices (no index buffer)

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateMsaaTargetsAndViews();
        CreateBuffers();
        CreatePipelineStates();
        CreateCommandList();
    }

    // 为当前帧槽重置 demo 命令列表（重置后的列表会忘记 PSO/根签名/IA 绑定，
    // 因此 BlendingMsaaDemo.h 在此调用后重新绑定所有内容）。
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_transparentPipelineState.Reset();
        m_opaquePipelineState.Reset();
        m_rootSignature.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_msaaDepth.Reset();
        m_msaaColor.Reset();
        m_quadVertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_cubeVertexBuffer.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_context = nullptr;
    }

    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* OpaquePipelineState() const { return m_opaquePipelineState.Get(); }
    ID3D12PipelineState* TransparentPipelineState() const { return m_transparentPipelineState.Get(); }

    ID3D12Resource* MsaaColor() const { return m_msaaColor.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE MsaaRtvHandle() const {
        return m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE MsaaDsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }

    const D3D12_VERTEX_BUFFER_VIEW& CubeVertexBufferView() const { return m_cubeVertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& CubeIndexBufferView() const { return m_indexBufferView; }
    const D3D12_VERTEX_BUFFER_VIEW& QuadVertexBufferView() const { return m_quadVertexBufferView; }

private:
    // =======================================================================
    // 几何
    // =======================================================================
    // 不透明立方体：与 depth_test 完全相同的立方体（相同角点、颜色和 36 个 CCW 索引），
    // 只缩放到半边长 0.9，使周围的透明四边形仍在视野内。每个顶点使用 VertexPCA，
    // alpha = 1.0（此 PSO 本来也关闭混合）。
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

    // 与 depth_test 相同的 36 个 uint16 索引：从外侧看 CCW；FrontCounterClockwise = TRUE。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // 一个透明四边形，在 VIEW 空间中描述：
    //   depth     ：沿视线方向到眼睛的距离（越小越近）
    //   offsetX/Y ：图像平面中的中心偏移（右 / 上），视空间单位
    //   halfW/H   ：视空间单位的半宽/半高（屏幕尺寸随 1/depth 缩放）
    //   rotation  ：图像平面内旋转（弧度）-> 对角边展示 MSAA
    //   color     ：直通 RGBA（rgb 在 [0,1]，a = 0.45）
    struct QuadSpec {
        float depth;
        float offsetX;
        float offsetY;
        float halfW;
        float halfH;
        float rotation;
        float color[4];
    };

    // 固定顺序 FAR -> NEAR。数组顺序是本示例唯一的「排序」：透明三角形严格按此顺序
    // 绘制，因为 alpha 混合依赖顺序（src*a + dst*(1-a) 不可交换）。Q0 在立方体后面
    // （深度 5.2 > 立方体最近点约 3.17），因此立方体的深度测试遮住其中心；Q1..Q4 都在
    // 立方体前方（深度 3.0..1.8 < 3.17），分布在其角点附近，每个覆盖部分立方体且至少与
    // 一个邻居重叠（重叠区可见颜色混合；立方体透过 0.45 alpha 层仍可辨认，而不是被
    // 四个叠层完全埋住）。视空间单位：1280x720、FOV 0.9 下，深度 d 处一单位约覆盖 745/d
    // 像素，因此 Q1（深度 3.0）约 210x136 像素，Q4（深度 1.8）约 224x144 像素，而立方体
    // 轮廓约 285 像素宽。
    // so e.g. Q1 (depth 3.0) is ~210x136 pixels, Q4 (depth 1.8) ~224x144 pixels while the cube's
    // silhouette is ~285 pixels across.
    static constexpr QuadSpec kQuads[5] = {
        {5.2f,  0.000f,  0.000f, 1.400f, 0.980f,  0.15f, {0.65f, 0.30f, 0.95f, 0.45f}}, // Q0 violet, behind cube
        {3.0f,  0.564f,  0.242f, 0.423f, 0.274f,  0.25f, {1.00f, 0.28f, 0.22f, 0.45f}}, // Q1 red,    cube upper-right
        {2.6f,  0.000f,  0.192f, 0.366f, 0.237f, -0.35f, {0.22f, 0.95f, 0.35f, 0.45f}}, // Q2 green,  cube top-center
        {2.2f,  0.310f, -0.177f, 0.325f, 0.207f,  0.40f, {0.28f, 0.46f, 1.00f, 0.45f}}, // Q3 blue,   cube lower-right
        {1.8f, -0.230f, -0.145f, 0.271f, 0.174f, -0.18f, {1.00f, 0.82f, 0.26f, 0.45f}}, // Q4 amber,  cube lower-left
    };

    // 在 WORLD 空间构建 5 个四边形（每个 2 个三角形 = 6 个顶点），垂直于相机前向轴。
    // 因为四边形每个顶点都在平面
    //     P = eye + forward*depth + right*x + up*y
    // 上，其视空间深度恰好为 `depth`，所以固定数组顺序对该静态相机是正确的远->近排序。
    // 这些顶点的 CPU 侧 mvp 就是 P*V（无模型变换）；不透明立方体则使用 P*V*W，
    // 其中 W = RotateY*RotateX（见 demo）。
    static std::array<common::VertexPCA, kQuadVertexCount> BuildQuadVertices() {
        const common::float3 eye = CameraEye();
        const common::float3 forward = common::Normalize(CameraTarget() - eye);
        const common::float3 right = common::Normalize(common::Cross(forward, CameraUp()));
        const common::float3 up = common::Cross(right, forward);

        // 两个三角形覆盖四边形局部坐标 [-1,1]^2（CCW：左下、右下、右上 / 左下、右上、左上）。
        // 透明 PSO（CullMode NONE）不关心绕序，但保持一致性。
        // PSO (CullMode NONE) but is kept consistent.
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
                // 在视平面内旋转（right/up 轴），然后放到四边形中心。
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

    // 用于小静态几何的 UPLOAD 堆缓冲（CPU 可写，GPU 可直接读）。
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

    // =======================================================================
    // 1. 根签名：一个参数，b0 根常量保存 mvp（64 字节 = 16 个 DWORD）；
    //    两个 PSO（不透明 + 透明）共享该根签名和同样的 64 字节常量。
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in blending_msaa.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = sizeof(float4x4)
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; // only the VS reads mvp

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &param;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. 4x MSAA 渲染目标 + 仅 CPU 的 RTV/DSV 堆
    //    * 颜色：RGBA8_UNORM，SampleDesc {4, 0}，ALLOW_RENDER_TARGET，初始 RENDER_TARGET
    //    * 深度：D32_FLOAT，SampleDesc {4, 0}，ALLOW_DEPTH_STENCIL，初始 DEPTH_WRITE
    //    多重采样资源必须使用 TEXTURE2DMS 视图维度（不是 TEXTURE2D）；
    //    非 MSAA 视图维度会因 SampleDesc{4,0} 在 debug layer 验证失败。
    //    深度整个生命周期都留在 DEPTH_WRITE（从不作为 shader resource 采样 -> 无需屏障）；
    //    颜色目标每帧在 RENDER_TARGET <-> RESOLVE_SOURCE 之间交替。
    // =======================================================================
    void CreateMsaaTargetsAndViews() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        // --- MSAA 颜色目标 ---
        D3D12_RESOURCE_DESC colorDesc{};
        colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        colorDesc.Width = width;
        colorDesc.Height = height;
        colorDesc.DepthOrArraySize = 1;
        colorDesc.MipLevels = 1;
        colorDesc.Format = kMsaaColorFormat;
        colorDesc.SampleDesc = {kSampleCount, 0}; // 4x MSAA: 4 samples per pixel
        colorDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        // 可选的 D3D12_CLEAR_VALUE：告诉驱动我们每帧清屏用的值。不设置也能正确清屏，
        // 但 debug layer 会警告清屏可能更慢（压缩清屏快路径需要创建时提供清屏色）。
        // clear may be slower (compressed-clear fast path needs the clear color at creation).
        D3D12_CLEAR_VALUE colorClear{};
        colorClear.Format = kMsaaColorFormat;
        colorClear.Color[0] = common::kClearColor[0];
        colorClear.Color[1] = common::kClearColor[1];
        colorClear.Color[2] = common::kClearColor[2];
        colorClear.Color[3] = common::kClearColor[3];

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &colorClear, IID_PPV_ARGS(&m_msaaColor)));

        // --- MSAA 深度目标 ---
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = width;
        depthDesc.Height = height;
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {kSampleCount, 0}; // MUST match the color target / PSO sample count
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0}; // 1.0 = farthest

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear, IID_PPV_ARGS(&m_msaaDepth)));

        // --- RTV 堆 + MSAA 渲染目标视图（TEXTURE2DMS）---
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));

        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = kMsaaColorFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        device->CreateRenderTargetView(m_msaaColor.Get(), &rtvDesc, MsaaRtvHandle());

        // --- DSV 堆 + MSAA 深度模板视图（TEXTURE2DMS）---
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_msaaDepth.Get(), &dsvDesc, MsaaDsvHandle());

        LOG_INFO("[MSAA] %ux%u targets: color RGBA8_UNORM + depth D32_FLOAT, SampleDesc{%u,0}, RTV/DSV views TEXTURE2DMS (back buffer stays single-sampled; resolved with ResolveSubresource)",
                 width, height, kSampleCount);
    }

    // =======================================================================
    // 3. 顶点/索引缓冲：立方体（索引）+ 四边形（非索引，世界空间）
    // =======================================================================
    void CreateBuffers() {
        // --- 立方体顶点缓冲（VertexPCA，28 字节步长）---
        const UINT cubeVbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(cubeVbSize, &m_cubeVertexBuffer);
        void* mapped = nullptr;
        HR(m_cubeVertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, cubeVbSize);
        m_cubeVertexBuffer->Unmap(0, nullptr);

        m_cubeVertexBufferView.BufferLocation = m_cubeVertexBuffer->GetGPUVirtualAddress();
        m_cubeVertexBufferView.SizeInBytes = cubeVbSize;
        m_cubeVertexBufferView.StrideInBytes = sizeof(common::VertexPCA); // 28 bytes: float3 + float4

        // --- 立方体索引缓冲（uint16）---
        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;

        // --- 透明四边形顶点缓冲（30 个顶点 = 5 个四边形 * 6，远 -> 近）---
        const std::array<common::VertexPCA, kQuadVertexCount> quadVertices = BuildQuadVertices();
        const UINT quadVbSize = static_cast<UINT>(sizeof(quadVertices));
        CreateUploadBuffer(quadVbSize, &m_quadVertexBuffer);
        HR(m_quadVertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, quadVertices.data(), quadVbSize);
        m_quadVertexBuffer->Unmap(0, nullptr);

        m_quadVertexBufferView.BufferLocation = m_quadVertexBuffer->GetGPUVirtualAddress();
        m_quadVertexBufferView.SizeInBytes = quadVbSize;
        m_quadVertexBufferView.StrideInBytes = sizeof(common::VertexPCA);

        LOG_INFO("[Blending] geometry: opaque cube 8 vertices + %u indices (half-extent 0.9, alpha 1.0); transparent %u world-space quad vertices (5 quads, alpha 0.45, fixed far->near order: depths 5.2, 3.0, 2.6, 2.2, 1.8)",
                 kCubeIndexCount, kQuadVertexCount);
    }

    // =======================================================================
    // 4. 用同一对着色器（blending_msaa.hlsl）创建两个 PSO——差别全在固定功能状态：
    //    state:
    //    OPAQUE PSO
    //      BlendEnable        = FALSE                     -> 原样写入立方体颜色
    //      DepthEnable        = TRUE, DepthFunc = LESS
    //      DepthWriteMask     = ALL                       -> 立方体填充深度缓冲
    //      CullMode           = BACK, FrontCCW = TRUE     -> 从外侧看立方体面 CCW（同 depth_test）
    //      AlphaToCoverage    = FALSE
    //      SampleDesc         = {4, 0}, MultisampleEnable = TRUE
    //
    //    TRANSPARENT PSO
    //      BlendEnable        = TRUE                      -> 开启 alpha 混合
    //      SrcBlend           = SRC_ALPHA, DestBlend = INV_SRC_ALPHA, BlendOp = ADD
    //      SrcBlendAlpha      = SRC_ALPHA, DestBlendAlpha = INV_SRC_ALPHA, BlendOpAlpha = ADD
    //      RenderTargetWriteMask = RGBA                   -> 四个通道都写入
    //      DepthEnable        = TRUE, DepthFunc = LESS    -> 被立方体遮挡的四边形仍被拒绝
    //      DepthWriteMask     = ZERO                      -> 透明四边形从不写深度！
    //      CullMode           = NONE                      -> 四边形面向视图；两面可见
    //      AlphaToCoverage    = FALSE                     -> alpha 驱动混合，而非 MSAA 掩码
    //      SampleDesc         = {4, 0}, MultisampleEnable = TRUE
    //
    //    为什么透明绘制在所有不透明绘制之后：
    //      混合会读取目标像素（渲染目标）并与源颜色组合。如果不透明物体在透明物体之后绘制，
    //      它会直接覆盖混合结果（不透明物体关闭混合），而不是出现在其后。先绘制所有
    //      不透明几何会为每个像素填好颜色和深度；随后每个透明片元都能针对最终深度测试并
    //      叠加到最终不透明颜色上。
    //    为什么透明几何开启深度测试但关闭深度写入：
    //      开启测试会拒绝不透明立方体后面的透明片元；关闭写入防止较近的透明四边形写入
    //      深度缓冲，从而剔除它后面的其他透明四边形——透明表面不能通过深度互相遮挡；
    //      它们的顺序改由从后到前的绘制顺序处理。
    //    为什么关闭 AlphaToCoverage：
    //      Alpha-to-coverage 会把 pixel shader 的 alpha 输出变成 MSAA 覆盖掩码（通常
    //      用于关闭混合的镂空植被）。这里希望混合方程使用 alpha；关闭 A2C 也保证 4x MSAA
    //      边缘完全来自几何覆盖，这正是四边形对角边所展示的。
    // =======================================================================
    //      is meant for cutout foliage with blending typically disabled). Here we want the blend
    //      equation to use alpha; keeping A2C off also guarantees the 4x MSAA edges come purely
    //      from geometric coverage, which is what the quads' diagonal edges demonstrate.
    // =======================================================================
    void CreatePipelineStates() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/blending_msaa.ps.cso");
        ID3D12Device* device = m_context->Device();

        // 两个 PSO 的公共设置。
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};
        desc.InputLayout = common::VertexPCAInputLayout(); // POSITION float3 + COLOR float4
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = TRUE;
        desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = TRUE; // MSAA rasterization
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        desc.BlendState.AlphaToCoverageEnable = FALSE; // see "Why AlphaToCoverage is OFF" above
        desc.BlendState.IndependentBlendEnable = FALSE;

        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        desc.DepthStencilState.StencilEnable = FALSE;
        desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        D3D12_DEPTH_STENCILOP_DESC keepOp{};
        keepOp.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        keepOp.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.DepthStencilState.FrontFace = keepOp;
        desc.DepthStencilState.BackFace = keepOp;

        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {kSampleCount, 0}; // 4x MSAA: must match the RTV/DSV textures
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kMsaaColorFormat;
        desc.DSVFormat = kDepthFormat;
        desc.pRootSignature = m_rootSignature.Get();

        // -------- OPAQUE PSO：关闭混合、开启深度写入、背面剔除 --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC opaque = desc;
            D3D12_RENDER_TARGET_BLEND_DESC& rt = opaque.BlendState.RenderTarget[0];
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

            opaque.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            opaque.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;

            HR(device->CreateGraphicsPipelineState(&opaque, IID_PPV_ARGS(&m_opaquePipelineState)));
        }

        // -------- TRANSPARENT PSO：alpha 混合、关闭深度写入、不剔除 --------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC transparentPs = desc;
            D3D12_RENDER_TARGET_BLEND_DESC& rt = transparentPs.BlendState.RenderTarget[0];
            rt.BlendEnable = TRUE;
            rt.LogicOpEnable = FALSE;
            // out.rgb = src.rgb * src.a + dst.rgb * (1 - src.a)
            rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            // Alpha 通道遵循同一方程（out.a = src.a*src.a + dst.a*(1-src.a)）；
            // 窗口不显示 alpha，但保持对称以匹配 Vulkan 孪生实现。
            rt.SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

            transparentPs.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            transparentPs.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;

            HR(device->CreateGraphicsPipelineState(&transparentPs, IID_PPV_ARGS(&m_transparentPipelineState)));
        }

        LOG_INFO("PSOs created (1 shader pair: blending_msaa.vs %zu B / .ps %zu B; 4x MSAA SampleDesc{4,0}; opaque: blend OFF, depth write ALL, cull BACK; transparent: SRC_ALPHA/INV_SRC_ALPHA + ADD, depth write ZERO, cull NONE)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_opaquePipelineState;
    ComPtr<ID3D12PipelineState> m_transparentPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_msaaColor;
    ComPtr<ID3D12Resource> m_msaaDepth;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    ComPtr<ID3D12Resource> m_cubeVertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_cubeVertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};
    ComPtr<ID3D12Resource> m_quadVertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_quadVertexBufferView{};

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo