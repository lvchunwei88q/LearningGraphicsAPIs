// ---------------------------------------------------------------------------
// [Depth Test] D3D12 example — a rotating 3D cube
//
// What this example adds over resource_binding:
//   1. Index buffer      : 8 cube vertices + 36 uint16 indices (each face CCW when seen from outside)
//   2. Depth buffer      : D32_FLOAT, cleared to 1.0, LESS test, depth writes on -> hidden faces are not drawn
//   3. MVP               : model * view * projection (CommonMath.h: right-handed, depth 0..1)
//   4. Back-face culling : CullMode = BACK; FrontCounterClockwise = TRUE so our CCW faces are "front"
//   5. Per-frame constants: 64-byte { float4x4 mvp } passed as root constants b0 (Vulkan: push constants)
//
// D3D12 <-> Vulkan mapping (the Vulkan twin lives in source/depth_test/vulkan/):
//   root signature b0 (32-bit constants) <-> push constant block (64 bytes, VK_SHADER_STAGE_VERTEX_BIT)
//   D32_FLOAT depth texture + DSV          <-> VkImage depth attachment + VkImageView (aspect DEPTH)
//   ClearDepthStencilView(1.0)             <-> depth attachment loadOp CLEAR, clearValue {1.0}
//   DepthStencilState (LESS, write on)     <-> VkPipelineDepthStencilStateCreateInfo (LESS, write on)
//   CullMode BACK + FrontCounterClockwise  <-> cullMode BACK + frontFace = COUNTER_CLOCKWISE
//                                             (measured on the Vulkan twin with its negative-height
//                                             viewport: CLOCKWISE draws the cube inside-out)
//   IASetIndexBuffer + DrawIndexedInstanced<-> vkCmdBindIndexBuffer + vkCmdDrawIndexed
//   explicit ResourceBarrier on back buffer<-> render pass handles attachment layouts
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "CommonConfig.h"
#include "CommonMath.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Vertex.h"

namespace demo {

using Microsoft::WRL::ComPtr;

class DepthTestDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreateDepthBuffer();
        CreateBuffers();
        CreatePipelineState();
        CreateCommandList();
    }

    // info.time drives the cube rotation (same clock as the pre-refactor demos).
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitForGpu(); the context itself is shut down afterwards by the runner.
    void Shutdown(d3d12::Context&) {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_vertexBuffer.Reset();
        m_indexBuffer.Reset();
        m_depthBuffer.Reset();
        m_dsvHeap.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
    }

