// ---------------------------------------------------------------------------
// Vulkan「地基」：volk -> instance -> surface -> 物理/逻辑设备 -> 交换链 -> image view
//                -> RenderPass -> Framebuffer -> 命令池/命令缓冲 -> 同步对象
//
// 这些在两个 demo 里都是纯样板（建完设备之后仍然什么也画不出来），所以挪到了这里。
// vulkan_demo 里剩下的才是真正值得学的东西：
//   VkPipelineLayout（= 根签名）+ VkPipeline（= PSO）+ 录制命令
//
// D3D12 的对应物是 common/d3d12/D3D12Context.h；两边的头文件对着看。
// 注意：本头文件里的 volk.h 必须在 glfw3.h（Window.h 里会包含它）之前包含，
//       否则 glfwCreateWindowSurface 不会被声明。
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include "CommonConfig.h"
#include "Window.h"

#include <array>
#include <cstdint>
#include <vector>

namespace vk {

// 一帧拿到的东西：帧槽（命令缓冲/fence/信号量）+ 要画进去的交换链图像
struct Frame {
    uint32_t frameIndex = 0; // 帧槽序号；决定用哪一套命令缓冲/fence/信号量
    uint32_t imageIndex = 0; // 交换链图像序号；决定用哪个 framebuffer
    VkCommandBuffer cmd = VK_NULL_HANDLE; // 已经 reset，可以直接 vkBeginCommandBuffer；
                                          // NULL 表示这一帧作废（交换链无效），直接跳过
};

class Context {
public:
    // 后端名，common/DemoRunner.h 用它打印对称的关闭日志行：
    // "[INFO] <Backend> resources released"（D3D12 / Vulkan），在 Context::Shutdown() 之后输出。
    static constexpr const char* kBackendName = "Vulkan";

    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // 一次性创建所有东西：instance/校验层/surface/设备/交换链/image view/render pass/framebuffer/命令缓冲/同步对象
    // GLFW 窗口只用来创建 VkSurfaceKHR 和查询尺寸
    void Init(common::Window& window);
    void Shutdown();

    // ---- 固定的逐帧流程（demo 只在中间录制命令）----
    // 等 fence -> 获取交换链图像 -> reset 命令缓冲
    Frame BeginFrame();
    // 提交命令缓冲 + present
    void EndFrame(const Frame& frame);
    // 销毁任何 GPU 资源之前都应该先调它
    void WaitIdle();

    // ---- 窗口缩放：重建交换链以及一切和像素尺寸相关的资源 ----
    // 角色和 d3d12::Context::Resize(UINT width, UINT height) 相同：
    //   * width == 0 || height == 0（最小化）-> 在等 GPU 或释放任何资源之前就记日志并返回 false；
    //     最后一份有效的交换链保持存活；
    //   * width/height 等于当前 extent -> 记日志并返回 false，什么也不重建；
    //   * 其他情况 -> RebuildSwapChain()：vkDeviceWaitIdle，丢掉旧的截图资源，
    //     用 oldSwapchain 交接创建新的 VkSwapchainKHR，释放旧的 framebuffer/image view/
    //     renderFinished 信号量（在新交换链创建之后、旧 VkSwapchainKHR 销毁之前），
    //     销毁旧交换链，取回新图像并重建 image view、framebuffer、逐图像的「render finished」
    //     信号量和 images-in-flight 表。render pass（只有格式/布局，不含像素尺寸）、命令池/缓冲、
    //     imageAvailable 信号量、in-flight fence 以及所有管线 / 管线布局 / 顶点+索引缓冲
    //     都与尺寸无关，保持不变。
    // 真正重建了返回 true。
    bool Resize(std::uint32_t width, std::uint32_t height);

