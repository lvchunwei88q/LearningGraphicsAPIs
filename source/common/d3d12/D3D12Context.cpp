#include "D3D12Context.h"

#include <cstring>
#include <stdexcept>
#include <vector>

#include "Check.h"
#include "Log.h"
#include "Window.h"

namespace d3d12 {

Context::~Context() {
    Shutdown();
}

// ===========================================================================
// 1. DXGI 工厂（D3D12 里设备是通过它枚举的）
// ===========================================================================
void Context::CreateFactory() {
    UINT dxgiFlags = 0;
#ifdef _DEBUG
    // 调试层能抓住几乎所有的用法错误；Debug 构建里始终开着它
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
// 2. 设备：挑一块支持 D3D12 的 GPU，然后创建 ID3D12Device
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

        // 第四个参数传 nullptr 表示「只探测这块 GPU 是否受支持」，并不真的创建设备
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
    // 拿到调试消息队列并在退出时全部打印，免得错误被调试器输出窗口淹没
    if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(&m_infoQueue)))) {
        m_infoQueue->SetMuteDebugOutput(FALSE);
    }
#endif

    // 命令队列 = 向 GPU 提交工作的通道。用最通用的 DIRECT 类型（图形/计算/拷贝都接受）
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    HR(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)));
}

// ===========================================================================
// 3. 交换链 + RTV：拿到几个可写的后台缓冲
// ===========================================================================
void Context::CreateSwapChain(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = m_width;
    desc.Height = m_height;
    desc.Format = kBackBufferFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = common::kFramesInFlight;
    // FLIP_DISCARD：现代 D3D12 的标准做法；present 之后的内容可以直接丢弃
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;

    ComPtr<IDXGISwapChain1> swapChain1;
    HR(m_factory->CreateSwapChainForHwnd(m_queue.Get(), hwnd, &desc,
                                         nullptr, nullptr, &swapChain1));
    // 禁止 Alt+Enter 自己切换全屏，那会打乱逻辑
    HR(m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));
    HR(swapChain1.As(&m_swapChain));

    // RTV 描述符堆：每个后台缓冲一个描述符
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

    // 每帧一个命令分配器，和交换链的后台缓冲一一对应
    for (FrameSlot& slot : m_slots) {
        HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&slot.allocator)));
    }
    LOG_INFO("D3D12 device and swap chain ready (%ux%u, %u frames in flight)", m_width, m_height,
             common::kFramesInFlight);
}

// 给共用 DemoRunner 的便捷重载：从 GLFW 窗口里取出 HWND + 尺寸。
// 三参数的 Init 依然保留，demo 想用任意 HWND 驱动 context 也可以。
void Context::Init(common::Window& window) {
    Init(window.Handle(), static_cast<UINT>(window.Width()), static_cast<UINT>(window.Height()));
}

