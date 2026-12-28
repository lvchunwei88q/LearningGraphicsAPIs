// ---------------------------------------------------------------------------
// [Resource Binding Test] D3D12 example
//
// This file handles only the "pipeline" half: PSO + per-frame recording.
// How resources are created and bound lives in ShaderBinding.h/.cpp; reading the two halves separately is clearer.
// Shared boilerplate (window, device/swap chain, main loop, timing, command line) lives in common/.
//
// Vulkan counterpart: source/resource_binding/vulkan/ResourceBindingDemo.h
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <d3d12.h>

#include <cstdint>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderBinding.h"
#include "ShaderIO.h"

namespace demo {

using Microsoft::WRL::ComPtr;

inline void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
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

// Demo contract expected by common::RunDemo: Init(context) / DrawFrame(context, info) / Shutdown(context).
class ResourceBindingDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        m_binding.Create(context); // Root signature + vertex buffer + constant buffer + CBV
        CreatePipelineState();
        CreateCommandList();
    }

    // info.time is the same glfwGetTime() value the pre-refactor main passed, so the animation is unchanged.
    void DrawFrame(d3d12::Context&, const common::FrameInfo& info) {
        RenderFrame(info.time);
    }

    // Called by DemoRunner after WaitForGpu(); the context itself is shut down afterwards by the runner.
    void Shutdown(d3d12::Context&) {
        m_binding.Shutdown();
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
    }

private:
    // PSO: fixed-function state + vertex input layout; the root signature comes from ShaderBinding
    void CreatePipelineState() {
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_binding.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/resource_binding.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // Input layout: semantic names match VSInput in HLSL; format/offset match the Vertex struct
        const D3D12_INPUT_ELEMENT_DESC inputElements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
             D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, sizeof(float) * 2,
             D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        desc.InputLayout = {inputElements, _countof(inputElements)};
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // Draw both sides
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

        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        desc.DepthStencilState.StencilEnable = FALSE;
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

        desc.pRootSignature = m_binding.RootSignature();
        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created");
    }

    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        HR(m_cmdList->Close());
    }

    void RenderFrame(float time) {
        const UINT slot = m_context->BeginFrame();

        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), m_pipelineState.Get()));
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);

        Transition(m_cmdList.Get(), backBuffer, D3D12_RESOURCE_STATE_PRESENT,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_context->RTV(slot);
        m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        m_cmdList->ClearRenderTargetView(rtv, common::kClearColor, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_context->Width()),
                                      static_cast<float>(m_context->Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_context->Width()),
                                 static_cast<LONG>(m_context->Height())};
        m_cmdList->RSSetViewports(1, &viewport);
        m_cmdList->RSSetScissorRects(1, &scissor);

        m_cmdList->SetGraphicsRootSignature(m_binding.RootSignature());
        m_cmdList->SetPipelineState(m_pipelineState.Get());

        // All resource binding lives in ShaderBinding::Bind
        m_binding.Bind(m_cmdList.Get(), time);

        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawInstanced(3, 1, 0, 0);

        Transition(m_cmdList.Get(), backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PRESENT);

        HR(m_cmdList->Close());
        m_context->EndFrame(slot, m_cmdList.Get());
    }

    d3d12::Context* m_context = nullptr; // owned by DemoRunner (lives longer than the demo)
    ShaderBinding m_binding;

    ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    ComPtr<ID3D12PipelineState> m_pipelineState;
    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo