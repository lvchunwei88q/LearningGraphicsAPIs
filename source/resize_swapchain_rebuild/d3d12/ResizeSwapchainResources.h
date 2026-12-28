// ---------------------------------------------------------------------------
// [Resize + Swap Chain Rebuild] D3D12 资源 —— 创建与一次性初始化
//
// 场景特意使用 depth_test 的旋转立方体：本示例关注窗口 resize 与 swap chain 重建，
// 而不是新的渲染特性。共享着色器 shaders/depth_test.hlsl 原样复用（不复制）：demo
// 直接加载已编译好的 SHADER_DIR/depth_test.vs.cso 与 depth_test.ps.cso，它们由
// depth_test 着色器集构建。
//
// 这里的内容（只创建一次，与客户区尺寸无关）：
//   * root signature ：b0 root constants 16 个 DWORD（64 字节 mvp），VERTEX 可见性，ALLOW_IA
//   * PSO            ：与 depth_test 完全一致的 PSO（VertexPC 布局、cull BACK + CCW、LESS 深度测试
//                      + 写 ALL、混合 OFF、D32_FLOAT 深度、RGBA8_UNORM RTV）
//   * cube VB/IB     ：VertexPC 8 个顶点 + 36 个 uint16 索引（与 depth_test 相同的立方体）
//   * command list   ：直接命令列表，每帧用当前 slot 的 allocator 重置
//
// 与尺寸相关、因此在每次 swap chain resize 后都要在 RebuildDepthTarget() 中重建的内容：
//   * D32_FLOAT 深度缓冲（其 Width/Height 在创建时固定）
//   * 它的 DSV 描述符堆/描述符
//
// 为什么 resize 时 PSO 不需要重建：
//   图形 PSO 捕获的是格式、状态、着色器和采样数，而不是渲染目标或深度缓冲的像素尺寸。
//   Viewport 和 scissor 矩形是每帧通过命令列表设置的动态状态（RSSetViewports/RSSetScissorRects），
//   投影矩阵是每帧常量，因此同一个 PSO 在 ResizeBuffers 之后继续可用。真正必须变化的是：
//   swap-chain 后台缓冲 + RTV（见 d3d12::Context::Resize）、深度缓冲 + DSV
//   （见下文），以及 viewport/scissor/投影（见 ResizeSwapchainDemo.h）。
//
// resize 时的释放顺序：
//   d3d12::Context::Resize() 在释放旧后台缓冲之前先调用 WaitForGpu()。只有等它返回后，
//   这里才释放旧深度缓冲和 DSV 堆，因此此时 GPU 已空闲，不会有命令列表仍在引用它们。
// ---------------------------------------------------------------------------
//   it returns do we release the old depth buffer and DSV heap here, so the GPU is already idle
//   and no command list can still reference them.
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

class ResizeSwapchainResources {
public:
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // same as depth_test
    static constexpr UINT kCubeIndexCount = 36;                        // 6 faces * 2 triangles * 3

    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateBuffers();
        CreatePipelineState();
        CreateCommandList();
        // 启动尺寸的初始深度目标（context.Init 已经创建了 swap chain）。
        RebuildDepthTarget(context.Device(), context.Width(), context.Height());
    }

    // 为当前 slot 重置每帧命令列表（Reset 会清除 PSO/root/IA 绑定）。
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    // 为新尺寸重建深度缓冲 + DSV。调用方保证 GPU 已空闲
    // （d3d12::Context::Resize 在释放旧后台缓冲前调用了 WaitForGpu()），并且已经
    // 更新 context.Width()/Height()。
    void RebuildDepthTarget(ID3D12Device* device, UINT width, UINT height) {
        // 先丢弃旧的大小相关视图和纹理。释放 DSV 堆会移除引用旧深度纹理的
        // 描述符；随后在创建替代资源之前释放深度纹理本身。
        // released before the replacement is created.
        m_dsvHeap.Reset();
        m_depthBuffer.Reset();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT; // depth lives in GPU-local memory

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = width;  // <- the whole reason this resource must be recreated on resize
        depthDesc.Height = height;
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; // required for a DSV

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kDepthFormat;
        clearValue.DepthStencil = {1.0f, 0};

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue, IID_PPV_ARGS(&m_depthBuffer)));

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        heapDesc.NumDescriptors = 1;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_dsvHeap)));

        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = kDepthFormat;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, DsvHandle());

        LOG_INFO("[resize] depth target rebuilt: %ux%u D32_FLOAT + DSV (keep depth in DEPTH_WRITE; clear to 1.0 every frame)",
                 width, height);
    }

    void Shutdown() {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
        m_context = nullptr;
    }

    ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }
    ID3D12PipelineState* PipelineState() const { return m_pipelineState.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    const D3D12_VERTEX_BUFFER_VIEW& CubeVertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& CubeIndexBufferView() const { return m_indexBufferView; }
    ID3D12Resource* DepthBuffer() const { return m_depthBuffer.Get(); }

private:
    // 与 depth_test 相同的立方体几何（VertexPC 24 字节：position float3 + color float3）。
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

    // 36 个 uint16 索引，从外侧看为 CCW（匹配 PSO 中的 FrontCounterClockwise = TRUE）。
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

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

    // 与 depth_test 相同的 root signature：一个 b0 root-constant 块，16 个 DWORD = 64 字节 mvp。
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in shaders/depth_test.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 64 bytes = float4x4
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; // only the vertex shader reads mvp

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

    void CreateBuffers() {
        const UINT vbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC); // 24 bytes

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT; // one uint16 index = 2 bytes
    }

    // 与 depth_test 相同的 PSO。它只创建一次并在 ResizeBuffers 后继续存活：格式、剔除、
    // 深度状态和着色器都不依赖渲染目标的像素尺寸；viewport 和 scissor 是命令列表动态状态，
    // mvp 是每帧 root constant。
    void CreatePipelineState() {
        // 复用 depth_test 的着色器输出 —— 绝不复制 depth_test.hlsl。
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};
        desc.InputLayout = common::VertexPCInputLayout(); // POSITION float3 + COLOR float3
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        desc.RasterizerState.FrontCounterClockwise = TRUE; // cube indices are CCW from outside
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
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat; // RGBA8_UNORM (unchanged by resize)
        desc.DSVFormat = kDepthFormat;
        desc.pRootSignature = m_rootSignature.Get();

        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created once from depth_test shaders (VS %zu B / PS %zu B); it has no size dependency and is reused across ResizeBuffers",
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
    ComPtr<ID3D12PipelineState> m_pipelineState;
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12Resource> m_vertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};
    ComPtr<ID3D12Resource> m_indexBuffer;
    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    ComPtr<ID3D12Resource> m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo