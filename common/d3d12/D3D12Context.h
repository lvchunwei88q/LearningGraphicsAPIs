// ---------------------------------------------------------------------------
// D3D12 的"底座"：调试层 → DXGI 工厂 → 设备 → 命令队列 → 交换链 → RTV → 帧槽/同步
//
// 这一整段在两个 demo 里都是纯样板代码（建完设备还画不了任何东西），
// 所以挪到这里。d3d12_demo 里只剩下真正要学的东西：
//   根签名(ID3D12RootSignature) + PSO(ID3D12PipelineState) + 录制命令
//
// 对应 Vulkan 版是 common/vulkan/VkContext.h，干的是同一件事，建议并排看。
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

// 一帧一个槽位。分配器不能跨帧复用（上一帧的命令可能还在 GPU 里排队），
// 所以要配一个 fence 值记住"这一槽最后提交到哪了"
struct FrameSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::uint64_t fenceValue = 0;
};

class Context {
public:
    // 后缓冲格式固定 UNORM。故意不用 _SRGB：sRGB 会把着色器输出再编码一次，
    // 同一个清屏色在屏幕上会变亮，和 Vulkan 版（也挑 UNORM）就对不上了
    static constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // 一次建完：工厂 / 设备 / 队列 / 交换链 / RTV 描述符 / 帧槽 / fence
    void Init(HWND hwnd, UINT width, UINT height);
    void Shutdown();

    // ---- 每帧的固定套路（demo 只要夹在中间录命令）----
    // 等这一槽上次的提交跑完，再重置它的分配器；返回槽位下标（同时也是当前后缓冲下标）
    UINT BeginFrame();
    // 执行命令列表 + Present + 记下这次的 fence 值，供下次 BeginFrame 等
    void EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList);
    // 销毁任何 GPU 资源之前都该调一次
    void WaitForGpu();

    // ---- 给 demo 直通访问，不包一层封装，API 还是原样看 ----
    ID3D12Device* Device() const { return m_device.Get(); }
    ID3D12CommandQueue* Queue() const { return m_queue.Get(); }
    IDXGISwapChain3* SwapChain() const { return m_swapChain.Get(); }
    ID3D12CommandAllocator* AllocatorOf(UINT slot) const { return m_slots[slot].allocator.Get(); }
    ID3D12Resource* BackBuffer(UINT imageIndex) const { return m_backBuffers[imageIndex].Get(); }
    UINT CurrentImageIndex() const { return m_swapChain->GetCurrentBackBufferIndex(); }
    D3D12_CPU_DESCRIPTOR_HANDLE RTV(UINT imageIndex) const;
    UINT Width() const { return m_width; }
    UINT Height() const { return m_height; }

    // Debug 构建下把 D3D12 调试层攒的消息打到控制台（Release 是空函数）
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