// ---------------------------------------------------------------------------
// 交换链缩放：重建所有依赖客户区尺寸的东西。
//
// 为什么 ResizeBuffers 不是可选项：
//   交换链持有 kFramesInFlight 个固定像素尺寸的后台缓冲。只改视口或投影矩阵的话，
//   旧的、尺寸不同的后台缓冲还在原地：Present 会把图像缩放到窗口（输出模糊/拉伸），
//   深度缓冲和 RTV 还描述着旧尺寸，调试层还会报视口/深度范围与渲染目标不匹配。
//   后台缓冲本身必须由 IDXGISwapChain::ResizeBuffers 重新创建。
//
// 为什么必须先 WaitForGpu：
//   之前提交的帧可能还在 GPU 上执行并引用旧的后台缓冲和 RTV。只要应用还持有旧后台缓冲的引用，
//   ResizeBuffers 就会以 DXGI_ERROR_INVALID_CALL 失败；而 GPU 还在读的时候释放它们，
//   就是 GPU 时间线上的 use-after-free。等 fence 才能保证 GPU 空闲。
//
// 为什么这里的 flags 必须是 0：
//   ResizeBuffers 要求 flags 与创建时的 flags 兼容；我们的交换链创建时没带任何 flags
//   （没有 ALLOW_TEARING，也没有 FRAME_LATENCY_WAITABLE_OBJECT），所以 0 是唯一合法的值。
//   这里若传 DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING 之类的就会失败。
//
// 失败处理：ResizeBuffers 返回 HRESULT；失败（漏了引用导致 invalid call、设备移除、显存不足）
// 会通过 HR() 报错并中止，而不是悄悄留下一个重建了一半的交换链。按上面先等待再释放的顺序，
// 预期结果是 S_OK。
// ---------------------------------------------------------------------------
bool Context::Resize(UINT width, UINT height) {
    if (!m_swapChain || width == 0 || height == 0) {
        // 最小化（0x0 客户区）：完全不要碰交换链。最后一个有效的后台缓冲保持绑定；
        // 窗口层会记住挂起的尺寸，等真实的尺寸回来时再调用 Resize。
        LOG_INFO("[resize] zero-size request %ux%u (minimized) -> skip swap chain rebuild; keeping %ux%u",
                 width, height, m_width, m_height);
        return false;
    }
    if (width == m_width && height == m_height) {
        LOG_INFO("[resize] request %ux%u equals current size -> nothing to rebuild", width, height);
        return false;
    }

    // 1. GPU 空闲：在途的命令列表不能再引用旧的后台缓冲/RTV。
    WaitForGpu();

    // 2. 捕获回读的 footprint 是按旧后台缓冲尺寸算的；丢掉它，下次捕获会按新尺寸重新分配。
    //    不会有捕获在途，因为 WaitForGpu 已经完成（CaptureCurrentBackBuffer 会等它自己的 fence）。
    m_captureCmdList.Reset();
    m_captureAllocator.Reset();
    m_captureReadback.Reset();
    m_capturedRgba.clear();
    m_captureFootprint = {};
    m_captureTotalBytes = 0;
    m_captureWidth = 0;
    m_captureHeight = 0;
    m_hasCapture = false;
    m_captureRequested = false;

    // 3. 先释放 RTV 堆，再释放对旧后台缓冲的每一个引用。DXGI 要求 ResizeBuffers 之前
    //    所有引用都已释放，它才能成功。
    m_rtvHeap.Reset();
    for (auto& buffer : m_backBuffers) {
        buffer.Reset();
    }

    // 4. ResizeBuffers：BufferCount 0 = 保持 kFramesInFlight，Format UNKNOWN = 保持 RGBA8_UNORM，
    //    Flags 0 = 保持创建时的 flags。只要还有旧的引用存活，这个调用就会失败。
    const HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        LOG_ERROR("[resize] IDXGISwapChain::ResizeBuffers(0, %u, %u, UNKNOWN, 0) failed: 0x%08X",
                  width, height, static_cast<unsigned>(hr));
        HR(hr); // 抛出 -> 被 DemoRunner 捕获 -> ERROR 日志 + 非零退出码
    }
    m_width = width;
    m_height = height;

    // 5. 重建 RTV 堆并重新获取新的后台缓冲（步骤和 CreateSwapChain 相同）。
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

    LOG_INFO("[resize] back buffers now %ux%u, viewport %ux%u (RTV heap recreated, %u buffers)",
             m_width, m_height, m_width, m_height, common::kFramesInFlight);
    return true;
}

// ---------------------------------------------------------------------------
// 帧捕获（把渲染完的后台缓冲回读到 CPU 内存）
//
// D3D12 没有「读像素」调用；标准路径是：
//   后台缓冲（PRESENT）--屏障--> COPY_SOURCE --CopyTextureRegion--> READBACK 缓冲
// 拷贝走我们自己的命令列表/分配器，因此不会打扰 demo 的帧命令列表。
// ---------------------------------------------------------------------------
void Context::EnsureCaptureResources() {
    if (m_captureReadback) {
        return; // 已经分配过；每一帧捕获都复用它
    }

    // 让 D3D12 给出真实的拷贝 footprint：行跨距按 256 字节对齐（不是 width * 4），
    // 所以回读缓冲比 width*height*4 大，映射之后必须逐行解包。
    const D3D12_RESOURCE_DESC backBufferDesc = m_backBuffers[0]->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    m_device->GetCopyableFootprints(&backBufferDesc, 0, 1, 0, &footprint, nullptr, nullptr,
                                    &m_captureTotalBytes);
    m_captureFootprint = footprint;

    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK; // CPU 可见内存；GPU 把拷贝写到这里
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = m_captureTotalBytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufferDesc.SampleDesc = {1, 0};
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    // READBACK 资源必须以 COPY_DEST 状态起步（回读堆不允许用 COMMON）。
    HR(m_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&m_captureReadback)));
    HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        IID_PPV_ARGS(&m_captureAllocator)));
    HR(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_captureAllocator.Get(),
                                   nullptr, IID_PPV_ARGS(&m_captureCmdList)));
    HR(m_captureCmdList->Close()); // 命令列表创建时是打开状态；这里先关掉，每次捕获前再重置
}

