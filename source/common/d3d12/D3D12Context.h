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

#include "CommonConfig.h"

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

    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // Build everything at once: factory / device / queue / swap chain / RTV descriptors / frame slots / fence
    void Init(HWND hwnd, UINT width, UINT height);
    void Shutdown();

    // ---- The fixed per-frame routine (the demo only needs to record commands in between) ----
    // Wait for this slot's previous submission to finish, then reset its allocator; returns the slot index (also the current back buffer index)
    UINT BeginFrame();
    // Execute the command list + Present + record the fence value for the next BeginFrame to wait on
    void EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList);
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
};

} // namespace d3d12
