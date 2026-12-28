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

// Convenience overload for the shared DemoRunner: pull HWND + size out of the GLFW window.
// The 3-argument Init still exists so a demo can drive the context with any HWND if it wants.
void Context::Init(common::Window& window) {
    Init(window.Handle(), static_cast<UINT>(window.Width()), static_cast<UINT>(window.Height()));
}

// ---------------------------------------------------------------------------
// Swap chain resize: rebuild everything that depends on the client size.
//
// Why ResizeBuffers is not optional:
//   The swap chain owns kFramesInFlight back buffers of a fixed pixel size. Changing only the
//   viewport or the projection matrix would leave the old, differently sized back buffers in
//   place: Present would scale the image to the window (blurry/stretched output), the depth
//   buffer and RTVs would still describe the old size, and the debug layer would report
//   mismatches between viewport/depth bounds and the render target. The back buffers themselves
//   must be recreated by IDXGISwapChain::ResizeBuffers.
//
// Why WaitForGpu must come first:
//   Frames submitted earlier may still be executing on the GPU and reference the old back
//   buffers and RTVs. ResizeBuffers fails with DXGI_ERROR_INVALID_CALL if the application still
//   holds references to the old back buffers, and releasing them while the GPU is reading would
//   be a use-after-free on the GPU timeline. Waiting for the fence guarantees the GPU is idle.
//
// Why flags must be 0 here:
//   ResizeBuffers requires the flags to be compatible with the flags used at creation; our swap
//   chain was created with no flags (no ALLOW_TEARING, no FRAME_LATENCY_WAITABLE_OBJECT), so 0
//   is the only valid value. Passing e.g. DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING here would fail.
//
// Failure handling: ResizeBuffers returns an HRESULT; a failure (invalid call because a
// reference was missed, device removed, out of memory) is reported as an error via HR() and
// aborts instead of silently keeping a half-rebuilt swap chain. Under the wait + release order
// above, the expected result is S_OK.
// ---------------------------------------------------------------------------
bool Context::Resize(UINT width, UINT height) {
    if (!m_swapChain || width == 0 || height == 0) {
        // Minimized (0x0 client area): do not touch the swap chain at all. The last valid back
        // buffers stay bound; the window layer remembers the pending size and calls Resize again
        // once a real size returns.
        LOG_INFO("[resize] zero-size request %ux%u (minimized) -> skip swap chain rebuild; keeping %ux%u",
                 width, height, m_width, m_height);
        return false;
    }
    if (width == m_width && height == m_height) {
        LOG_INFO("[resize] request %ux%u equals current size -> nothing to rebuild", width, height);
        return false;
    }

    // 1. GPU idle: no in-flight command list may still reference the old back buffers/RTVs.
    WaitForGpu();

    // 2. The capture readback footprint is sized for the old back buffer; drop it so the next
    //    capture allocates one for the new size. No capture is in flight because WaitForGpu
    //    already completed (CaptureCurrentBackBuffer waits on its own fence).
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

    // 3. Release the RTV heap first, then every reference to the old back buffers. DXGI requires
    //    all references to be released before ResizeBuffers can succeed.
    m_rtvHeap.Reset();
    for (auto& buffer : m_backBuffers) {
        buffer.Reset();
    }

    // 4. ResizeBuffers: BufferCount 0 = keep kFramesInFlight, Format UNKNOWN = keep RGBA8_UNORM,
    //    Flags 0 = keep creation flags. The call fails if any old reference is still alive.
    const HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        LOG_ERROR("[resize] IDXGISwapChain::ResizeBuffers(0, %u, %u, UNKNOWN, 0) failed: 0x%08X",
                  width, height, static_cast<unsigned>(hr));
        HR(hr); // throws -> caught by DemoRunner -> ERROR log + non-zero exit code
    }
    m_width = width;
    m_height = height;

    // 5. Recreate the RTV heap and re-fetch the new back buffers (same steps as CreateSwapChain).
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
// Frame capture (read back a rendered back buffer to CPU memory)
//
// D3D12 has no "read pixels" call; the standard path is:
//   back buffer (PRESENT) --barrier--> COPY_SOURCE --CopyTextureRegion--> READBACK buffer
// The copy runs on our own command list/allocator so it cannot disturb the demo's frame command list.
// ---------------------------------------------------------------------------
void Context::EnsureCaptureResources() {
    if (m_captureReadback) {
        return; // already allocated; reused for every captured frame
    }

    // Ask D3D12 for the real copy footprint: row pitch is 256-byte aligned (not width * 4), so the
    // readback buffer is larger than width*height*4 and must be unpacked row by row after mapping.
    const D3D12_RESOURCE_DESC backBufferDesc = m_backBuffers[0]->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    m_device->GetCopyableFootprints(&backBufferDesc, 0, 1, 0, &footprint, nullptr, nullptr,
                                    &m_captureTotalBytes);
    m_captureFootprint = footprint;

    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK; // CPU-visible memory; GPU writes the copy here
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = m_captureTotalBytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufferDesc.SampleDesc = {1, 0};
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    // A READBACK resource must start in COPY_DEST state (COMMON is illegal for readback heaps).
    HR(m_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&m_captureReadback)));
    HR(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        IID_PPV_ARGS(&m_captureAllocator)));
    HR(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_captureAllocator.Get(),
                                   nullptr, IID_PPV_ARGS(&m_captureCmdList)));
    HR(m_captureCmdList->Close()); // command lists are created open; close now, reset per capture
}

void Context::CaptureCurrentBackBuffer(UINT slot) {
    EnsureCaptureResources();

    // The demo's command list ended with the back buffer in PRESENT state, which is where
    // CopyTextureRegion can take its source from after transitioning it to COPY_SOURCE.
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

    // Put the buffer back in PRESENT state before Present (and before the next frame's render target use).
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    m_captureCmdList->ResourceBarrier(1, &barrier);

    HR(m_captureCmdList->Close());

    ID3D12CommandList* lists[] = {m_captureCmdList.Get()};
    m_queue->ExecuteCommandLists(1, lists);

    // Wait on the GPU before mapping: the readback buffer is only valid once the copy has completed.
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
        // Drop the row padding D3D12 added for the copy (row pitch -> tightly packed width*4).
        // The back buffer format is R8G8B8A8_UNORM and row 0 is the top row, so this is already RGBA8/top-left.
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
        return; // Already released (safe to call once manually in the demo and again from the destructor)
    }
    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    // Capture resources are not part of the frame slots; release them before the device goes away.
    m_captureCmdList.Reset();
    m_captureAllocator.Reset();
    m_captureReadback.Reset();
    m_capturedRgba.clear();
    m_hasCapture = false;
    m_captureRequested = false;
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

    // Copy the back buffer BEFORE Present: with DXGI_SWAP_EFFECT_FLIP_DISCARD the presented image
    // is undefined after Present returns, so this is the last moment its pixels still belong to us.
    if (m_captureRequested) {
        CaptureCurrentBackBuffer(slot);
    }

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
