// ---------------------------------------------------------------------------
// 极简 D3D12：设备创建 + 根签名 + PSO + 画一个三角形
//
// 阅读顺序 → Initialize() 里的 1~7 步，其中 2 是设备创建、3 是根签名、6 是 PSO。
// 每一步都对应 Vulkan 里的一段：对照看 vulkan_demo/main.cpp 会快很多。
//
//   D3D12                          Vulkan
//   -----------------------------  ---------------------------------
//   ID3D12Device                   VkDevice
//   ID3D12CommandQueue             VkQueue + VkCommandPool
//   DXGI swapchain                 VkSwapchainKHR
//   ID3D12RootSignature            VkPipelineLayout
//   ID3D12PipelineState (PSO)      VkPipeline
//   D3D12_RESOURCE_BARRIER         vkCmdPipelineBarrier
//   fence + event                  VkFence / VkSemaphore
// ---------------------------------------------------------------------------

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "AppCommon.h"
#include "Check.h"
#include "Log.h"
#include "ShaderIO.h"
#include "Window.h"

using Microsoft::WRL::ComPtr;
using namespace common;

namespace {

constexpr UINT kFramesInFlight = 2; // 双缓冲：CPU 最多领先 GPU 两帧
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr float kClearColor[4] = {0.06f, 0.05f, 0.10f, 1.0f}; // 深紫黑背景

// 资源状态转换屏障。D3D12 不会替你猜资源当前在什么状态，用错了要么报错要么画面乱跳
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
        Initialize();

        int rendered = 0;
        LOG_INFO("开始渲染：ESC / 关窗退出%s", options.frames > 0 ? "（限帧模式）" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            RenderFrame();
            ++rendered;
        }

        WaitForGpu();       // 销毁前等 GPU 空转，否则会撕资源的引用
        DrainDebugMessages();
        LOG_INFO("共渲染 %d 帧", rendered);
    }

private:
    // =======================================================================
    // 1. 窗口 + DXGI 工厂
    // =======================================================================
    void CreateWindowAndFactory() {
        m_window.Create(1280, 720, "D3D12 最小三角形");

        UINT dxgiFlags = 0;
#ifdef _DEBUG
        // 调试层能抓到几乎所有的用法错误，务必在 Debug 下用
        ComPtr<ID3D12Debug> debugLayer;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)))) {
            debugLayer->EnableDebugLayer();
            dxgiFlags |= DXGI_CREATE_FACTORY_DEBUG;
            LOG_INFO("已启用 D3D12 调试层");
        }
#endif
        HR(CreateDXGIFactory2(dxgiFlags, IID_PPV_ARGS(&m_factory)));
    }

    // =======================================================================
    // 2. 设备创建：先挑一块支持 D3D12 的显卡，再造 ID3D12Device
    //    对应 Vulkan 的 vkEnumeratePhysicalDevices + vkCreateDevice
    // =======================================================================
    void CreateDevice() {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT hr = m_factory->EnumAdapters1(i, &candidate);
            if (hr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            HR(hr);

            DXGI_ADAPTER_DESC1 desc{};
            candidate->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                continue; // 跳过 WARP 软件光栅化器
            }

            // 第四个参数传 nullptr 表示"只探测这块卡支不支持"，不真的创建
            if (SUCCEEDED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0,
                                            __uuidof(ID3D12Device), nullptr))) {
                adapter = candidate;
                m_adapterName = desc.Description;
                LOG_INFO("选择显卡：%ls（专用显存 %.0f MB）", desc.Description,
                         desc.DedicatedVideoMemory / (1024.0 * 1024.0));
                break;
            }
        }
        if (!adapter) {
            throw std::runtime_error("没有找到支持 D3D12 的显卡");
        }

        HR(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)));

#ifdef _DEBUG
        // 取出调试消息队列，退出时统一打印，免得错误被吞在 VS 输出窗口里
        if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(&m_infoQueue)))) {
            m_infoQueue->SetMuteDebugOutput(FALSE);
        }
