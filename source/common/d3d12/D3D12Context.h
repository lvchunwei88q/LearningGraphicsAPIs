// ---------------------------------------------------------------------------
// D3D12 的「地基」：调试层 -> DXGI 工厂 -> 设备 -> 命令队列 -> 交换链 -> RTV -> 帧槽/同步
//
// 这些在两个 demo 里都是纯样板代码（创建设备本身仍然不画任何东西），所以放在这里。
// D3D12 demo 只剩下真正值得学的部分：
//   根签名（ID3D12RootSignature）+ PSO（ID3D12PipelineState）+ 录制命令
//
// Vulkan 侧对应的是 common/vulkan/VkContext.h，它做同样的事；把两者并排对照着读。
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

// 每帧一个槽位。一个分配器不能跨帧复用（上一帧的命令可能还在 GPU 上排队），
// 所以每个槽位带一个 fence 值，记录它上一次提交到哪里结束。
struct FrameSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::uint64_t fenceValue = 0;
};

class Context {
public:
    // 后台缓冲格式固定为 UNORM。故意避开 _SRGB：sRGB 会把着色器输出再编码一遍，
    // 让同样的清屏色在屏幕上显得更亮，也不再和 Vulkan 版本一致（Vulkan 也选 UNORM）
    static constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

    // common/DemoRunner.h 用来打印对称的收尾日志行的后端名：
    // "[INFO] <Backend> resources released"（D3D12 或 Vulkan），在 Context::Shutdown() 之后输出。
    static constexpr const char* kBackendName = "D3D12";

    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // 一次性把全部东西建好：工厂 / 设备 / 队列 / 交换链 / RTV 描述符 / 帧槽 / fence
    void Init(HWND hwnd, UINT width, UINT height);
    // 同上，但直接接收共用的 GLFW 窗口。这样通用代码（common/DemoRunner.h）
    // 一个调用就能初始化任意后端：context.Init(window)。
    void Init(common::Window& window);
    void Shutdown();

    // ---- 可选的帧捕获（供 --screenshot / --self-test 使用）----
    // 两个后端共用一份捕获契约，这样 D3D12 和 Vulkan 的帧才能逐像素比较：
    //   * RGBA8：每像素 4 字节，按 R,G,B,A 顺序（即使后端交换链内部是 BGRA）
    //   * 行主序且紧密排布：行跨距 = width * 4，没有填充
    //   * 原点在左上角：第 0 行是最上面一行扫描线，与窗口显示一致
    // RequestCapture() 对之后每一帧都启用捕获；回读发生在 EndFrame 内部，
    // 在 demo 的命令之后、Present 之前（FLIP_DISCARD 的后台缓冲在 present 之后就不确定了）。
    void RequestCapture() { m_captureRequested = true; }
    // 取消挂起的单帧捕获请求，不影响最后捕获到的图像。
    // （RequestCapture 会一直保持启用直到被取消；resize 示例按尺寸分别捕获，并在相邻尺寸之间取消，
    // 免得回读中间帧。）
    void CancelCaptureRequest() { m_captureRequested = false; }
    // 返回最近捕获的一帧；还没捕获过则返回 false。
    bool CaptureBackBuffer(std::vector<std::uint8_t>& rgba, std::uint32_t& width,
                           std::uint32_t& height) const;

    // ---- 固定的逐帧流程（demo 只需要在中间录制命令）----
    // 等这个槽位上一次提交完成，然后重置它的分配器；返回槽位索引（同时也是当前后台缓冲索引）
    UINT BeginFrame();
    // 执行命令列表 + 可选捕获 + Present + 记录 fence 值，供下一次 BeginFrame 等待
    void EndFrame(UINT slot, ID3D12GraphicsCommandList* cmdList);
    // ---- 交换链缩放（resize_swapchain_rebuild 示例）----
    // 按新的客户区尺寸重建 context 里所有依赖交换链的资源：
    //   1. width == 0 || height == 0（最小化）：返回 false，什么都不重建；
    //   2. WaitForGpu()：在途的命令列表可能还在引用旧的后台缓冲，只要还有引用存在，
    //      ResizeBuffers 就会以 DXGI_ERROR_INVALID_CALL 失败；
    //   3. 释放捕获回读资源（按旧后台缓冲尺寸分配的）、RTV 堆和旧的后台缓冲引用；
    //   4. ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0) —— BufferCount=0 保持
    //      现有数量（kFramesInFlight），Format=UNKNOWN 保持现有格式，flags=0
    //      保持创建标志（交换链创建时没带特殊标志）；
    //   5. 重新获取后台缓冲，重建 RTV 堆/描述符，更新 m_width/m_height。
    // 交换链重建成功时返回 true。调用方（demo.Resize）还必须重建自己依赖尺寸的资源
    // （深度缓冲/DSV），并用新的 Width()/Height() 来设置视口/裁剪矩形/投影矩阵。
    bool Resize(UINT width, UINT height);

    // 销毁任何 GPU 资源之前先调用一次
    void WaitForGpu();

    // ---- 直接访问，不做包装层，让 API 保持原样可见 ----
    ID3D12Device* Device() const { return m_device.Get(); }
    ID3D12CommandQueue* Queue() const { return m_queue.Get(); }
    IDXGISwapChain3* SwapChain() const { return m_swapChain.Get(); }
    ID3D12CommandAllocator* AllocatorOf(UINT slot) const { return m_slots[slot].allocator.Get(); }
    ID3D12Resource* BackBuffer(UINT imageIndex) const { return m_backBuffers[imageIndex].Get(); }
    UINT CurrentImageIndex() const { return m_swapChain->GetCurrentBackBufferIndex(); }
    D3D12_CPU_DESCRIPTOR_HANDLE RTV(UINT imageIndex) const;
    UINT Width() const { return m_width; }
    UINT Height() const { return m_height; }

    // Debug 构建下把 D3D12 调试层收集的消息打印到控制台（Release 下是空函数）
    void DrainDebugMessages();

private:
    void CreateFactory();
    void CreateDevice();
    void CreateSwapChain(HWND hwnd);
    void CreateSyncObjects();
    void WaitForFence(std::uint64_t value);
    // 捕获辅助：首次使用时分配可复用的回读资源，然后把后台缓冲拷贝进去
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

    // 捕获资源：和逐帧槽位分开保存，这样捕获永远不会碰 demo 的分配器/命令列表。
    // 回读缓冲位于系统内存（D3D12_HEAP_TYPE_READBACK），由 GPU 拷贝写入；
    // 它的每一行会按 256 字节对齐填充，打包成 RGBA8 时再把填充去掉。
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