// ---------------------------------------------------------------------------
// [Render To Texture] D3D12 资源 —— 创建与一次性设置
//
// 从 RenderToTextureDemo.h 拆出（与 TextureSamplingResources.h /
// InstancingResources.h 相同模式）：本文件负责 Init() 中只创建一次的内容：
//   1. 场景根签名：b0 根常量 = 64 字节 mvp（同 depth_test）
//      + ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT。
//   2. Present 根签名：t0 SRV 描述符表 + 静态采样器 s0（POINT + CLAMP）；
//      完全没有常量。
//   3. 离屏颜色目标 + 深度目标及其描述符堆：
//        颜色：R8G8B8A8_UNORM，context.Width() x context.Height()，DEFAULT 堆，
//              初始状态 RENDER_TARGET，ALLOW_RENDER_TARGET，清屏值 = kClearColor
//        深度：D32_FLOAT，同尺寸，DEFAULT 堆，初始状态 DEPTH_WRITE，ALLOW_DEPTH_STENCIL
//        RTV ：1 个非 shader-visible 描述符，指向离屏颜色纹理
//        DSV ：1 个非 shader-visible 描述符，指向离屏深度纹理
//        SRV ：1 个 SHADER_VISIBLE 描述符，指向同一张离屏颜色纹理（present pass
//              把它作为 t0 读取）。一张纹理，两个视图（pass 1 用 RTV，pass 2 用 SRV）。
//   4. 立方体顶点/索引缓冲（8 x VertexPC + 36 个 uint16 索引，同 depth_test）。
//   5. 两个 PSO：
//        scene   -> RTVFormats[0] = R8G8B8A8_UNORM，DSVFormat = D32_FLOAT，
//                   BACK 剔除 + FrontCounterClockwise TRUE + LESS 深度测试/写入
//        present -> RTVFormats[0] = kBackBufferFormat，DSVFormat = UNKNOWN，关闭深度测试，
//                   CULL NONE（全屏三角形），InputLayout 为空（只用 SV_VertexID）
//
// 离屏目标的生命周期：
//   在 Init() 中创建一次并保持整个运行期，因为窗口固定为 1280x720，本项目尚未实现
//   swap chain / resize 重建。窗口 resize 需要释放并重建颜色纹理、深度纹理、RTV、DSV、SRV
//   （这些都在 CreateOffscreenTargets 中，便于集中处理）。Shutdown() 在 WaitForGpu() 之后
//   调用，因此 GPU 空闲，所有资源都可以安全释放。
//
// 一帧中的资源状态（pass 1 -> pass 2 -> 下一帧）：
//   离屏颜色：RENDER_TARGET -(barrier)-> PIXEL_SHADER_RESOURCE -(barrier)-> RENDER_TARGET
//   后台缓冲：PRESENT -(barrier)-> RENDER_TARGET -(barrier)-> PRESENT
//   离屏深度：始终留在 DEPTH_WRITE（只作为 DSV 使用；同 depth_test 的推理——
//             在用途改变前无需状态转换）
//
// 新概念的 D3D12 <-> Vulkan 对应：
//   离屏 RGBA8 纹理 + RTV + 独立 D32 深度/DSV <-> VkImage 颜色 + VkImageView + VkImage 深度 + VkImageView
//   RENDER_TARGET <-> COLOR_ATTACHMENT_OPTIMAL   <-> VkImageMemoryBarrier（render pass / pipeline barrier）
//   PIXEL_SHADER_RESOURCE <-> SHADER_READ_ONLY_OPTIMAL <-> VkImageMemoryBarrier（render pass / pipeline barrier）
//   SRV 描述符（t0）+ 静态采样器（s0 POINT/CLAMP） <-> VkDescriptorSet set 0：binding 0 SAMPLED_IMAGE，binding 1 SAMPLER
//   present DrawInstanced(3, 1, 0, 0) 无顶点输入 <-> vkCmdDraw(3, 1, 0, 0)，空顶点输入状态
//   b0 根常量 64B（仅场景 pass）                <-> push constants 64B，VERTEX 阶段
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class RenderToTextureResources {
public:
    static constexpr DXGI_FORMAT kOffscreenFormat = DXGI_FORMAT_R8G8B8A8_UNORM; // RGBA8 offscreen color
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;          // offscreen depth (same as depth_test)
    static constexpr UINT kCubeIndexCount = 36; // 6 faces * 2 triangles * 3 indices

    // 8 个立方体角点 + 逐顶点颜色，同 depth_test：场景 pass 就是同一个旋转立方体，
    // 只是渲染目标不同（离屏 RGBA8 而不是后台缓冲）。
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.0f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.0f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 个 uint16 索引，从外侧看每个面 CCW（同 depth_test；FrontCounterClockwise = TRUE）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateSceneRootSignature();
        CreatePresentRootSignature();
        CreateOffscreenTargets();
        CreateGeometry();
        CreatePipelineStates();
        CreateCommandList();
    }

    // 为当前帧槽重置 demo 命令列表。重置后的命令列表会忘记根签名、PSO 和描述符堆，
    // 因此 RenderToTextureDemo.h 在每个 pass 中都会重新绑定。
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_presentPipelineState.Reset();
        m_scenePipelineState.Reset();
        m_presentRootSignature.Reset();
        m_sceneRootSignature.Reset();
        m_srvHeap.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_depthBuffer.Reset();
        m_offscreenColor.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_vsSceneBytecode.clear();
        m_psSceneBytecode.clear();
        m_vsPresentBytecode.clear();
        m_psPresentBytecode.clear();
        m_context = nullptr;
    }

    // --- 场景 pass（pass 1：立方体 -> 离屏）---
    ID3D12RootSignature* SceneRootSignature() const { return m_sceneRootSignature.Get(); }
    ID3D12PipelineState* ScenePipelineState() const { return m_scenePipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE OffscreenRtvHandle() const { return m_rtvHeap->GetCPUDescriptorHandleForHeapStart(); }
    D3D12_CPU_DESCRIPTOR_HANDLE OffscreenDsvHandle() const { return m_dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
    ID3D12Resource* OffscreenColor() const { return m_offscreenColor.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- Present pass（pass 2：离屏 SRV -> 后台缓冲）---
    ID3D12RootSignature* PresentRootSignature() const { return m_presentRootSignature.Get(); }
    ID3D12PipelineState* PresentPipelineState() const { return m_presentPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvHeap() const { return m_srvHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OffscreenSrvTableHandle() const { return m_srvHeap->GetGPUDescriptorHandleForHeapStart(); }

private:
    // 用于极小静态立方体缓冲的 UPLOAD 堆（96 B 顶点 + 72 B 索引）；只写一次。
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
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(outResource)));
    }

    // =======================================================================
    // 1a. 场景根签名：与 depth_test 完全相同——一个 b0 根常量块 16 个 DWORD
    //     （64 字节 = float4x4 mvp），仅顶点着色器可见。
    // =======================================================================
    void CreateSceneRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in render_to_texture_scene.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = sizeof(float4x4)
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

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
            IID_PPV_ARGS(&m_sceneRootSignature)));
    }

    // =======================================================================
    // 1b. Present 根签名：没有常量，只有离屏纹理及其采样器：
    //     - 根参数 0：描述符表，含一个 PIXEL 阶段的 SRV（t0）
    //                  <-> Vulkan 描述符 set 0，binding 0（SAMPLED_IMAGE）
    //     - 静态采样器 s0：POINT 过滤 + CLAMP 寻址，PIXEL 阶段
    //                  <-> Vulkan 描述符 set 0，binding 1 的 VkSampler（SAMPLER）
    //     D3D12 把静态采样器烘焙进根签名（没有采样器堆，也没有绑定调用）；
    //     Vulkan 则把一个 VkSampler 对象写入描述符集。
    // =======================================================================
    void CreatePresentRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0; // register(t0) in render_to_texture_present.hlsl
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &srvRange;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        // POINT + CLAMP：1:1 全屏拷贝（原因见 render_to_texture_present.hlsl）。
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0; // register(s0)
        sampler.RegisterSpace = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1;
        desc.pParameters = &param;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        // present PSO 的输入布局为空（只用 vertex id），但保留该标志使根签名
        // 与场景根签名一致且无害。
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_presentRootSignature)));
    }

    // =======================================================================
    // 2. 离屏颜色 + 深度目标及其视图
    //    离屏颜色纹理不是 swap chain 后台缓冲：它位于 DEFAULT 堆，创建时即为 RENDER_TARGET
    //    状态（从不作为拷贝目标），并在同一块 GPU 内存上获得两个视图：
    //      * RTV（pass 1 作为渲染目标写入）
    //      * SRV（pass 2 在 pixel shader 中作为采样纹理读取）
    //    离屏深度缓冲只在 pass 1 内为立方体提供深度测试；pass 2 不绑定也不需要任何深度缓冲。
    // =======================================================================
    //    does not bind or need any depth buffer.
    // =======================================================================
    void CreateOffscreenTargets() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        // --- 颜色目标：RGBA8_UNORM，初始状态 RENDER_TARGET，清屏为 kClearColor ---
        D3D12_RESOURCE_DESC colorDesc{};
        colorDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        colorDesc.Width = width;
        colorDesc.Height = height;
        colorDesc.DepthOrArraySize = 1;
        colorDesc.MipLevels = 1;
        colorDesc.Format = kOffscreenFormat;
        colorDesc.SampleDesc = {1, 0};
        colorDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE colorClear{};
        colorClear.Format = kOffscreenFormat;
        for (int i = 0; i < 4; ++i) {
            colorClear.Color[i] = common::kClearColor[i];
        }

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &colorDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &colorClear, IID_PPV_ARGS(&m_offscreenColor)));

        // RTV 堆（仅 CPU，非 shader-visible）+ 指向离屏颜色纹理的 RTV。
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));
        device->CreateRenderTargetView(m_offscreenColor.Get(), nullptr, OffscreenRtvHandle());

        // --- 深度目标：D32_FLOAT，同尺寸，整个生命周期只用于 DEPTH_WRITE ---
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = width;
        depthDesc.Height = height;
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear, IID_PPV_ARGS(&m_depthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, OffscreenDsvHandle());

        // --- 指向同一张离屏颜色纹理的 SRV，放在 SHADER_VISIBLE 的 CBV/SRV/UAV 堆中 ---
        D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{};
        srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeapDesc.NumDescriptors = 1;
        srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)));

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kOffscreenFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_offscreenColor.Get(), &srvDesc,
                                         m_srvHeap->GetCPUDescriptorHandleForHeapStart());

        LOG_INFO("[RenderToTexture] offscreen %ux%u R8G8B8A8_UNORM (DEFAULT heap, initial RENDER_TARGET) + %s depth ready; RTV + DSV + SRV (one texture, two views); present sampler POINT+CLAMP",
                 width, height, "D32_FLOAT");
    }

    // =======================================================================
    // 3. 立方体几何：8 x VertexPC（192 字节）+ 36 个 uint16 索引（72 字节），同 depth_test
    // =======================================================================
    void CreateGeometry() {
        const UINT vbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC); // 24 bytes: float3 pos + float3 color

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;
    }

    // =======================================================================
    // 4. 两个 PSO，每个 pass 一个
    //    场景 PSO  ：输出格式 R8G8B8A8_UNORM + D32 深度；光栅化/深度状态同 depth_test
    //                 （BACK 剔除，CCW 正面，LESS 深度测试 + 写入）。
    //    Present PSO：输出格式 = 后台缓冲格式；关闭深度且 DSVFormat = UNKNOWN（全屏三角形
    //                 不进行深度测试，也从不读写深度）；CULL NONE；输入布局为空，
    //                 因为 VSMain 只使用 SV_VertexID。
    // =======================================================================
    void CreatePipelineStates() {
        m_vsSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.vs.cso");
        m_psSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_scene.ps.cso");
        m_vsPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.vs.cso");
        m_psPresentBytecode = common::LoadBinaryFile(SHADER_DIR "/render_to_texture_present.ps.cso");

        // -------- 场景 PSO（立方体 -> 离屏 RGBA8 + D32 深度）--------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsSceneBytecode.data(), m_vsSceneBytecode.size()};
            desc.PS = {m_psSceneBytecode.data(), m_psSceneBytecode.size()};
            desc.InputLayout = common::VertexPCInputLayout();
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
            desc.RasterizerState.FrontCounterClockwise = TRUE;
            desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
            desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
            desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
            desc.RasterizerState.DepthClipEnable = TRUE;
            desc.RasterizerState.MultisampleEnable = FALSE;
            desc.RasterizerState.AntialiasedLineEnable = FALSE;
            desc.RasterizerState.ForcedSampleCount = 0;
            desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

            D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[0];
            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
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

            desc.DepthStencilState.DepthEnable = TRUE;
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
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
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = kOffscreenFormat;
            desc.DSVFormat = kDepthFormat;
            desc.pRootSignature = m_sceneRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_scenePipelineState)));
        }

        // -------- Present PSO（全屏三角形：离屏 SRV -> 后台缓冲）--------
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.VS = {m_vsPresentBytecode.data(), m_vsPresentBytecode.size()};
            desc.PS = {m_psPresentBytecode.data(), m_psPresentBytecode.size()};
            // 空输入布局：VSMain 用 SV_VertexID 构建全屏三角形，因此不绑定顶点缓冲，
            // 也不声明任何输入元素。
            desc.InputLayout = {nullptr, 0};
            desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

            desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            desc.RasterizerState.FrontCounterClockwise = FALSE;
            desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
            desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
            desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
            desc.RasterizerState.DepthClipEnable = TRUE;
            desc.RasterizerState.MultisampleEnable = FALSE;
            desc.RasterizerState.AntialiasedLineEnable = FALSE;
            desc.RasterizerState.ForcedSampleCount = 0;
            desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

            D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[0];
            desc.BlendState.AlphaToCoverageEnable = FALSE;
            desc.BlendState.IndependentBlendEnable = FALSE;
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

            // Present pass 完全没有深度缓冲：全屏三角形直接在裁剪空间绘制（z = 0），
            // 每个像素恰好覆盖一次，最终颜色就是采样到的离屏纹素——深度测试不会改变任何结果。
            // 
            desc.DepthStencilState.DepthEnable = FALSE;
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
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
            desc.SampleDesc = {1, 0};
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
            desc.DSVFormat = DXGI_FORMAT_UNKNOWN; // no depth attachment in the present pass
            desc.pRootSignature = m_presentRootSignature.Get();

            HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_presentPipelineState)));
        }

        LOG_INFO("PSO created (scene pass -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth, back-face culling; present pass -> back buffer, SV_VertexID fullscreen triangle, no depth)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    // 两个根签名 + 两个 PSO（每个 pass 一对）。
    ComPtr<ID3D12RootSignature> m_sceneRootSignature;
    ComPtr<ID3D12RootSignature> m_presentRootSignature;
    ComPtr<ID3D12PipelineState> m_scenePipelineState;
    ComPtr<ID3D12PipelineState> m_presentPipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    // 场景立方体几何。
    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    // 离屏目标：颜色纹理 + RTV + SRV，深度纹理 + DSV。
    ComPtr<ID3D12Resource> m_offscreenColor;
    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;

    std::vector<std::uint8_t> m_vsSceneBytecode;
    std::vector<std::uint8_t> m_psSceneBytecode;
    std::vector<std::uint8_t> m_vsPresentBytecode;
    std::vector<std::uint8_t> m_psPresentBytecode;
};

} // namespace demo