    // ---- 可选的帧截图（供 --screenshot / --self-test 使用）----
    // 契约和 D3D12Context 相同（这样两个后端的画面才能逐像素对比）：
    //   * RGBA8，每像素 4 字节，顺序为 R,G,B,A（交换链的 BGRA 顺序在 CPU 上交换）
    //   * 行主序、紧密排布：行距 = width * 4
    //   * 原点在左上角：第 0 行是最上面一行
    // RequestCapture() 会让之后的每一帧都启用截图；拷贝在 EndFrame 里、demo 的 render pass 之后、
    // vkQueuePresentKHR 之前录制，用单独的命令缓冲 + staging buffer。交换链图像一旦交给呈现引擎，
    // 就不能再碰它。
    void RequestCapture() { m_captureRequested = true; }
    // 再次取消截图（一次性截图；和 D3D12Context::CancelCaptureRequest 是同一作用）：
    // --resize-test 会在某个阶段的第 10 帧启用截图，并在该帧之后立刻取消。
    void CancelCaptureRequest() { m_captureRequested = false; }
    bool CaptureBackBuffer(std::vector<std::uint8_t>& rgba, std::uint32_t& width,
                           std::uint32_t& height) const;

    // ---- 给 demo 的直通访问：不包一层，API 原样可见 ----
    VkDevice Device() const { return m_device; }
    VkPhysicalDevice PhysicalDevice() const { return m_physicalDevice; }
    uint32_t GraphicsQueueFamily() const { return m_graphicsQueueFamily; }
    VkSwapchainKHR SwapChain() const { return m_swapchain; }
    VkFormat SwapChainFormat() const { return m_swapchainFormat; }
    VkExtent2D Extent() const { return m_swapchainExtent; }
    // 持有 VkSurfaceKHR 的 GLFW 窗口。Vulkan 的 Win32 surface 会把交换链 extent 绑定到窗口的
    // 客户区（Windows 上 caps.maxImageExtent == currentExtent），所以脚本化缩放必须在调用 Resize()
    // 之前也把真实窗口改到同样大小。
    common::Window* Window() const { return m_window; }
    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer Framebuffer(uint32_t imageIndex) const { return m_framebuffers[imageIndex]; }

private:
    void CreateInstance();
    void SetupDebugMessenger();
    void CreateSurface();
    void PickPhysicalDevice();
    void CreateLogicalDevice();
    void CreateSwapChain();
    // 创建一个 VkSwapchainKHR（支持 oldSwapchain 交接），更新 m_swapchainFormat 和 m_swapchainExtent，
    // 并把新句柄「返回」出来而不动 m_swapchain：调用者负责接管它、取回图像（FetchSwapChainImages），
    // 并在合适的时机销毁旧交换链。requestedExtent == nullptr 时使用 surface 的 currentExtent
    // （或 surface 报 UINT32_MAX 时用窗口尺寸），和首次初始化完全一样。
    VkSwapchainKHR CreateSwapChain(VkSwapchainKHR oldSwapchain, const VkExtent2D* requestedExtent);
    void FetchSwapChainImages();
    // 公开的 Resize() 和 OUT_OF_DATE/SUBOPTIMAL 恢复路径共用的核心重建逻辑。
    // 前置条件：width > 0 且 height > 0（零尺寸/同尺寸的保护放在 Resize() 里）。
    bool RebuildSwapChain(std::uint32_t width, std::uint32_t height);
    // OUT_OF_DATE/SUBOPTIMAL 恢复：按窗口当前尺寸（窗口尺寸没变时按原 extent）经
    // RebuildSwapChain() 重建。最小化时返回 false。
    bool RecoverSwapChainFromOutOfDate(const char* reason);
    void CreateImageViews();
    void CreateRenderPass();
    void CreateFramebuffers();
    void CreateCommandBuffers();
    void CreateSyncObjects();

