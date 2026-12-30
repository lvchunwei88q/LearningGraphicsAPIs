// ---------------------------------------------------------------------------
// [Resource States] D3D12 资源 —— 创建与一次性设置
//
// 所有东西都在 Init() 里创建一次：
//   1. 场景根签名：16 个 DWORD（64 字节 = float4x4 mvp）的 b0 root constants，VERTEX，
//      ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT。
//   2. 显示根签名：t0 SRV 描述符表（PIXEL）+ 静态采样器 s0
//      （POINT + CLAMP，PIXEL），ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT。
//   3. 计算根签名：2 个 DWORD（uint width, uint height）的 b0 root constants + u0 UAV
//      描述符表；无静态采样器，无输入布局标志（只做计算）。
//   4. 纹理（context.Width() x context.Height()）：
//        offscreen  : R8G8B8A8_UNORM，DEFAULT 堆，ALLOW_RENDER_TARGET | ALLOW_UNORDERED_ACCESS，
//                     初始状态 RENDER_TARGET。这就是每帧走完整
//                     状态循环的那张纹理：
//                       RENDER_TARGET
//                         -> PIXEL_SHADER_RESOURCE  （display pass 1 采样它）
//                         -> COPY_SOURCE            （拷到 copyTarget）
//                         -> UNORDERED_ACCESS       （计算着色器通过 u0 写它）
//                         -> PIXEL_SHADER_RESOURCE  （最终显示采样它）
//                         -> RENDER_TARGET          （回到初始状态，供下一帧）
//        copyTarget : R8G8B8A8_UNORM，DEFAULT 堆，无特殊标志，初始状态 COPY_DEST。
//                     只作为 CopyTextureRegion 的目标，所以跨帧保持 COPY_DEST
//                     （无需迁移；D3D12 要求拷贝时处于 COPY_DEST）。
//        depth      : D32_FLOAT，DEFAULT 堆，ALLOW_DEPTH_STENCIL，初始状态 DEPTH_WRITE。
//                     只被场景 pass 的 DSV 使用，所以永远保持 DEPTH_WRITE。
//      RTV 堆：1 个仅 CPU 描述符（offscreen）
//      DSV 堆：1 个仅 CPU 描述符（depth）
//      SRV/UAV 堆：2 个 SHADER_VISIBLE 描述符 —— 索引 0 = offscreen 的 SRV
//                    （R8G8B8A8_UNORM），索引 1 = offscreen 的 UAV（R8G8B8A8_UNORM，2D，mip 0）。
//   5. 立方体几何：8 个 VertexPC + 36 个 uint16 索引，与 depth_test 相同。
//   6. 三个 PSO：
//        scene   : RTVFormats[0] = R8G8B8A8_UNORM，DSVFormat = D32_FLOAT，BACK 剔除 + CCW，
//                  LESS 深度测试/写入，VertexPC 输入布局
//        display : RTVFormats[0] = 后备缓冲格式，DSV UNKNOWN，深度关闭，CULL NONE，
//                  空输入布局（SV_VertexID 全屏三角形）
//        compute : CS = resource_states_compute.cs.cso，root = 计算根签名
//
// 新概念的 D3D12 <-> Vulkan 对照：
//   RENDER_TARGET -> PIXEL_SHADER_RESOURCE       <-> COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> COPY_SOURCE         <-> SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL
//   COPY_SOURCE -> UNORDERED_ACCESS              <-> TRANSFER_SRC_OPTIMAL -> GENERAL
//   UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE    <-> GENERAL -> SHADER_READ_ONLY_OPTIMAL
//   PIXEL_SHADER_RESOURCE -> RENDER_TARGET       <-> SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
//   CopyTextureRegion(offscreen -> copyTarget)   <-> vkCmdCopyImage（或 vkCmdCopyImageToBuffer）
//   copyTarget 保持 COPY_DEST                     <-> copyTarget 保持 TRANSFER_DST_OPTIMAL
//   Dispatch 之后的 UAV barrier                  <-> 计算着色器写入 -> 片段着色器读取 的内存屏障
//   u0 UAV 表（SRV/UAV 堆索引 1）                <-> set 0 binding 0 存储图像（GENERAL 布局）
//   b0 {uint width; uint height}（2 个 DWORD）    <-> push constants 8 字节，COMPUTE 阶段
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

