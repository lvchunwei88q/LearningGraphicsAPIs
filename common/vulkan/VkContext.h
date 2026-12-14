// ---------------------------------------------------------------------------
// Vulkan 的"底座"：volk → 实例 → 表面 → 物理/逻辑设备 → 交换链 → 图像视图
//                 → RenderPass → Framebuffer → 命令池/缓冲 → 同步对象
//
// 这一整段在两个 demo 里都是纯样板代码（建完设备还画不了任何东西），
// 所以挪到这里。vulkan_demo 里只剩下真正要学的东西：
//   VkPipelineLayout(=根签名) + VkPipeline(=PSO) + 录制命令
//
// 对应 D3D12 版是 common/d3d12/D3D12Context.h，建议并排看。
// 注意：本头文件里的 volk.h 必须早于 glfw3.h 被包含（Window.h 里会包含 glfw3.h），
//      否则 glfwCreateWindowSurface 不会被声明。
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include "CommonConfig.h"
#include "Window.h"

#include <array>
#include <cstdint>
#include <vector>

namespace vk {

// 一帧拿到的东西：帧槽（命令缓冲/围栏/信号量）+ 本次要画的交换链图像
struct Frame {
    uint32_t frameIndex = 0; // 帧槽下标，决定用哪个命令缓冲/围栏/信号量
    uint32_t imageIndex = 0; // 交换链图像下标，决定用哪个 Framebuffer
    VkCommandBuffer cmd = VK_NULL_HANDLE; // 已经 Reset，可以直接 vkBeginCommandBuffer
                                          // 为 NULL 表示这一帧作废（交换链失效），直接跳过
};

class Context {
public:
    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // 一次建完：实例/校验层/表面/设备/交换链/图像视图/RenderPass/Framebuffer/命令缓冲/同步
    // GLFW 窗口只用来建 VkSurfaceKHR 和取尺寸
    void Init(common::Window& window);
    void Shutdown();

    // ---- 每帧的固定套路（demo 只要夹在中间录命令）----
    // 等围栏 → 取交换链图像 → 重置命令缓冲
    Frame BeginFrame();
    // 提交命令缓冲 + 呈现
    void EndFrame(const Frame& frame);
    // 销毁任何 GPU 资源之前都该调一次
    void WaitIdle();

    // ---- 给 demo 直通访问，不包一层封装，API 还是原样看 ----
    VkDevice Device() const { return m_device; }
    VkPhysicalDevice PhysicalDevice() const { return m_physicalDevice; }
    uint32_t GraphicsQueueFamily() const { return m_graphicsQueueFamily; }
    VkSwapchainKHR SwapChain() const { return m_swapchain; }
    VkFormat SwapChainFormat() const { return m_swapchainFormat; }
    VkExtent2D Extent() const { return m_swapchainExtent; }
    VkRenderPass RenderPass() const { return m_renderPass; }
    VkFramebuffer Framebuffer(uint32_t imageIndex) const { return m_framebuffers[imageIndex]; }

private:
    void CreateInstance();
    void SetupDebugMessenger();
    void CreateSurface();
    void PickPhysicalDevice();
    void CreateLogicalDevice();
    void CreateSwapChain();
    void CreateImageViews();
    void CreateRenderPass();
    void CreateFramebuffers();
    void CreateCommandBuffers();
    void CreateSyncObjects();

    // 找一个既能画图、又能往这个窗口呈现的队列族
    bool FindGraphicsQueueFamily(VkPhysicalDevice device, uint32_t& familyIndex) const;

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
    std::vector<VkSemaphore> m_renderFinished; // 每张交换链图像一个，不能按帧分
    std::array<VkFence, common::kFramesInFlight> m_inFlightFences{};
    std::vector<VkFence> m_imagesInFlight;
    uint32_t m_currentFrame = 0;
};

} // namespace vk