    // 找一个既能画图又能向本窗口 present 的队列族
    bool FindGraphicsQueueFamily(VkPhysicalDevice device, uint32_t& familyIndex) const;
    // 截图辅助：懒分配 staging buffer/命令缓冲/信号量/fence，然后把图像拷到 buffer（image->buffer）
    uint32_t FindMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const;
    void EnsureCaptureResources();
    void RecordCaptureCommands(const Frame& frame);
    // 销毁所有截图资源（staging buffer/内存、拷贝命令缓冲、截图信号量和 fence）并重置截图状态。
    // Shutdown() 和每次交换链重建都会调用：staging buffer 是按旧 extent 分配的，
    // m_captureDone 也是每个旧交换链图像一个信号量，所以两者都会在下一个被截图的帧上懒重建。
    void DestroyCaptureResources();

    common::Window* m_window = nullptr;

    VkInstance m_instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT m_debugMessenger = VK_NULL_HANDLE;
    bool m_validationEnabled = false;
    VkSurfaceKHR m_surface = VK_NULL_HANDLE;

    VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
    uint32_t m_graphicsQueueFamily = 0;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_graphicsQueue = VK_NULL_HANDLE;
    VkQueue m_presentQueue = VK_NULL_HANDLE;

    VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
    VkFormat m_swapchainFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_swapchainExtent{};
    std::vector<VkImage> m_swapchainImages;
    std::vector<VkImageView> m_swapchainImageViews;
    std::vector<VkFramebuffer> m_framebuffers;

    VkRenderPass m_renderPass = VK_NULL_HANDLE;

    VkCommandPool m_commandPool = VK_NULL_HANDLE;
    std::array<VkCommandBuffer, common::kFramesInFlight> m_commandBuffers{};

    std::array<VkSemaphore, common::kFramesInFlight> m_imageAvailable{};
    std::vector<VkSemaphore> m_renderFinished; // 每个交换链图像一个，不能按帧
    std::array<VkFence, common::kFramesInFlight> m_inFlightFences{};
    std::vector<VkFence> m_imagesInFlight;
    uint32_t m_currentFrame = 0;

    // 缩放 / out-of-date 状态的记录：
    //   m_swapchainOutOfDate     = 当 vkAcquireNextImageKHR / vkQueuePresentKHR 返回
    //                              VK_SUBOPTIMAL_KHR 或 VK_ERROR_OUT_OF_DATE_KHR 时置位；
    //                              在下一次 BeginFrame 开头消费，经 RebuildSwapChain()
    //                              （与 Resize() 同一套核心逻辑）重建。
    //   m_swapchainWindowWidth/Height = 当前交换链创建那一刻的窗口客户区尺寸，恢复时可以用来
    //                              区分「窗口尺寸变了」和「尺寸没变但驱动要求重建」（DPI/换显示器）。
    bool m_swapchainOutOfDate = false;
    int m_swapchainWindowWidth = 0;
    int m_swapchainWindowHeight = 0;

    // 截图资源（第一个被截图的帧才分配，之后复用）。拷贝在它自己的命令缓冲里跑，先等
    // m_captureStart，然后发出逐交换链图像的 m_captureDone[i] 供 present 等待：
    // 截图模式下，帧提交发信号的是 m_captureStart，而不是通常的 renderFinished 信号量。
    // Done 按图像区分（不是全局一个信号量），因为呈现是异步的——在呈现引擎还没完成对上一帧的
    // 等待之前，同一个信号量不能再次被发信号（这也是 m_renderFinished 按图像区分的原因）。
    bool m_captureRequested = false;
    bool m_hasCapture = false;
    VkCommandBuffer m_captureCmd = VK_NULL_HANDLE;
    VkSemaphore m_captureStart = VK_NULL_HANDLE;
    std::vector<VkSemaphore> m_captureDone;
    VkFence m_captureFence = VK_NULL_HANDLE;
    VkBuffer m_captureBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_captureMemory = VK_NULL_HANDLE;
    VkDeviceSize m_captureBufferSize = 0;
    uint32_t m_captureWidth = 0;
    uint32_t m_captureHeight = 0;
    std::vector<std::uint8_t> m_capturedRgba;
};

} // namespace vk