private:
    static constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT; // matches Vulkan VK_FORMAT_D32_FLOAT
    static constexpr UINT kCubeIndexCount = 36;                        // 6 faces * 2 triangles * 3 indices

    // 8 cube corners, positions in [-1, 1]^3. Each corner gets an RGB color derived from its
    // position (x -> red, y -> green, z -> blue, kept in [0.25, 1.0] so no corner is invisible
    // against the black clear color), which makes the faces distinguishable while rotating.
    static constexpr common::VertexPC kCubeVertices[8] = {
        {{-1.0f, -1.0f, -1.0f}, {0.25f, 0.25f, 0.25f}}, // 0: back-bottom-left
        {{ 1.0f, -1.0f, -1.0f}, {1.00f, 0.25f, 0.25f}}, // 1: back-bottom-right
        {{ 1.0f,  1.0f, -1.0f}, {1.00f, 1.00f, 0.25f}}, // 2: back-top-right
        {{-1.0f,  1.0f, -1.0f}, {0.25f, 1.00f, 0.25f}}, // 3: back-top-left
        {{-1.0f, -1.0f,  1.0f}, {0.25f, 0.25f, 1.00f}}, // 4: front-bottom-left
        {{ 1.0f, -1.0f,  1.0f}, {1.00f, 0.25f, 1.00f}}, // 5: front-bottom-right
        {{ 1.0f,  1.0f,  1.00f}, {1.00f, 1.00f, 1.00f}}, // 6: front-top-right
        {{-1.0f,  1.0f,  1.00f}, {0.25f, 1.00f, 1.00f}}, // 7: front-top-left
    };

    // 36 uint16 indices: 12 triangles covering the 6 faces. Every face is wound counter-clockwise
    // when viewed from OUTSIDE the cube (right-handed cross(b-a, c-a) points along the outward normal).
    // The PSO sets FrontCounterClockwise = TRUE, so these are the front faces and the opposite side
    // of each face is culled. The Vulkan twin was measured to need frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE
    // as well: CLOCKWISE there renders the cube inside-out (see its DepthTestDemo.h for the measurement).
    static constexpr std::uint16_t kCubeIndices[36] = {
        4, 5, 6, 4, 6, 7, // +Z face
        1, 0, 3, 1, 3, 2, // -Z face
        1, 2, 6, 1, 6, 5, // +X face
        0, 4, 7, 0, 7, 3, // -X face
        3, 7, 6, 3, 6, 2, // +Y face
        0, 1, 5, 0, 5, 4, // -Y face
    };

    // Small helper: a buffer that lives in the UPLOAD heap is CPU-writable and directly GPU-readable,
    // so a few hundred bytes of static geometry can be memcpy'd in without a staging copy.
    // (For large or frequently updated resources, DEFAULT heap + staging buffer + CopyBufferRegion is better.)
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
    // 1. Root signature: one parameter, b0 root constants holding mvp (64 bytes = 16 DWORDs)
    //    D3D12 root constants <-> Vulkan push constants: both are inlined in the command stream,
    //    no CBV/descriptor set or 256-byte-aligned upload buffer is needed for a single matrix.
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0; // register(b0) in depth_test.hlsl
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 16; // 16 * 4 = 64 bytes = sizeof(float4x4)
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

    // =======================================================================
    // 2. Depth target + DSV
    //    The texture is created in DEPTH_WRITE state and stays in it: it is only ever used as a
    //    depth-stencil view. D3D12 requires explicit transitions only when the usage changes —
    //    reading depth in a pixel shader would need DEPTH_WRITE -> PIXEL_SHADER_RESOURCE, which
    //    this example never does, so no barrier is needed for the lifetime of the resource.
    //    The DSV heap is created once in Init (window is fixed-size; no per-frame/resize creation).
    // =======================================================================
    void CreateDepthBuffer() {
        ID3D12Device* device = m_context->Device();

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT; // depth data stays in GPU-local memory

        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = m_context->Width();
        depthDesc.Height = m_context->Height();
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = kDepthFormat;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; // required for use as a DSV

        D3D12_CLEAR_VALUE clearValue{};
        clearValue.Format = kDepthFormat;
        clearValue.DepthStencil = {1.0f, 0}; // 1.0 = farthest depth (matches Vulkan's default clear)

        HR(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue, IID_PPV_ARGS(&m_depthBuffer)));

        // DSV descriptor heap: CPU-only (not shader-visible), one descriptor for the depth target.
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
    }

    D3D12_CPU_DESCRIPTOR_HANDLE DsvHandle() const {
        return m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    }

    // =======================================================================
    // 3. Vertex buffer + index buffer (uploaded once in Init)
    //    D3D12 has no automatic index buffer; the IA stage reads indices through an IBV
    //    (BufferLocation + SizeInBytes + DXGI_FORMAT_R16_UINT for uint16 indices).
    // =======================================================================
    void CreateBuffers() {
        const UINT vbSize = static_cast<UINT>(sizeof(kCubeVertices));
        CreateUploadBuffer(vbSize, &m_vertexBuffer);
        void* mapped = nullptr;
        HR(m_vertexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeVertices, vbSize);
        m_vertexBuffer->Unmap(0, nullptr);

        m_vertexBufferView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
        m_vertexBufferView.SizeInBytes = vbSize;
        m_vertexBufferView.StrideInBytes = sizeof(common::VertexPC); // 24 bytes: float3 position + float3 color

        const UINT ibSize = static_cast<UINT>(sizeof(kCubeIndices));
        CreateUploadBuffer(ibSize, &m_indexBuffer);
        HR(m_indexBuffer->Map(0, nullptr, &mapped));
        std::memcpy(mapped, kCubeIndices, ibSize);
        m_indexBuffer->Unmap(0, nullptr);

        m_indexBufferView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
        m_indexBufferView.SizeInBytes = ibSize;
        m_indexBufferView.Format = DXGI_FORMAT_R16_UINT; // one index = 2 bytes
    }

    // =======================================================================
    // 4. PSO: vertex input from Vertex.h, back-face culling, LESS depth test + depth write
    // =======================================================================
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/depth_test.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // Vertex input layout comes from common/Vertex.h: POSITION (float3, offset 0) + COLOR (float3, offset 12)
        desc.InputLayout = common::VertexPCInputLayout();
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // Rasterization: back-face culling is the new state in this example.
        // D3D12's FrontCounterClockwise defaults to FALSE (clockwise = front); the cube indices are
        // CCW from the outside, so we set it TRUE. Empirically the Vulkan twin also needs
        // frontFace = COUNTER_CLOCKWISE (CLOCKWISE draws the cube inside-out there).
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

        // Blending: still off; every field must hold a valid enum value for the debug layer.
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

        // Depth/stencil: depth test ON, depth writes ON, LESS comparison (smaller depth = nearer).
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
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
        desc.DSVFormat = kDepthFormat; // must match the depth view + root signature (none)

        desc.pRootSignature = m_rootSignature.Get();
        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created (vertex shader: %zu bytes, pixel shader: %zu bytes)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    // =======================================================================
    // Per frame: update mvp -> set RT+DSV -> clear both -> bind resources -> DrawIndexed
    // =======================================================================
    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();
        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), m_pipelineState.Get()));

        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);
        D3D12_RESOURCE_BARRIER toRenderTarget{};
        toRenderTarget.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRenderTarget.Transition.pResource = backBuffer;
        toRenderTarget.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        m_cmdList->ResourceBarrier(1, &toRenderTarget);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv = DsvHandle();
        // OMSetRenderTargets takes the third argument as the depth-stencil view; the depth buffer
        // must be bound here or depth testing/writing silently does nothing.
        m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        m_cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);
        // Clear depth to 1.0 (far plane) so every fragment of the cube passes the first LESS test.
        m_cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        m_cmdList->RSSetViewports(1, &viewport);
        m_cmdList->RSSetScissorRects(1, &scissor);

        m_cmdList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_cmdList->SetPipelineState(m_pipelineState.Get());

        // MVP = P * V * W (column-vector convention, so the rightmost matrix applies first).
        // The cube spins around Y while tilting around X; both angles derive from time, so the
        // animation is frame-rate independent.
        const float angle = time * 0.8f;
        const common::float4x4 world = common::Multiply(common::RotateY(angle),
                                                        common::RotateX(angle * 0.6f));
        const common::float4x4 view = common::LookAt(
            {2.6f, 2.0f, 3.4f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
        const float aspect = static_cast<float>(m_context->Width()) /
                             static_cast<float>(m_context->Height());
        const common::float4x4 projection = common::Perspective(0.9f, aspect, 0.1f, 100.0f);
        const common::float4x4 mvp = common::Multiply(projection, common::Multiply(view, world));

        // Upload the 16 DWORDs into root parameter 0 (b0) every frame. D3D12 root constants
        // <-> Vulkan push constants: the data is embedded in the command stream, no CBV or UBO.
        m_cmdList->SetGraphicsRoot32BitConstants(0, 16, &mvp, 0);

        // Indexed draw: bind the vertex buffer, then the index buffer (IBV is command-list state
        // and must be set again after every Reset), then 36 indices = 12 triangles.
        m_cmdList->IASetVertexBuffers(0, 1, &m_vertexBufferView);
        m_cmdList->IASetIndexBuffer(&m_indexBufferView);
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawIndexedInstanced(kCubeIndexCount, 1, 0, 0, 0);

        toRenderTarget.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRenderTarget.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        m_cmdList->ResourceBarrier(1, &toRenderTarget);

        HR(m_cmdList->Close());
        m_context->EndFrame(slot, m_cmdList.Get());
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)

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