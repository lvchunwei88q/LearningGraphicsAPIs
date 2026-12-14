// ---------------------------------------------------------------------------
// 极简 D3D12：根签名 + PSO + 画一个三角形
//
// 设备 / 交换链 / RTV / 同步对象这些"建完还画不了东西"的样板代码已经搬到
// common/d3d12/D3D12Context.h，所以这里只剩下真正要对着学的两步：
//
//   1. 根签名     ID3D12RootSignature   ←→ Vulkan 的 VkPipelineLayout
//   2. PSO        ID3D12PipelineState   ←→ Vulkan 的 VkPipeline
//   3. 录制命令   ID3D12GraphicsCommandList（DrawInstanced）
//
// 建议和 vulkan_demo/main.cpp 并排看，两边字段几乎一一对应。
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

// 资源状态转换屏障。D3D12 不会替你猜资源当前在什么状态，用错了要么报错要么画面乱跳
// （Vulkan 的 RenderPass 会替你做这件事，所以那边看不到这段代码）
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

        // 窗口 + 设备 + 交换链 + 同步，一行搞定（细节见 D3D12Context.cpp）
        m_window.Create(kWindowWidth, kWindowHeight, "D3D12 最小三角形");
        m_context.Init(m_window.Handle(), static_cast<UINT>(m_window.Width()),
                       static_cast<UINT>(m_window.Height()));

        CreateRootSignature();
        CreatePipelineState();
        CreateCommandList();

        int rendered = 0;
        LOG_INFO("开始渲染：ESC / 关窗退出%s", options.frames > 0 ? "（限帧模式）" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            RenderFrame();
            ++rendered;
        }

        m_context.WaitForGpu(); // 销毁前等 GPU 空转，否则会撕资源的引用
        m_context.DrainDebugMessages();
        LOG_INFO("共渲染 %d 帧", rendered);
        m_context.Shutdown();
    }

private:
    // =======================================================================
    // 1. 根签名：着色器能看到的"资源入口"
    //    这里什么都不传（三角形只用 SV_VertexID 和常量颜色），所以是个空签名。
    //    对应 Vulkan 的 VkPipelineLayout（也是空的）。
    // =======================================================================
    void CreateRootSignature() {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 0;
        desc.pParameters = nullptr;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        // 允许带输入装配阶段的管线使用这个签名（本例其实没有顶点输入，写上无害）
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> signature;
        ComPtr<ID3DBlob> error;
        HR(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error));
        HR(m_context.Device()->CreateRootSignature(0, signature->GetBufferPointer(),
                                                   signature->GetBufferSize(),
                                                   IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 2. PSO：把所有固定功能状态一次性打包
    //    D3D12 的 PSO 是一个不可变对象，创建时就把状态全定死；
    //    Vulkan 的 VkPipeline 完全对应，两边的字段几乎一一对应。
    // =======================================================================
    void CreatePipelineState() {
        // 2.1 读着色器字节码（CMake 用 dxc 从同一份 triangle.hlsl 编出来的 DXIL）
        m_vsBytecode = LoadBinaryFile(SHADER_DIR "/triangle.vs.cso");
        m_psBytecode = LoadBinaryFile(SHADER_DIR "/triangle.ps.cso");

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        // 2.2 着色器：D3D12 直接吃 DXIL 字节码
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 2.3 输入布局：留空。顶点由 SV_VertexID 生成，不需要顶点缓冲
        desc.InputLayout = {nullptr, 0};
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // 2.4 光栅化
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // 三角形两面都画，先不纠结绕序
        desc.RasterizerState.FrontCounterClockwise = FALSE;
        desc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        desc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        desc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.RasterizerState.MultisampleEnable = FALSE;
        desc.RasterizerState.AntialiasedLineEnable = FALSE;
        desc.RasterizerState.ForcedSampleCount = 0;
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        // 2.5 混合：不混合，直接覆盖。注意每个字段都得给合法值，
        //     全零结构体里的 BlendOp=0 不是合法枚举，调试层会直接拒绝创建 PSO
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

        // 2.6 深度模板：这次没有深度缓冲，整体关掉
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

        // 2.7 其余必须是"有效值"的字段
        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {1, 0};

        // 2.8 图元类型 + 渲染目标格式（必须和交换链/RTV 一致）
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = d3d12::Context::kBackBufferFormat;
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;

        // 2.9 绑上根签名，交给设备编译
        desc.pRootSignature = m_rootSignature.Get();
        HR(m_context.Device()->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO 创建完成（顶点着色器 %zu 字节，像素着色器 %zu 字节）",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    // 3. 命令列表：复用一个就够，每帧 Reset 到对应帧槽的分配器上
    void CreateCommandList() {
        HR(m_context.Device()->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_context.AllocatorOf(0), nullptr,
            IID_PPV_ARGS(&m_cmdList)));
        // 命令列表创建出来是打开状态，先关掉，后面每帧再 Reset
        HR(m_cmdList->Close());
    }

    // =======================================================================
    // 每帧：等槽位 → 录制 → 提交/呈现
    // =======================================================================
    void RenderFrame() {
        const UINT slot = m_context.BeginFrame(); // 等到这一槽上次的提交跑完

        HR(m_cmdList->Reset(m_context.AllocatorOf(slot), m_pipelineState.Get()));
        ID3D12Resource* backBuffer = m_context.BackBuffer(slot);

        // 后缓冲从 PRESENT 切到 RENDER_TARGET 才能往里画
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
        m_cmdList->SetPipelineState(m_pipelineState.Get()); // 绑定 PSO
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawInstanced(3, 1, 0, 0); // 3 个顶点，1 个实例

        // 切回 PRESENT，Present 才允许
        Transition(m_cmdList.Get(), backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PRESENT);

        HR(m_cmdList->Close());
        m_context.EndFrame(slot, m_cmdList.Get()); // 执行 + Present + 记 fence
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
        LOG_ERROR("异常退出：%s", e.what());
        return 1;
    }
}
