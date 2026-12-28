// ---------------------------------------------------------------------------
// [Resize + Swap Chain Rebuild] D3D12 resources — creation and one-time setup
//
// The scene is intentionally the depth_test rotating cube: this example is about window resize
// and swap-chain recreation, not about new rendering features. The shared shader
// shaders/depth_test.hlsl is reused UNCHANGED (no copy): the demo loads the already compiled
// SHADER_DIR/depth_test.vs.cso and depth_test.ps.cso, which the depth_test shader set builds.
//
// What lives here (created once, independent of the client size):
//   * root signature : b0 root constants 16 DWORDs (64-byte mvp), VERTEX visibility, ALLOW_IA
//   * PSO            : depth_test PSO verbatim (VertexPC layout, cull BACK + CCW, LESS depth test
//                      + write ALL, blend OFF, D32_FLOAT depth, RGBA8_UNORM RTV)
//   * cube VB/IB     : VertexPC 8 vertices + 36 uint16 indices (same cube as depth_test)
//   * command list   : direct command list reset per frame with the slot's allocator
//
// What is SIZE-DEPENDENT and therefore rebuilt in RebuildDepthTarget() after every swap chain
// resize:
//   * the D32_FLOAT depth buffer (its Width/Height are fixed at creation)
//   * its DSV descriptor heap/descriptor
//
// Why the PSO does NOT need to be rebuilt on resize:
//   A graphics PSO captures formats, states, shaders and sample count, but NOT the render target
//   or depth buffer pixel dimensions. Viewport and scissor rectangle are dynamic state set per
//   command list (RSSetViewports/RSSetScissorRects), and the projection matrix is a per-frame
//   constant, so the same PSO keeps working after ResizeBuffers. What DOES have to change:
//   swap-chain back buffers + RTVs (see d3d12::Context::Resize), the depth buffer + DSV
//   (below), and the viewport/scissor/projection (ResizeSwapchainDemo.h).
//
// Release ordering on resize:
//   d3d12::Context::Resize() calls WaitForGpu() BEFORE releasing the old back buffers. Only after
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
        // Initial depth target for the startup size (context.Init already created the swap chain).
        RebuildDepthTarget(context.Device(), context.Width(), context.Height());
    }

    // Resets the per-frame command list for this slot (reset forgets PSO/root/IA bindings).
    ID3D12GraphicsCommandList* BeginRecording(UINT slot) {
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), nullptr));
        return m_cmdList.Get();
    }

    // Recreates the depth buffer + DSV for a new size. The caller guarantees the GPU is idle
    // (d3d12::Context::Resize called WaitForGpu() before releasing the old back buffers) and has
    // already updated context.Width()/Height().
    void RebuildDepthTarget(ID3D12Device* device, UINT width, UINT height) {
        // Drop the old size-dependent views and texture first. Releasing the DSV heap removes the
        // descriptor that references the old depth texture; the depth texture itself is then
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
    // The depth_test cube geometry, unchanged (VertexPC 24 bytes: position float3 + color float3).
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

    // 36 uint16 indices, CCW from outside (matches FrontCounterClockwise = TRUE in the PSO).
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

    // Root signature identical to depth_test: one b0 root-constant block, 16 DWORDs = 64-byte mvp.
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

    // PSO identical to depth_test. It is created ONCE and survives ResizeBuffers: formats, culling,
    // depth state and shaders do not depend on the render target pixel dimensions; viewport and
    // scissor are dynamic command-list state, and mvp is a per-frame root constant.
    void CreatePipelineState() {
        // Reuse the depth_test shader outputs — never a copy of depth_test.hlsl.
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