class ResourceStatesResources {
public:
    static constexpr DXGI_FORMAT kOffscreenFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
    static constexpr UINT kCubeIndexCount = 36; // 6 个面 * 2 个三角形 * 3 个索引

    // 与 depth_test 相同的 8 个角点 + 颜色：场景 pass 渲染同一个旋转立方体。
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

    // 36 个 uint16 索引，每个面从外侧看为逆时针（同 depth_test；FrontCounterClockwise TRUE）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z 面
        1, 0, 3, 1, 3, 2, // -Z 面
        1, 2, 6, 1, 6, 5, // +X 面
        0, 4, 7, 0, 7, 3, // -X 面
        3, 7, 6, 3, 6, 2, // +Y 面
        0, 1, 5, 0, 5, 4, // -Y 面
    };

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateSceneRootSignature();
        CreateDisplayRootSignature();
        CreateComputeRootSignature();
        CreateTexturesAndViews();
        CreateGeometry();
        CreateScenePipelineState();
        CreateDisplayPipelineState();
        CreateComputePipelineState();
        CreateCommandList();
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_computePipelineState.Reset();
        m_displayPipelineState.Reset();
        m_scenePipelineState.Reset();
        m_computeRootSignature.Reset();
        m_displayRootSignature.Reset();
        m_sceneRootSignature.Reset();
        m_srvUavHeap.Reset();
        m_dsvHeap.Reset();
        m_rtvHeap.Reset();
        m_depthBuffer.Reset();
        m_copyTarget.Reset();
        m_offscreen.Reset();
        m_indexBuffer.Reset();
        m_vertexBuffer.Reset();
        m_csBytecode.clear();
        m_psDisplayBytecode.clear();
        m_vsDisplayBytecode.clear();
        m_psSceneBytecode.clear();
        m_vsSceneBytecode.clear();
        m_context = nullptr;
    }

    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    // --- 场景 pass：立方体 -> offscreen R8G8B8A8_UNORM 渲染目标 + D32_FLOAT 深度 ---
    ID3D12RootSignature* SceneRootSignature() const { return m_sceneRootSignature.Get(); }
    ID3D12PipelineState* ScenePipelineState() const { return m_scenePipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE OffscreenRtvHandle() const {
        return m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE DepthDsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    ID3D12Resource* OffscreenTexture() const { return m_offscreen.Get(); }
    ID3D12Resource* CopyTargetTexture() const { return m_copyTarget.Get(); }
    ID3D12Resource* DepthBuffer() const { return m_depthBuffer.Get(); }
    const D3D12_VERTEX_BUFFER_VIEW& VertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& IndexBufferView() const { return m_indexBufferView; }

    // --- display pass 1 与最终 display：把 offscreen 作为 t0 采样 -> 后备缓冲 ---
    ID3D12RootSignature* DisplayRootSignature() const { return m_displayRootSignature.Get(); }
    ID3D12PipelineState* DisplayPipelineState() const { return m_displayPipelineState.Get(); }
    ID3D12DescriptorHeap* SrvUavHeap() const { return m_srvUavHeap.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OffscreenSrvTableHandle() const {
        return m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();
    }

    // --- 计算 pass：以 UNORDERED_ACCESS 通过 u0 写 offscreen ---
    ID3D12RootSignature* ComputeRootSignature() const { return m_computeRootSignature.Get(); }
    ID3D12PipelineState* ComputePipelineState() const { return m_computePipelineState.Get(); }
    D3D12_GPU_DESCRIPTOR_HANDLE OffscreenUavTableHandle() const {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<UINT64>(m_srvUavIncrement); // 描述符索引 1
        return handle;
    }

private:
    D3D12_CPU_DESCRIPTOR_HANDLE SrvUavCpuHandle(UINT index) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * m_srvUavIncrement;
        return handle;
    }

    // UPLOAD 堆用于极小的静态立方体缓冲（192 B 顶点 + 72 B 索引）；只写一次。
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
    // 1. 场景根签名：b0 = 16 个 DWORD（64 字节 = 一个 float4x4 mvp），VERTEX 阶段。
    // =======================================================================
    void CreateSceneRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // 对应 resource_states_scene.hlsl 里的 register(b0)
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 字节 = float4x4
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
    // 2. 显示根签名：t0 SRV 描述符表（1 个）+ 静态采样器 s0（POINT + CLAMP），
    //    都在 PIXEL 阶段。
    // =======================================================================
    void CreateDisplayRootSignature() {
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1; // 只有 t0
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &srvRange;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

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
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_displayRootSignature)));
    }

    // =======================================================================
    // 3. 计算根签名：b0 = 2 个 DWORD（width, height）+ u0 UAV 描述符表（1 个）。
    // =======================================================================
    void CreateComputeRootSignature() {
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1; // 只有 u0
        uavRange.BaseShaderRegister = 0;
        uavRange.RegisterSpace = 0;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0; // 对应 resource_states_compute.hlsl 里的 register(b0)
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 2; // 2 * 4 = 8 字节 = uint width, uint height
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &uavRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            IID_PPV_ARGS(&m_computeRootSignature)));
    }

    // =======================================================================
    // 4. 纹理与视图：offscreen（RT+UAV）、copyTarget（COPY_DEST）、depth（DSV）
    // =======================================================================
    void CreateTexturesAndViews() {
        ID3D12Device* device = m_context->Device();
        const UINT width = m_context->Width();
        const UINT height = m_context->Height();

        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC textureDesc{};
        textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureDesc.Width = width;
        textureDesc.Height = height;
        textureDesc.DepthOrArraySize = 1;
        textureDesc.MipLevels = 1;
        textureDesc.Format = kOffscreenFormat;
        textureDesc.SampleDesc = {1, 0};
        textureDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        // --- offscreen：每帧走完整状态循环的那个资源 ---
        // ALLOW_RENDER_TARGET 供 pass 1 的 RTV，ALLOW_UNORDERED_ACCESS 供计算顺路使用。
        D3D12_RESOURCE_DESC offscreenDesc = textureDesc;
        offscreenDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        D3D12_CLEAR_VALUE offscreenClear{};
        offscreenClear.Format = kOffscreenFormat;
        std::memcpy(offscreenClear.Color, common::kClearColor, sizeof(offscreenClear.Color));

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &offscreenDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &offscreenClear,
            IID_PPV_ARGS(&m_offscreen)));

        // --- copyTarget：只作为 CopyTextureRegion 的目标，保持 COPY_DEST ---
        D3D12_RESOURCE_DESC copyDesc = textureDesc;
        copyDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &copyDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&m_copyTarget)));

        // --- depth：仅作 DSV，全程保持 DEPTH_WRITE ---
        D3D12_RESOURCE_DESC depthDesc = textureDesc;
        depthDesc.Format = kDepthFormat;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = kDepthFormat;
        depthClear.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear,
            IID_PPV_ARGS(&m_depthBuffer)));

        // --- RTV 堆：1 个仅 CPU 描述符，给 offscreen 颜色目标 ---
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)));

        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = kOffscreenFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(m_offscreen.Get(), &rtvDesc, OffscreenRtvHandle());

        // --- DSV 堆：1 个仅 CPU 描述符，给场景 pass 深度 ---
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, DepthDsvHandle());

        // --- SRV/UAV 堆：2 个 SHADER_VISIBLE 描述符：索引 0 SRV，索引 1 UAV ---
        D3D12_DESCRIPTOR_HEAP_DESC srvUavHeapDesc{};
        srvUavHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvUavHeapDesc.NumDescriptors = 2;
        srvUavHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HR(device->CreateDescriptorHeap(&srvUavHeapDesc, IID_PPV_ARGS(&m_srvUavHeap)));
        m_srvUavIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = kOffscreenFormat;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(m_offscreen.Get(), &srvDesc, SrvUavCpuHandle(0));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = kOffscreenFormat;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavDesc.Texture2D.MipSlice = 0;
        uavDesc.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(m_offscreen.Get(), nullptr, &uavDesc,
                                          SrvUavCpuHandle(1));

        LOG_INFO("[ResourceStates] offscreen %ux%u R8G8B8A8_UNORM (RT+UAV, initial RENDER_TARGET), copyTarget R8G8B8A8_UNORM (COPY_DEST), depth D32_FLOAT (DEPTH_WRITE); 1 RTV, 1 DSV, 2 SRV/UAV descriptors",
                 width, height);
    }

    // =======================================================================
    // 5. 立方体几何：8 个 VertexPC + 36 个 uint16 索引，同 depth_test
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
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC);

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT;
    }

    static void DisableBlend(D3D12_RENDER_TARGET_BLEND_DESC& rt) {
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

    // =======================================================================
    // 6a. 场景 PSO：立方体 -> offscreen R8G8B8A8_UNORM + D32_FLOAT 深度
    // =======================================================================
    void CreateScenePipelineState() {
        m_vsSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.vs.cso");
        m_psSceneBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_scene.ps.cso");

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

        desc.BlendState.AlphaToCoverageEnable = FALSE;
        desc.BlendState.IndependentBlendEnable = FALSE;
        DisableBlend(desc.BlendState.RenderTarget[0]);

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

        HR(m_context->Device()->CreateGraphicsPipelineState(
            &desc, IID_PPV_ARGS(&m_scenePipelineState)));
    }

    // =======================================================================
    // 6b. 显示 PSO：全屏三角形 -> 后备缓冲（无深度，不剔除）
    // =======================================================================
    void CreateDisplayPipelineState() {
        m_vsDisplayBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.vs.cso");
        m_psDisplayBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_display.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsDisplayBytecode.data(), m_vsDisplayBytecode.size()};
        desc.PS = {m_psDisplayBytecode.data(), m_psDisplayBytecode.size()};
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

        desc.BlendState.AlphaToCoverageEnable = FALSE;
        desc.BlendState.IndependentBlendEnable = FALSE;
        DisableBlend(desc.BlendState.RenderTarget[0]);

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
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        desc.pRootSignature = m_displayRootSignature.Get();

        HR(m_context->Device()->CreateGraphicsPipelineState(
            &desc, IID_PPV_ARGS(&m_displayPipelineState)));
    }

    // =======================================================================
    // 6c. 计算 PSO：通过 UAV 原地给 offscreen RGBA8_UNORM 纹理上色
    // =======================================================================
    void CreateComputePipelineState() {
        m_csBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_states_compute.cs.cso");

        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = m_computeRootSignature.Get();
        desc.CS = {m_csBytecode.data(), m_csBytecode.size()};
        desc.NodeMask = 0;
        desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

        HR(m_context->Device()->CreateComputePipelineState(
            &desc, IID_PPV_ARGS(&m_computePipelineState)));

        LOG_INFO("PSO created (scene -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth; display -> back buffer, 1 SRV + POINT/CLAMP sampler; compute -> u0 UAV, 8x8 groups)");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    d3d12::Context* m_context = nullptr;

    ComPtr<ID3D12RootSignature> m_sceneRootSignature;
    ComPtr<ID3D12RootSignature> m_displayRootSignature;
    ComPtr<ID3D12RootSignature> m_computeRootSignature;
    ComPtr<ID3D12PipelineState> m_scenePipelineState;
    ComPtr<ID3D12PipelineState> m_displayPipelineState;
    ComPtr<ID3D12PipelineState> m_computePipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_offscreen;
    ComPtr<ID3D12Resource> m_copyTarget;
    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvUavHeap;
    UINT m_srvUavIncrement = 0;

    std::vector<std::uint8_t> m_vsSceneBytecode;
    std::vector<std::uint8_t> m_psSceneBytecode;
    std::vector<std::uint8_t> m_vsDisplayBytecode;
    std::vector<std::uint8_t> m_psDisplayBytecode;
    std::vector<std::uint8_t> m_csBytecode;
};

} // 命名空间 demo