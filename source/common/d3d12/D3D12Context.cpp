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
// 1. DXGI factory (in D3D12, devices are enumerated through it)
// ===========================================================================
void Context::CreateFactory() {
    UINT dxgiFlags = 0;
#ifdef _DEBUG
    // The debug layer catches almost every usage error; always keep it on in Debug builds
    ComPtr<ID3D12Debug> debugLayer;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)))) {
        debugLayer->EnableDebugLayer();
        dxgiFlags |= DXGI_CREATE_FACTORY_DEBUG;
        LOG_INFO("D3D12 debug layer enabled");
    }
#endif
    HR(CreateDXGIFactory2(dxgiFlags, IID_PPV_ARGS(&m_factory)));
}

// ===========================================================================
// 2. Device: pick a GPU that supports D3D12, then create ID3D12Device
//    Corresponds to Vulkan's vkEnumeratePhysicalDevices + vkCreateDevice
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
            continue; // Skip the WARP software rasterizer
        }

        // Passing nullptr as the fourth parameter means "only probe whether this GPU is supported" without actually creating a device
        if (SUCCEEDED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0,
                                        __uuidof(ID3D12Device), nullptr))) {
            adapter = candidate;
            m_adapterName = desc.Description;
            LOG_INFO("Selected GPU: %ls (dedicated VRAM %.0f MB)", desc.Description,
                     desc.DedicatedVideoMemory / (1024.0 * 1024.0));
            break;
        }
    }
    if (!adapter) {
        throw std::runtime_error("No GPU supporting D3D12 was found");
    }

    HR(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)));

#ifdef _DEBUG
    // Grab the debug message queue and print everything on exit, so errors are not swallowed by the debugger output window
    if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(&m_infoQueue)))) {
        m_infoQueue->SetMuteDebugOutput(FALSE);
    }
#endif

    // Command queue = the channel for submitting work to the GPU. Use the most general DIRECT type (accepts graphics/compute/copy)
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    HR(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)));
}

// ===========================================================================
// 3. Swap chain + RTV: obtain several writable back buffers
// ===========================================================================
void Context::CreateSwapChain(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = m_width;
    desc.Height = m_height;
    desc.Format = kBackBufferFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = common::kFramesInFlight;
    // FLIP_DISCARD: the standard modern D3D12 approach; presented contents may be discarded directly
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;

    ComPtr<IDXGISwapChain1> swapChain1;
    HR(m_factory->CreateSwapChainForHwnd(m_queue.Get(), hwnd, &desc,
                                         nullptr, nullptr, &swapChain1));
    // Prevent Alt+Enter from toggling fullscreen on its own, which would break the logic
    HR(m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));
    HR(swapChain1.As(&m_swapChain));

    // RTV descriptor heap: one descriptor per back buffer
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
// 4. Synchronization objects: fence + Win32 event
// ===========================================================================
void Context::CreateSyncObjects() {
    HR(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)));
    m_fenceEvent = CreateEventEx(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!m_fenceEvent) {
        throw std::runtime_error("CreateEventEx failed");
    }
}

void Context::Init(HWND hwnd, UINT width, UINT height) {
    m_width = width;
    m_height = height;
    CreateFactory();
    CreateDevice();
    CreateSwapChain(hwnd);
    CreateSyncObjects();

    // One command allocator per frame, matching the swap chain back buffers one-to-one
    for (FrameSlot& slot : m_slots) {
        HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&slot.allocator)));
    }
    LOG_INFO("D3D12 device and swap chain ready (%ux%u, %u frames in flight)", m_width, m_height,
             common::kFramesInFlight);
}

void Context::Shutdown() {
    if (!m_device && !m_factory) {
        return; // Already released (safe to call once manually in the demo and again from the destructor)
    }
    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    // If the order is reversed nothing gets released; leaked handles raise no error, so they are easy to miss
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
// Per frame: wait for the slot -> (demo records commands) -> submit/present/signal fence
// ===========================================================================
UINT Context::BeginFrame() {
    const UINT index = m_swapChain->GetCurrentBackBufferIndex();

    // Wait until the submission from two frames ago for this slot has finished before reusing its allocator and back buffer
    WaitForFence(m_slots[index].fenceValue);
    HR(m_slots[index].allocator->Reset());
    return index;
}

void Context::EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList) {
    ID3D12CommandList* lists[] = {cmdList};
    m_queue->ExecuteCommandLists(1, lists);

    HR(m_swapChain->Present(1, 0)); // 1 = enable vsync to avoid tearing

    // Record which fence value this submission corresponds to; the slot must wait for it before being reused
    m_slots[slot].fenceValue = ++m_fenceValue;
    HR(m_queue->Signal(m_fence.Get(), m_slots[slot].fenceValue));
}

void Context::WaitForFence(std::uint64_t value) {
    if (value == 0) {
        return; // Nothing has been submitted for this slot yet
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
            LOG_WARN("[D3D12 debug layer] %s", message->pDescription);
        }
    }
    m_infoQueue->ClearStoredMessages();
}
#else
void Context::DrainDebugMessages() {}
#endif

} // namespace d3d12