void Context::CaptureCurrentBackBuffer(UINT slot) {
    EnsureCaptureResources();

    // demo 的命令列表结束时后台缓冲处于 PRESENT 状态，把它转换到 COPY_SOURCE 之后
    // CopyTextureRegion 才能从这里取源。
    HR(m_captureAllocator->Reset());
    HR(m_captureCmdList->Reset(m_captureAllocator.Get(), nullptr));

    ID3D12Resource* backBuffer = m_backBuffers[slot].Get();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = backBuffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    m_captureCmdList->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = backBuffer;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = m_captureReadback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = m_captureFootprint;
    m_captureCmdList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);

    // 在 Present 之前（以及下一帧把它当渲染目标用之前）把缓冲切回 PRESENT 状态。
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    m_captureCmdList->ResourceBarrier(1, &barrier);

    HR(m_captureCmdList->Close());

    ID3D12CommandList* lists[] = {m_captureCmdList.Get()};
    m_queue->ExecuteCommandLists(1, lists);

    // 映射之前先等 GPU：只有拷贝完成了回读缓冲才有效。
    const std::uint64_t fenceValue = ++m_fenceValue;
    HR(m_queue->Signal(m_fence.Get(), fenceValue));
    WaitForFence(fenceValue);

    m_captureWidth = m_width;
    m_captureHeight = m_height;
    const std::size_t packedRowBytes = static_cast<std::size_t>(m_captureWidth) * 4;
    m_capturedRgba.resize(packedRowBytes * m_captureHeight);

    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, static_cast<SIZE_T>(m_captureTotalBytes)};
    HR(m_captureReadback->Map(0, &readRange, &mapped));
    const auto* sourceBytes = static_cast<const std::uint8_t*>(mapped);
    for (std::uint32_t y = 0; y < m_captureHeight; ++y) {
        // 去掉 D3D12 为拷贝添加的行填充（行跨距 -> 紧密排布的 width*4）。
        // 后台缓冲格式是 R8G8B8A8_UNORM 且第 0 行就是最上面一行，所以这里已经是 RGBA8/左上角原点。
        std::memcpy(m_capturedRgba.data() + static_cast<std::size_t>(y) * packedRowBytes,
                    sourceBytes + static_cast<std::size_t>(y) * m_captureFootprint.Footprint.RowPitch,
                    packedRowBytes);
    }
    m_captureReadback->Unmap(0, nullptr);
    m_hasCapture = true;
}

bool Context::CaptureBackBuffer(std::vector<std::uint8_t>& rgba, std::uint32_t& width,
                                std::uint32_t& height) const {
    if (!m_hasCapture) {
        return false;
    }
    rgba = m_capturedRgba;
    width = m_captureWidth;
    height = m_captureHeight;
    return true;
}

void Context::Shutdown() {
    if (!m_device && !m_factory) {
        return; // 已经释放过了（demo 里手动调用一次、析构函数再调用一次也没问题）
    }
    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    // 捕获资源不属于帧槽；要在设备消失之前释放它们。
    m_captureCmdList.Reset();
    m_captureAllocator.Reset();
    m_captureReadback.Reset();
    m_capturedRgba.clear();
    m_hasCapture = false;
    m_captureRequested = false;
    // 顺序如果反过来就什么都释放不掉；泄漏的句柄不会报错，所以很容易被忽略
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
// 逐帧流程：等槽位 ->（demo 录制命令）-> 提交/present/发 fence 信号
// ===========================================================================
UINT Context::BeginFrame() {
    const UINT index = m_swapChain->GetCurrentBackBufferIndex();

    // 等这个槽位两帧前的那次提交结束，再复用它的分配器和后台缓冲
    WaitForFence(m_slots[index].fenceValue);
    HR(m_slots[index].allocator->Reset());
    return index;
}

void Context::EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList) {
    ID3D12CommandList* lists[] = {cmdList};
    m_queue->ExecuteCommandLists(1, lists);

    // 在 Present 之前拷贝后台缓冲：DXGI_SWAP_EFFECT_FLIP_DISCARD 下，present 返回之后
    // 被呈现的图像内容就不确定了，所以这是它的像素还属于我们的最后时刻。
    if (m_captureRequested) {
        CaptureCurrentBackBuffer(slot);
    }

    HR(m_swapChain->Present(1, 0)); // 1 = 开启垂直同步，避免撕裂

    // 记录这次提交对应的 fence 值；这个槽位被复用之前必须等它完成
    m_slots[slot].fenceValue = ++m_fenceValue;
    HR(m_queue->Signal(m_fence.Get(), m_slots[slot].fenceValue));
}

void Context::WaitForFence(std::uint64_t value) {
    if (value == 0) {
        return; // 这个槽位还没提交过任何东西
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