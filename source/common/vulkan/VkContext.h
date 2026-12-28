// ---------------------------------------------------------------------------
// Vulkan "foundation": volk -> instance -> surface -> physical/logical device -> swap chain -> image views
//                     -> RenderPass -> Framebuffers -> command pool/buffers -> synchronization objects
//
// All of this is pure boilerplate in both demos (you still cannot draw anything after creating the device),
// so it is moved here. All that remains in vulkan_demo is what is really worth learning:
//   VkPipelineLayout (= root signature) + VkPipeline (= PSO) + recording commands
//
// The D3D12 counterpart is common/d3d12/D3D12Context.h; read them side by side.
// Note: volk.h in this header must be included before glfw3.h (Window.h includes glfw3.h),
//      otherwise glfwCreateWindowSurface will not be declared.
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>

#include "CommonConfig.h"
#include "Window.h"

#include <array>
#include <cstdint>
#include <vector>

namespace vk {

// What we get for one frame: the frame slot (command buffer/fence/semaphore) + the swap chain image to draw into
struct Frame {
    uint32_t frameIndex = 0; // frame slot index; decides which command buffer/fence/semaphore to use
    uint32_t imageIndex = 0; // swap chain image index; decides which framebuffer to use
    VkCommandBuffer cmd = VK_NULL_HANDLE; // already reset and ready for vkBeginCommandBuffer;
                                          // NULL means this frame is void (swap chain invalid), just skip it
};

class Context {
public:
    Context() = default;
    ~Context();

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // Creates everything in one go: instance/validation layers/surface/device/swap chain/image views/render pass/framebuffers/command buffers/sync
    // The GLFW window is only used to create the VkSurfaceKHR and query the size
    void Init(common::Window& window);
    void Shutdown();

    // ---- Fixed per-frame routine (the demo only records commands in between) ----
    // Wait on fence -> acquire swap chain image -> reset command buffer
    Frame BeginFrame();
    // Submit the command buffer + present
    void EndFrame(const Frame& frame);
    // Should be called before destroying any GPU resource
    void WaitIdle();

    // ---- Pass-through access for the demo: no wrapper layer, the API stays visible as-is ----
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

    // Finds a queue family that can both draw and present to this window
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
    std::vector<VkSemaphore> m_renderFinished; // one per swap chain image, cannot be per frame
    std::array<VkFence, common::kFramesInFlight> m_inFlightFences{};
    std::vector<VkFence> m_imagesInFlight;
    uint32_t m_currentFrame = 0;
};

} // namespace vk