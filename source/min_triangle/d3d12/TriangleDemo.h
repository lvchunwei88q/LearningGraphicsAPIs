// ---------------------------------------------------------------------------
// 最小 D3D12 示例：根签名 + PSO + 画一个三角形。
//
// 「把东西都创建出来但还是画不出任何东西」的样板代码放在 common/ 里
// （Window、DemoRunner、D3D12Context）；留在这里的只有真正值得学的步骤：
//
//   1. 根签名         ID3D12RootSignature   <-> Vulkan 的 VkPipelineLayout
//   2. PSO            ID3D12PipelineState   <-> Vulkan 的 VkPipeline
//   3. 录制命令       ID3D12GraphicsCommandList（DrawInstanced）
//
// Vulkan 孪生版本是 source/min_triangle/vulkan/TriangleDemo.h；字段一一对应。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdint>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "CommonConfig.h"
#include "D3D12Context.h"
#include "Log.h"
#include "ShaderIO.h"

namespace demo {

using Microsoft::WRL::ComPtr;

// 资源状态转换屏障。D3D12 不会替你猜资源当前处于什么状态；用错了轻则报错，重则画面乱跳
// （Vulkan 由 RenderPass 替你处理这些，所以那一侧没有这段代码）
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

// common::RunDemo 期望的 demo 契约：Init(context) / DrawFrame(context, info) / Shutdown(context)。
// 窗口、Context 和帧循环都由 DemoRunner 持有，所以 demo 只保存一个指向 context 的指针。
class TriangleDemo {
public:
    void Init(d3d12::Context& context) {
        m_context = &context;
        CreateRootSignature();
        CreatePipelineState();
        CreateCommandList();
    }

    // 三角形是静态的（没有常量、没有逐帧数据），所以忽略 FrameInfo；
    // 保留参数是为了让每个 demo 的函数签名都和 RunDemo 一致。
    void DrawFrame(d3d12::Context&, const common::FrameInfo&) {
        RenderFrame();
    }

    // 由 DemoRunner 在 WaitForGpu() 之后调用，所以这里释放 demo 的 GPU 对象是安全的。
    // Context::Shutdown() 仍由 runner 在后面执行（逆序释放：demo -> context -> window）。
    void Shutdown(d3d12::Context&) {
        m_cmdList.Reset();
        m_pipelineState.Reset();
        m_rootSignature.Reset();
        m_vsBytecode.clear();
        m_psBytecode.clear();
    }

private:
    // =======================================================================
    // 1. 根签名：着色器能看到的「资源入口」
    //    这里什么都不传（三角形只用了 SV_VertexID 和写死的颜色），所以是空签名。
    //    对应 Vulkan 的 VkPipelineLayout（同样是空的）。
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 0;
        desc.pParameters = nullptr;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        // 允许带输入装配阶段的管线使用这个签名（本例没有顶点输入，但设上也无害）
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context->Device()->CreateRootSignature(0, signature->GetBufferPointer(),
                                                    signature->GetBufferSize(),
                                                    IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. PSO：把全部固定功能状态打包成一个对象
    //    D3D12 的 PSO 是不可变对象；所有状态在创建时就固定下来。
    //    Vulkan 的 VkPipeline 与之完全对应，字段几乎一一对应。
    // =======================================================================
    void CreatePipelineState() {
        // 2.1 加载着色器字节码（CMake 构建时由 dxc 从同一份 triangle.hlsl 编译出的 DXIL）
        m_vsBytecode = common::LoadBinaryFile(SHADER_DIR "/triangle.vs.cso");
        m_psBytecode = common::LoadBinaryFile(SHADER_DIR "/triangle.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        // 2.2 着色器：D3D12 直接吃 DXIL 字节码
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 2.3 输入布局：空的。顶点由 SV_VertexID 生成，不需要顶点缓冲
        desc.InputLayout = {nullptr, 0};
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // 2.4 光栅化
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // 两面都画；暂时不管绕序
        desc.RasterizerState.FrontCounterClockwise = FALSE;
        desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = FALSE;
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        // 2.5 混合：不混合，直接覆盖。注意每个字段都必须有合法的值：
        //     零初始化结构体里 BlendOp=0 不是合法的枚举值，调试层会拒绝创建 PSO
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

        // 2.6 深度模板：这次没有深度缓冲，整个关掉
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

        // 2.7 其余必须有「合法值」的字段
        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {1, 0};

        // 2.8 图元拓扑类型 + 渲染目标格式（必须和交换链 / RTV 一致）
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;

        // 2.9 挂上根签名，让设备去编译
        desc.pRootSignature = m_rootSignature.Get();
        HR(m_context->Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO created (vertex shader: %zu bytes, pixel shader: %zu bytes)",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    // 3. 命令列表：一个就够；每帧用该帧槽位的分配器重置它
    void CreateCommandList() {
        HR(m_context->Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context->AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        // 新建的命令列表是打开状态；先关掉，之后每帧再 Reset
        HR(m_cmdList->Close());
    }

    // =======================================================================
    // 逐帧：等槽位 -> 录制 -> 提交/呈现
    // =======================================================================
    void RenderFrame() {
        const UINT slot = m_context->BeginFrame(); // 等这个槽位上一次提交完成

        HR(m_cmdList->Reset(m_context->AllocatorOf(slot), m_pipelineState.Get()));
        ID3D12Resource* backBuffer = m_context->BackBuffer(slot);

        // 往后台缓冲画之前，先把它从 PRESENT 转到 RENDER_TARGET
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

        m_cmdList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_cmdList->SetPipelineState(m_pipelineState.Get()); // 绑定 PSO
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawInstanced(3, 1, 0, 0); // 3 个顶点，1 个实例

        // 转回 PRESENT，Present 要求这个状态
        Transition(m_cmdList.Get(), backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PRESENT);

        HR(m_cmdList->Close());
        m_context->EndFrame(slot, m_cmdList.Get()); // 执行 + Present + 记录 fence
    }

    d3d12::Context* m_context = nullptr; // 由 DemoRunner 持有（比 demo 活得更久）

    ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;
};

} // namespace demo