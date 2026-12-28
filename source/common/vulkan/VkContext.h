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
    // Backend name used by common/DemoRunner.h for the symmetric shutdown log line:
    // "[INFO] <Backend> resources released" (D3D12 vs Vulkan), emitted after Context::Shutdown().
    static constexpr const char* kBackendName = "Vulkan";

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

    // ---- Window resize: rebuild the swap chain and everything that owns pixels ----
    // Same role as d3d12::Context::Resize(UINT width, UINT height):
    //   * width == 0 || height == 0 (minimized) -> log and return false BEFORE waiting for the GPU
    //     or releasing anything; the last valid swap chain stays alive;
    //   * width/height equal to the current extent -> log and return false, nothing is rebuilt;
    //   * otherwise -> RebuildSwapChain(): vkDeviceWaitIdle, drop the old capture resources, create
    //     a new VkSwapchainKHR with oldSwapchain handover, release the old framebuffers/image
    //     views/renderFinished semaphores (after the new swap chain exists, before the old
    //     VkSwapchainKHR is destroyed), destroy the old swap chain, fetch the new images and
    //     recreate the image views, framebuffers, per-image "render finished" semaphores and the
    //     images-in-flight table. The render pass (formats/layouts only, no pixel extent), command
    //     pool/buffers, imageAvailable semaphores, in-flight fences and every pipeline / pipeline
    //     layout / vertex+index buffer are size-independent and kept.
    // Returns true when a rebuild happened.
    bool Resize(std::uint32_t width, std::uint32_t height);

    // ---- Optional frame capture (used by --screenshot / --self-test) ----
    // Same contract as D3D12Context (so both backends' frames can be compared pixel by pixel):
    //   * RGBA8, 4 bytes per pixel in R,G,B,A order (the swap chain's BGRA order is swapped on the CPU)
    //   * row-major and tightly packed: row pitch = width * 4
    //   * origin at the top-left: row 0 is the top scanline
    // RequestCapture() arms capture for every following frame; the copy is recorded in EndFrame after
    // the demo's render pass and BEFORE vkQueuePresentKHR, using a separate command buffer + staging
    // buffer. A swap chain image must not be touched after it has been handed to the presentation engine.
    void RequestCapture() { m_captureRequested = true; }
    // Disarms capture again (one-shot capture; same helper as D3D12Context::CancelCaptureRequest):
    // --resize-test arms capture for the 10th frame of a stage and cancels it right after that frame.
    void CancelCaptureRequest() { m_captureRequested = false; }
    bool CaptureBackBuffer(std::vector<std::uint8_t>& rgba, std::uint32_t& width,
                           std::uint32_t& height) const;

    // ---- Pass-through access for the demo: no wrapper layer, the API stays visible as-is ----
    VkDevice Device() const { return m_device; }
    VkPhysicalDevice PhysicalDevice() const { return m_physicalDevice; }
    uint32_t GraphicsQueueFamily() const { return m_graphicsQueueFamily; }
    VkSwapchainKHR SwapChain() const { return m_swapchain; }
    VkFormat SwapChainFormat() const { return m_swapchainFormat; }
    VkExtent2D Extent() const { return m_swapchainExtent; }
    // The GLFW-backed window that owns the VkSurfaceKHR. A Vulkan Win32 surface ties the swap chain
    // extent to the window's client area (caps.maxImageExtent == currentExtent on Windows), so a
    // scripted resize must resize the real window too before calling Resize().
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
    // Creates a VkSwapchainKHR (oldSwapchain handover supported), updates m_swapchainFormat and
    // m_swapchainExtent, and RETURNS the new handle without touching m_swapchain: the caller adopts
    // it, fetches its images (FetchSwapChainImages) and destroys the old swap chain at the right
    // point. With requestedExtent == nullptr the surface's currentExtent (or the window size when
    // the surface reports UINT32_MAX) is used, exactly like a first-time initialization.
    VkSwapchainKHR CreateSwapChain(VkSwapchainKHR oldSwapchain, const VkExtent2D* requestedExtent);
    void FetchSwapChainImages();
    // Core rebuild shared by public Resize() and by the OUT_OF_DATE/SUBOPTIMAL recovery path.
    // Preconditions: width > 0 and height > 0 (zero/same-size guards live in Resize()).
    bool RebuildSwapChain(std::uint32_t width, std::uint32_t height);
    // OUT_OF_DATE/SUBOPTIMAL recovery: rebuild through RebuildSwapChain() for the window's current
    // size (or the same extent when the window size did not change). Returns false if minimized.
    bool RecoverSwapChainFromOutOfDate(const char* reason);
    void CreateImageViews();
    void CreateRenderPass();
    void CreateFramebuffers();
    void CreateCommandBuffers();
    void CreateSyncObjects();

    // Finds a queue family that can both draw and present to this window
    bool FindGraphicsQueueFamily(VkPhysicalDevice device, uint32_t& familyIndex) const;
    // Capture helpers: lazily allocate the staging buffer/command buffer/semaphores/fence, then copy image->buffer
    uint32_t FindMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const;
    void EnsureCaptureResources();
    void RecordCaptureCommands(const Frame& frame);
    // Destroys every capture resource (staging buffer/memory, copy command buffer, capture semaphores
    // and fence) and resets the capture state. Used by Shutdown() and by every swap chain rebuild:
    // the staging buffer was sized for the old extent and m_captureDone has one semaphore per old
    // swap chain image, so both are re-created lazily on the next captured frame.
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
    std::vector<VkSemaphore> m_renderFinished; // one per swap chain image, cannot be per frame
    std::array<VkFence, common::kFramesInFlight> m_inFlightFences{};
    std::vector<VkFence> m_imagesInFlight;
    uint32_t m_currentFrame = 0;

    // Resize / out-of-date bookkeeping:
    //   m_swapchainOutOfDate     = set when vkAcquireNextImageKHR / vkQueuePresentKHR returned
    //                              VK_SUBOPTIMAL_KHR or VK_ERROR_OUT_OF_DATE_KHR; consumed at the
    //                              start of the next BeginFrame, which rebuilds through
    //                              RebuildSwapChain() (the same core Resize() uses).
    //   m_swapchainWindowWidth/Height = window client size at the moment the current swap chain was
    //                              created, so recovery can tell "the window changed size" from
    //                              "same size, driver asked for a rebuild" (DPI/monitor move).
    bool m_swapchainOutOfDate = false;
    int m_swapchainWindowWidth = 0;
    int m_swapchainWindowHeight = 0;

    // Capture resources (allocated on first captured frame, reused afterwards). The copy runs in its own
    // command buffer and waits on m_captureStart, then signals the per-swap-chain-image m_captureDone[i]
    // that Present waits on: the frame submit signals m_captureStart instead of the usual renderFinished
    // semaphore in capture mode. Done is per image (not one global semaphore) because presentation is
    // asynchronous — the same semaphore must not be re-signaled before the presentation engine has
    // finished waiting on it for the earlier frame (the same reason m_renderFinished is per image).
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