#endif

        // 命令队列 = 往 GPU 塞活的通道。这里用最通用的 DIRECT（图形/计算/拷贝都能发）
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        HR(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)));
    }

    // =======================================================================
    // 交换链 + RTV：拿到两张可写的后缓冲
    // =======================================================================
    void CreateSwapChain() {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = static_cast<UINT>(m_window.Width());
        desc.Height = static_cast<UINT>(m_window.Height());
        desc.Format = kBackBufferFormat;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = kFramesInFlight;
        // FLIP_DISCARD：现代 D3D12 的标准做法，允许直接丢弃已呈现内容
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;

        ComPtr<IDXGISwapChain1> swapChain1;
        HR(m_factory->CreateSwapChainForHwnd(m_queue.Get(), m_window.Handle(), &desc,
                                             nullptr, nullptr, &swapChain1));
        // 别让 Alt+Enter 自己切全屏，逻辑会乱
        HR(m_factory->MakeWindowAssociation(m_window.Handle(), DXGI_MWA_NO_ALT_ENTER));
        HR(swapChain1.As(&m_swapChain));

        // RTV 描述符堆：几张后缓冲就要几个描述符
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = kFramesInFlight;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        HR(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_rtvHeap)));
        m_rtvDescriptorSize =
            m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_CPU_DESCRIPTOR_HANDLE handle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < kFramesInFlight; ++i) {
            HR(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])));
            m_device->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, handle);
            handle.ptr += m_rtvDescriptorSize;
        }
    }

    // =======================================================================
    // 3. 根签名：着色器能看到的"资源入口"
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
        HR(m_device->CreateRootSignature(0, signature->GetBufferPointer(),
                                        signature->GetBufferSize(),
                                        IID_PPV_ARGS(&m_rootSignature)));
    }

    // =======================================================================
    // 4~6. 命令对象 + PSO
    // =======================================================================
    void CreatePipelineObjects() {
        // ---- 4. 每帧一个命令分配器 + 一个共用命令列表 ----
        for (UINT i = 0; i < kFramesInFlight; ++i) {
            HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&m_allocators[i])));
        }
        HR(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       m_allocators[0].Get(), nullptr,
                                       IID_PPV_ARGS(&m_cmdList)));
        // 命令列表创建出来是打开状态，先关掉，后面每帧再 Reset
        HR(m_cmdList->Close());

        // ---- 5. 读着色器字节码 ----
        m_vsBytecode = LoadBinaryFile(SHADER_DIR "/triangle.vs.cso");
        m_psBytecode = LoadBinaryFile(SHADER_DIR "/triangle.ps.cso");

        // ---- 6. PSO：把所有固定功能状态一次性打包 ----
        //     D3D12 的 PSO 是一个不可变对象，创建时就把状态全定死；
        //     Vulkan 的 VkPipeline 完全对应，两边的字段几乎一一对应。
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};

        // 6.1 着色器：D3D12 直接吃 DXIL 字节码
        desc.VS = {m_vsBytecode.data(), m_vsBytecode.size()};
        desc.PS = {m_psBytecode.data(), m_psBytecode.size()};

        // 6.2 输入布局：留空。顶点由 SV_VertexID 生成，不需要顶点缓冲
        desc.InputLayout = {nullptr, 0};
        desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

        // 6.3 光栅化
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

        // 6.4 混合：不混合，直接覆盖。注意每个字段都得给合法值，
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

        // 6.5 深度模板：这次没有深度缓冲，整体关掉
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

        // 6.6 其余必须是"有效值"的字段
        desc.NodeMask = 0;
        desc.SampleMask = UINT_MAX;
        desc.SampleDesc = {1, 0};

        // 6.7 图元类型 + 渲染目标格式（必须和交换链/RTV 一致）
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kBackBufferFormat;
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;

        // 6.8 绑上根签名，交给设备编译
        desc.pRootSignature = m_rootSignature.Get();
        HR(m_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&m_pipelineState)));
        LOG_INFO("PSO 创建完成（顶点着色器 %zu 字节，像素着色器 %zu 字节）",
                 m_vsBytecode.size(), m_psBytecode.size());
    }

    // =======================================================================
    // 7. 同步对象：fence + Win32 事件
    // =======================================================================
    void CreateSyncObjects() {
        HR(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
        m_fenceEvent = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
        if (!m_fenceEvent) {
            throw std::runtime_error("CreateEventEx 失败");
        }
    }

    void Initialize() {
        CreateWindowAndFactory();
        CreateDevice();
        CreateSwapChain();
        CreateRootSignature();
        CreatePipelineObjects();
        CreateSyncObjects();
        LOG_INFO("D3D12 初始化完成");
    }

    // =======================================================================
    // 每帧：等 → 记录命令 → 提交 → 呈现
    // =======================================================================
    void RenderFrame() {
        const UINT frameIndex = m_swapChain->GetCurrentBackBufferIndex();

        // 等这一槽位两帧前的那次提交执行完，才能安全复用分配器
        WaitForFence(m_fenceValues[frameIndex]);
        HR(m_allocators[frameIndex]->Reset());
        HR(m_cmdList->Reset(m_allocators[frameIndex].Get(), m_pipelineState.Get()));

        // 后缓冲从 PRESENT 切到 RENDER_TARGET 才能往里画
        Transition(m_cmdList.Get(), m_backBuffers[frameIndex].Get(),
                   D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);

        D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(frameIndex) * m_rtvDescriptorSize;
        m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        m_cmdList->ClearRenderTargetView(rtv, kClearColor, 0, nullptr);

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_window.Width()),
                                      static_cast<float>(m_window.Height()), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, m_window.Width(), m_window.Height()};
        m_cmdList->RSSetViewports(1, &viewport);
        m_cmdList->RSSetScissorRects(1, &scissor);

        m_cmdList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_cmdList->SetPipelineState(m_pipelineState.Get()); // 绑定 PSO
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawInstanced(3, 1, 0, 0); // 3 个顶点，1 个实例

        // 切回 PRESENT，Present 才允许
        Transition(m_cmdList.Get(), m_backBuffers[frameIndex].Get(),
                   D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);

        HR(m_cmdList->Close());
        ID3D12CommandList* lists[] = {m_cmdList.Get()};
        m_queue->ExecuteCommandLists(1, lists);

        HR(m_swapChain->Present(1, 0)); // 1 = 开垂直同步，不撕裂

        // 记下"这次提交对应哪个 fence 值"，下次复用该槽位前要等到它
        m_fenceValues[frameIndex] = ++m_fenceValue;
        HR(m_queue->Signal(m_fence.Get(), m_fenceValues[frameIndex]));
    }

    void WaitForFence(UINT64 value) {
        if (value == 0) {
            return; // 这一槽位还没提交过任何东西
        }
        if (m_fence->GetCompletedValue() < value) {
            HR(m_fence->SetEventOnCompletion(value, m_fenceEvent));
            WaitForSingleObject(m_fenceEvent, INFINITE);
        }
    }

    void WaitForGpu() {
        const UINT64 value = ++m_fenceValue;
        HR(m_queue->Signal(m_fence.Get(), value));
        HR(m_fence->SetEventOnCompletion(value, m_fenceEvent));
        WaitForSingleObject(m_fenceEvent, INFINITE);
        m_fenceValues[0] = m_fenceValues[1] = value;
    }

