// ---------------------------------------------------------------------------
// Minimal D3D12: root signature + PSO + draw a triangle
//
// Boilerplate that "creates everything but still draws nothing" (device / swap chain / RTV / sync objects) has been moved to
// common/d3d12/D3D12Context.h, so only the steps really worth studying are left here:
//
//   1. Root signature   ID3D12RootSignature   <-> Vulkan's VkPipelineLayout
//   2. PSO              ID3D12PipelineState   <-> Vulkan's VkPipeline
//   3. Record commands  ID3D12GraphicsCommandList (DrawInstanced)
//
// Read alongside the Vulkan demo's main.cpp; the fields on both sides correspond almost one-to-one.
// ---------------------------------------------------------------------------

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Window.h"

using Microsoft::WRL::ComPtr;
using namespace common;

namespace {

// Resource state transition barrier. D3D12 will not guess a resource's current state for you; using it wrongly either raises errors or makes the image jump around
// (Vulkan's RenderPass does this for you, which is why that side has no such code)
void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

class D3D12TriangleDemo {
public:
    void Run(int argc, char** argv) {
        const AppOptions options = ParseCommandLine(argc, argv);

        // Window + device + swap chain + sync in a single call (see D3D12Context.cpp for details)
        m_window.Create(kWindowWidth, kWindowHeight, "D3D12 Minimal Triangle");
        m_context.Init(m_window.Handle(), static_cast<UINT>(m_window.Width()),
                       static_cast<UINT>(m_window.Height()));

        CreateRootSignature();
        CreatePipelineState();
        CreateCommandList();

        int rendered = 0;
        LOG_INFO("Rendering started: ESC / close the window to exit%s", options.frames > 0 ? " (frame-limited mode)" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            RenderFrame();
            ++rendered;
        }

        m_context.WaitForGpu(); // Wait for the GPU to go idle before destroying resources, otherwise resource references get torn
        m_context.DrainDebugMessages();
        LOG_INFO("Rendered %d frames in total", rendered);
        m_context.Shutdown();
    }

private:
    // =======================================================================
    // 1. Root signature: the "resource entry points" visible to the shaders
    //    Nothing is passed here (the triangle only uses SV_VertexID and constant colors), so it is an empty signature.
    //    Corresponds to Vulkan's VkPipelineLayout (also empty).
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 0;
        desc.pParameters = nullptr;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        // Allow pipelines with an input assembler stage to use this signature (this example has no vertex input, but setting it is harmless)
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context.Device()->CreateRootSignature(0, signature->GetBufferPointer(),
                                                   signature->GetBufferSize(),
                                                   IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. PSO: package all fixed-function state in one go
    //    A D3D12 PSO is an immutable object; all state is fixed at creation time.
    //    Vulkan's VkPipeline corresponds exactly, and the fields match almost one-to-one.
    // =======================================================================
    void CreatePipelineState() {
        // 2.1 Load shader bytecode (DXIL compiled by dxc from the same triangle.hlsl during the CMake build)
        m_vsBytecode = LoadBinaryFile(SHADER_DIR "/triangle.vs.cso");
        m_psBytecode = LoadBinaryFile(SHADER_DIR "/triangle.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        // 2.2 Shaders: D3D12 consumes DXIL bytecode directly
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 2.3 Input layout: empty. Vertices are generated from SV_VertexID, so no vertex buffer is needed
        desc.InputLayout = {nullptr, 0};
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // 2.4 Rasterization
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // Draw both sides of the triangle; ignore winding order for now
        desc.RasterizerState.FrontCounterClockwise = FALSE;
        desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = FALSE;
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        // 2.5 Blending: no blending, just overwrite. Note that every field needs a valid value:
        //     BlendOp=0 in a zero-initialized struct is not a valid enum, and the debug layer will refuse to create the PSO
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

        // 2.6 Depth stencil: no depth buffer this time, so disable it entirely
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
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

        // 2.7 Remaining fields that must have "valid values"
        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {1, 0};

        // 2.8 Primitive topology type + render target format (must match the swap chain / RTV)
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;

        // 2.9 Attach the root signature and let the device compile it
        desc.pRootSignature = m_rootSignature.Get();
        HR(m_context.Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created (vertex shader: %zu bytes, pixel shader: %zu bytes)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    // 3. Command list: one is enough; reset it each frame with that frame slot's allocator
    void CreateCommandList() {
        HR(m_context.Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context.AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        // A newly created command list is open; close it first and Reset it on each frame afterwards
        HR(m_cmdList->Close());
    }

    // =======================================================================
    // Per frame: wait for the slot -> record -> submit/present
    // =======================================================================
    void RenderFrame() {
        const UINT slot = m_context.BeginFrame(); // Wait for this slot's previous submission to finish

        HR(m_cmdList->Reset(m_context.AllocatorOf(slot), m_pipelineState.Get()));
        ID3D12Resource* backBuffer = m_context.BackBuffer(slot);

        // Transition the back buffer from PRESENT to RENDER_TARGET before drawing into it
        Transition(m_cmdList.Get(), backBuffer, D3D12_RESOURCE_STATE_PRESENT,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context.RTV(slot);
        m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        m_cmdList->ClearRenderTargetView(rtv, kClearColor, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context.Width()),
                                     static_cast<float>(m_context.Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context.Width()),
                                 static_cast<LONG>(m_context.Height())};
        m_cmdList->RSSetViewports(1, &viewport);
        m_cmdList->RSSetScissorRects(1, &scissor);

        m_cmdList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_cmdList->SetPipelineState(m_pipelineState.Get()); // Bind the PSO
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawInstanced(3, 1, 0, 0); // 3 vertices, 1 instance

        // Transition back to PRESENT, which Present requires
        Transition(m_cmdList.Get(), backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PRESENT);

        HR(m_cmdList->Close());
        m_context.EndFrame(slot, m_cmdList.Get()); // Execute + Present + record fence
    }

    Window m_window;
    d3d12::Context m_context;

    ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace

int main(int argc, char** argv) {
    try {
        D3D12TriangleDemo demo;
        demo.Run(argc, argv);
        return 0;
    } catch (const std::exception& e) {
        LOG_ERROR("Exiting with exception: %s", e.what());
        return 1;
    }
}
