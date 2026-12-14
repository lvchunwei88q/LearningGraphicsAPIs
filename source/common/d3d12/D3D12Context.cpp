#include "D3D12Context.h"

#include <stdexcept>
#include <vector>

#include "Check.h"
#include "Log.h"

namespace d3d12 {

Context::~Context() {
    Shutdown();
}

// ===========================================================================
// 1. DXGI 工厂（D3D12 里设备由它枚举出来）
// ===========================================================================
void Context::CreateFactory() {
    UINT dxgiFlags = 0;
#ifdef _DEBUG
    // 调试层能抓到几乎所有的用法错误，Debug 下务必开着
    ComPtr<ID3D12Debug> debugLayer;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)))) {
        debugLayer->EnableDebugLayer();
        dxgiFlags |= DXGI_CREATE_FACTORY_DEBUG;
        LOG_INFO("已启用 D3D12 调试层");
    }
#endif
    HR(CreateDXGIFactory2(dxgiFlags, IID_PPV_ARGS(&m_factory)));
}

// ===========================================================================
// 2. 设备：先挑一块支持 D3D12 的显卡，再造 ID3D12Device
//    对应 Vulkan 的 vkEnumeratePhysicalDevices + vkCreateDevice
// ===========================================================================
void Context::CreateDevice() {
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
    // 取出调试消息队列，退出时统一打印，免得错误被吞在调试器输出窗口里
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

// ===========================================================================
// 3. 交换链 + RTV：拿到几张可写的后缓冲
// ===========================================================================
void Context::CreateSwapChain(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = m_width;
    desc.Height = m_height;
    desc.Format = kBackBufferFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = common::kFramesInFlight;
    // FLIP_DISCARD：现代 D3D12 的标准做法，允许直接丢弃已呈现内容
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;

    ComPtr<IDXGISwapChain1> swapChain1;
    HR(m_factory->CreateSwapChainForHwnd(m_queue.Get(), hwnd, &desc,
                                         nullptr, nullptr, &swapChain1));
    // 别让 Alt+Enter 自己切全屏，逻辑会乱
    HR(m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));
    HR(swapChain1.As(&m_swapChain));

    // RTV 描述符堆：几张后缓冲就要几个描述符
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = common::kFramesInFlight;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    HR(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_rtvHeap)));
    m_rtvDescriptorSize =
        m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    for (UINT i = 0; i < common::kFramesInFlight; ++i) {
        HR(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])));
        m_device->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, RTV(i));
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE Context::RTV(UINT imageIndex) const {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(imageIndex) * m_rtvDescriptorSize;
    return handle;
}

// ===========================================================================
// 4. 同步对象：fence + Win32 事件
// ===========================================================================
void Context::CreateSyncObjects() {
    HR(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
    m_fenceEvent = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!m_fenceEvent) {
        throw std::runtime_error("CreateEventEx 失败");
    }
}

void Context::Init(HWND hwnd, UINT width, UINT height) {
    m_width = width;
    m_height = height;
    CreateFactory();
    CreateDevice();
    CreateSwapChain(hwnd);
    CreateSyncObjects();

    // 每帧一个命令分配器，和交换链后缓冲一一对应
    for (FrameSlot& slot : m_slots) {
        HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&slot.allocator)));
    }
    LOG_INFO("D3D12 设备与交换链就绪（%ux%u，%u 帧在飞）", m_width, m_height,
             common::kFramesInFlight);
}

void Context::Shutdown() {
    if (!m_device && !m_factory) {
        return; // 已经释放过（demo 手动调一次 + 析构再调一次是安全的）
    }
    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    // 顺序反了就没人释放，泄漏的句柄不报错所以最容易漏看
    m_fence.Reset();
    for (FrameSlot& slot : m_slots) {
        slot.allocator.Reset();
    }
    for (auto& buffer : m_backBuffers) {
        buffer.Reset();
    }
    m_rtvHeap.Reset();
    m_swapChain.Reset();
    m_queue.Reset();
    m_infoQueue.Reset();
    m_device.Reset();
    m_factory.Reset();
}

// ===========================================================================
// 每帧：等槽位 → (demo 录命令) → 提交/呈现/记 fence
// ===========================================================================
UINT Context::BeginFrame() {
    const UINT index = m_swapChain->GetCurrentBackBufferIndex();

    // 等这一槽两帧前的那次提交执行完，才能安全复用分配器和后缓冲
    WaitForFence(m_slots[index].fenceValue);
    HR(m_slots[index].allocator->Reset());
    return index;
}

void Context::EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList) {
    ID3D12CommandList* lists[] = {cmdList};
    m_queue->ExecuteCommandLists(1, lists);

    HR(m_swapChain->Present(1, 0)); // 1 = 开垂直同步，不撕裂

    // 记下"这次提交对应哪个 fence 值"，下次复用该槽位前要等到它
    m_slots[slot].fenceValue = ++m_fenceValue;
    HR(m_queue->Signal(m_fence.Get(), m_slots[slot].fenceValue));
}

void Context::WaitForFence(std::uint64_t value) {
    if (value == 0) {
        return; // 这一槽还没提交过任何东西
    }
    if (m_fence->GetCompletedValue() < value) {
        HR(m_fence->SetEventOnCompletion(value, m_fenceEvent));
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
}

void Context::WaitForGpu() {
    if (!m_queue || !m_fence) {
        return;
    }
    const std::uint64_t value = ++m_fenceValue;
    HR(m_queue->Signal(m_fence.Get(), value));
    HR(m_fence->SetEventOnCompletion(value, m_fenceEvent));
    WaitForSingleObject(m_fenceEvent, INFINITE);
    for (FrameSlot& slot : m_slots) {
        slot.fenceValue = value;
    }
}

#ifdef _DEBUG
void Context::DrainDebugMessages() {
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
void Context::DrainDebugMessages() {}
#endif

} // namespace d3d12