#ifdef _DEBUG
    void DrainDebugMessages() {
        if (!m_infoQueue) {
            return;
        }
        const UINT64 count = m_infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T length = 0;
            if (FAILED(m_infoQueue->GetMessage(i, nullptr, &length)) || length == 0) {
                continue;
            }
            std::vector<char> buffer(length);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (SUCCEEDED(m_infoQueue->GetMessage(i, message, &length))) {
                LOG_WARN("[D3D12 调试层] %s", message->pDescription);
            }
        }
        m_infoQueue->ClearStoredMessages();
    }
#else
    void DrainDebugMessages() {}
#endif

private:
    Window m_window;

    ComPtr<IDXGIFactory4> m_factory;
    std::wstring m_adapterName;

    ComPtr<ID3D12Device> m_device;
    ComPtr<ID3D12InfoQueue> m_infoQueue;
    ComPtr<ID3D12CommandQueue> m_queue;

    ComPtr<IDXGISwapChain3> m_swapChain;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    UINT m_rtvDescriptorSize = 0;
    ComPtr<ID3D12Resource> m_backBuffers[kFramesInFlight];

    ComPtr<ID3D12CommandAllocator> m_allocators[kFramesInFlight];
    ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;

    std::vector<std::uint8_t> m_vsBytecode;
    std::vector<std::uint8_t> m_psBytecode;

    ComPtr<ID3D12Fence> m_fence;
    UINT64 m_fenceValues[kFramesInFlight] = {0, 0};
    UINT64 m_fenceValue = 0;
    HANDLE m_fenceEvent = nullptr;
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
