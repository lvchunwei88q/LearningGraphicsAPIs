// ---------------------------------------------------------------------------
// The D3D12 "foundation": debug layer -> DXGI factory -> device -> command queue -> swap chain -> RTV -> frame slots/sync
//
// All of this is pure boilerplate in both demos (creating the device still does not draw anything),
// so it lives here. The D3D12 demos are left with only what is actually worth learning:
//   root signature (ID3D12RootSignature) + PSO (ID3D12PipelineState) + recording commands
//
// The Vulkan counterpart is common/vulkan/VkContext.h, which does the same job; read them side by side.
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <dxgi1_6.h>
#include <d3d12.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "CommonConfig.h"

namespace common {
class Window;
}

namespace d3d12 {

using Microsoft::WRL::ComPtr;

// One slot per frame. An allocator cannot be reused across frames (the previous frame's commands may still be queued on the GPU),
// so each slot carries a fence value recording where its last submission ended.
struct FrameSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::uint64_t fenceValue = 0;
};

class Context {
public:
    // The back buffer format is fixed to UNORM. _SRGB is avoided on purpose: sRGB would encode the shader output again,
    // making the same clear color look brighter on screen and no longer matching the Vulkan version (which also picks UNORM)
    static constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    // Backend name used by common/DemoRunner.h for the symmetric shutdown log line:
    // "[INFO] <Backend> resources released" (D3D12 vs Vulkan), emitted after Context::Shutdown().
    static constexpr const char* kBackendName = "D3D12";

    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // Build everything at once: factory / device / queue / swap chain / RTV descriptors / frame slots / fence
    void Init(HWND hwnd, UINT width, UINT height);
    // Same as above, taking the shared GLFW window directly. This lets generic code (common/DemoRunner.h)
    // initialize either backend with one call: context.Init(window).
    void Init(common::Window& window);
    void Shutdown();

    // ---- Optional frame capture (used by --screenshot / --self-test) ----
    // Both backends share one capture contract so D3D12 and Vulkan frames can be compared pixel by pixel:
    //   * RGBA8: 4 bytes per pixel, R,G,B,A order (even if the backend swap chain is internally BGRA)
    //   * row-major and tightly packed: row pitch = width * 4, no padding
    //   * origin at the top-left: row 0 is the top scanline, matching what the window shows
    // RequestCapture() arms capture for every following frame; the readback happens inside EndFrame,
    // after the demo's commands and BEFORE Present (a FLIP_DISCARD back buffer is undefined once presented).
    void RequestCapture() { m_captureRequested = true; }
    // Cancels a pending one-frame capture request without touching the last captured image.
    // (RequestCapture stays armed until cancelled; the resize demo captures per size and cancels
    // between sizes so intermediate frames are not read back.)
    void CancelCaptureRequest() { m_captureRequested = false; }
    // Returns the most recently captured frame; false if nothing has been captured yet.
    bool CaptureBackBuffer(std::vector<std::uint8_t>& rgba, std::uint32_t& width,
                           std::uint32_t& height) const;

    // ---- The fixed per-frame routine (the demo only needs to record commands in between) ----
    // Wait for this slot's previous submission to finish, then reset its allocator; returns the slot index (also the current back buffer index)
    UINT BeginFrame();
    // Execute the command list + optional capture + Present + record the fence value for the next BeginFrame to wait on
    void EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList);
    // ---- Swap chain resize (resize_swapchain_rebuild demo) ----
    // Rebuilds every swap-chain-dependent resource of the context for a new client size:
    //   1. width == 0 || height == 0 (minimized): return false, rebuild NOTHING;
    //   2. WaitForGpu(): in-flight command lists may still reference the old back buffers, and
    //      ResizeBuffers fails with DXGI_ERROR_INVALID_CALL while any reference remains;
    //   3. release capture readback resources (sized for the old back buffer), the RTV heap and
    //      the old back buffer references;
    //   4. ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0) — BufferCount=0 keeps the
    //      existing count (kFramesInFlight), Format=UNKNOWN keeps the existing format, flags=0
    //      keeps the creation flags (the swap chain was created with no special flags);
    //   5. re-fetch the back buffers, recreate the RTV heap/descriptors, update m_width/m_height.
    // Returns true when the swap chain was rebuilt. The caller (demo.Resize) must also rebuild its
    // own size-dependent resources (depth buffer/DSV) and use the new Width()/Height() for
    // viewport/scissor/projection.
    bool Resize(UINT width, UINT height);

    // Call this once before destroying any GPU resource
    void WaitForGpu();

    // ---- Direct access for the demo, no wrapper layer, so the API stays visible as-is ----
    ID3D12Device* Device() const { return m_device.Get(); }
    ID3D12CommandQueue* Queue() const { return m_queue.Get(); }
    IDXGISwapChain3* SwapChain() const { return m_swapChain.Get(); }
    ID3D12CommandAllocator* AllocatorOf(UINT slot) const { return m_slots[slot].allocator.Get(); }
    ID3D12Resource* BackBuffer(UINT imageIndex) const { return m_backBuffers[imageIndex].Get(); }
    UINT CurrentImageIndex() const { return m_swapChain->GetCurrentBackBufferIndex(); }
    D3D12_CPU_DESCRIPTOR_HANDLE RTV(UINT imageIndex) const;
    UINT Width() const { return m_width; }
    UINT Height() const { return m_height; }

    // In Debug builds, print the messages collected by the D3D12 debug layer to the console (empty function in Release)
    void DrainDebugMessages();

private:
    void CreateFactory();
    void CreateDevice();
    void CreateSwapChain(HWND hwnd);
    void CreateSyncObjects();
    void WaitForFence(std::uint64_t value);
    // Capture helpers: allocate the reusable readback resources on first use, then copy the back buffer into them
    void EnsureCaptureResources();
    void CaptureCurrentBackBuffer(UINT slot);

    ComPtr<IDXGIFactory4> m_factory;
    std::wstring m_adapterName;

    ComPtr<ID3D12Device> m_device;
    ComPtr<ID3D12InfoQueue> m_infoQueue;
    ComPtr<ID3D12CommandQueue> m_queue;

    ComPtr<IDXGISwapChain3> m_swapChain;
    UINT m_width = 0;
    UINT m_height = 0;
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    UINT m_rtvDescriptorSize = 0;
    std::array<ComPtr<ID3D12Resource>, common::kFramesInFlight> m_backBuffers;

    std::array<FrameSlot, common::kFramesInFlight> m_slots;
    ComPtr<ID3D12Fence> m_fence;
    std::uint64_t m_fenceValue = 0;
    HANDLE m_fenceEvent = nullptr;

    // Capture resources: kept separate from the per-frame slots so capturing never touches the demo's
    // allocator/command list. A readback buffer lives in system memory (D3D12_HEAP_TYPE_READBACK) and is
    // written by a GPU copy; its rows are padded to 256-byte alignment, which we strip when packing RGBA8.
    bool m_captureRequested = false;
    bool m_hasCapture = false;
    ComPtr<ID3D12CommandAllocator> m_captureAllocator;
    ComPtr<ID3D12GraphicsCommandList> m_captureCmdList;
    ComPtr<ID3D12Resource> m_captureReadback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_captureFootprint{};
    std::uint64_t m_captureTotalBytes = 0;
    std::uint32_t m_captureWidth = 0;
    std::uint32_t m_captureHeight = 0;
    std::vector<std::uint8_t> m_capturedRgba;
};

} // namespace d3d12
