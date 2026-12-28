#include "VkContext.h"

#include "Log.h"
#include "VkCheck.h"

#include <cstring>
#include <stdexcept>

namespace vk {

namespace {

// Validation layer callback: in Debug builds every "you misused the API" message comes through here
VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* /*userData*/) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        LOG_WARN("[Vulkan validation layer] %s", data->pMessage);
    } else {
        LOG_INFO("[Vulkan validation layer] %s", data->pMessage);
    }
    return VK_FALSE; // returning TRUE aborts the call that misbehaved; during learning FALSE keeps it observable
}

bool HasValidationLayer() {
    uint32_t count = 0;
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    for (const auto& layer : layers) {
        if (std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

Context::~Context() {
    Shutdown();
}

void Context::Init(common::Window& window) {
    m_window = &window;

    // Vulkan entry points are not linked against a lib; they are function pointers fetched one by one
    // from vulkan-1.dll at runtime, and volk wraps that in a single call. Must happen before any vk* call.
    if (volkInitialize() != VK_SUCCESS) {
        throw std::runtime_error("volkInitialize failed (is vulkan-1.dll missing? Check the GPU driver / Vulkan Runtime)");
    }
    LOG_INFO("volk initialized");

    CreateInstance();
    SetupDebugMessenger();
    CreateSurface();
    PickPhysicalDevice();
    CreateLogicalDevice();
    CreateSwapChain();
    CreateImageViews();
    CreateRenderPass();
    CreateFramebuffers();
    CreateCommandBuffers();
    CreateSyncObjects();

    LOG_INFO("Vulkan device and swap chain ready (%ux%u, %u frames in flight)", m_swapchainExtent.width,
             m_swapchainExtent.height, common::kFramesInFlight);
}

// ===========================================================================
// 1. Instance: Vulkan's "root object". App info, extensions, and validation layers are declared here.
//    Counterpart to CreateDXGIFactory2 + D3D12CreateDevice combined in D3D12
// ===========================================================================
void Context::CreateInstance() {
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LearningGraphicsAPIs";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "LearningGraphicsAPIs";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_2; // negative-height viewport (Y flip) requires 1.1+, and we want 1.2 here

    // GLFW works out the platform-specific extensions for us: VK_KHR_surface + VK_KHR_win32_surface
    uint32_t glfwExtensionCount = 0;
    const char** glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
    std::vector<const char*> extensions(glfwExtensions, glfwExtensions + glfwExtensionCount);
    for (uint32_t i = 0; i < glfwExtensionCount; ++i) {
        LOG_INFO("Instance extension: %s", extensions[i]);
    }

#ifndef NDEBUG
    if (HasValidationLayer()) {
        m_validationEnabled = true;
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        LOG_INFO("Enabled VK_LAYER_KHRONOS_validation");
    } else {
        LOG_WARN("VK_LAYER_KHRONOS_validation not found, skipping validation layers (install the Vulkan SDK and restart the terminal)");
    }
#endif

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    createInfo.ppEnabledExtensionNames = extensions.data();
    if (m_validationEnabled) {
        createInfo.enabledLayerCount = 1;
        const char* layer = "VK_LAYER_KHRONOS_validation";
        createInfo.ppEnabledLayerNames = &layer;
    }

    VK_CHECK(vkCreateInstance(&createInfo, nullptr, &m_instance));
    // Once the instance exists, load all instance-level function pointers into volk's global table
    volkLoadInstance(m_instance);
}

void Context::SetupDebugMessenger() {
    if (!m_validationEnabled) {
        return;
    }
    VkDebugUtilsMessengerCreateInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = DebugCallback;
    VK_CHECK(vkCreateDebugUtilsMessengerEXT(m_instance, &info, nullptr, &m_debugMessenger));
}

// 2. Surface: the "presentable area" of the window. D3D12's DXGI swap chain binds directly to an HWND; Vulkan creates this separately
void Context::CreateSurface() {
    VK_CHECK(glfwCreateWindowSurface(m_instance, m_window->Native(), nullptr, &m_surface));
    LOG_INFO("VkSurfaceKHR created");
}

// ===========================================================================
// 3. Pick a physical device + create the logical device
//    Counterpart to the EnumAdapters1 loop + D3D12CreateDevice in D3D12
// ===========================================================================
void Context::PickPhysicalDevice() {
    uint32_t count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(m_instance, &count, nullptr));
    if (count == 0) {
        throw std::runtime_error("No Vulkan device on this machine");
    }
    std::vector<VkPhysicalDevice> devices(count);
    VK_CHECK(vkEnumeratePhysicalDevices(m_instance, &count, devices.data()));

    uint32_t family = 0;
    for (VkPhysicalDevice device : devices) {
        if (FindGraphicsQueueFamily(device, family)) {
            m_physicalDevice = device;
            m_graphicsQueueFamily = family;
            break;
        }
    }
    if (m_physicalDevice == VK_NULL_HANDLE) {
        throw std::runtime_error("No device supports both a graphics queue and window presentation");
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
    LOG_INFO("Selected GPU: %s (Vulkan %u.%u.%u)", props.deviceName,
             VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
             VK_VERSION_PATCH(props.apiVersion));
}

bool Context::FindGraphicsQueueFamily(VkPhysicalDevice device, uint32_t& familyIndex) const {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());

    for (uint32_t i = 0; i < count; ++i) {
        const bool canDraw = (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        VkBool32 canPresent = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_surface, &canPresent);
        if (canDraw && canPresent) {
            familyIndex = i;
            return true;
        }
    }
    return false;
}

void Context::CreateLogicalDevice() {
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = m_graphicsQueueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    const char* deviceExtensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};

    VkPhysicalDeviceFeatures features{}; // no features requested this time

    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = deviceExtensions;
    info.pEnabledFeatures = &features;

    VK_CHECK(vkCreateDevice(m_physicalDevice, &info, nullptr, &m_device));
    volkLoadDevice(m_device); // load the device-level function pointers

    vkGetDeviceQueue(m_device, m_graphicsQueueFamily, 0, &m_graphicsQueue);
    m_presentQueue = m_graphicsQueue; // in this example the graphics queue also serves as the present queue
}

// ===========================================================================
// 4. Swap chain: a row of presentable images. In D3D12 DXGI manages it for you; in Vulkan you do it all yourself
// ===========================================================================
void Context::CreateSwapChain() {
    VkSurfaceCapabilitiesKHR caps{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &caps));

    // 4.1 Format: deliberately prefer a "non-sRGB" format.
    //     An sRGB swap chain encodes the shader's linear output once more: the same 0.06 clear color
    //     becomes about 0.25 on screen, which would not match D3D12 (UNORM). While learning, keep the two APIs visually identical.
    uint32_t formatCount = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &formatCount, nullptr));
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &formatCount, formats.data()));

    VkSurfaceFormatKHR chosenFormat = formats[0];
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosenFormat = f;
            break;
        }
    }

    // 4.2 Size and present mode. FIFO is the only one guaranteed to be supported (equals vsync, no tearing)
    m_swapchainFormat = chosenFormat.format;
    m_swapchainExtent = caps.currentExtent;
    if (m_swapchainExtent.width == UINT32_MAX) { // some platforms let the application choose the size
        m_swapchainExtent.width = static_cast<uint32_t>(m_window->Width());
        m_swapchainExtent.height = static_cast<uint32_t>(m_window->Height());
    }

    uint32_t imageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount) {
        imageCount = caps.maxImageCount;
    }

    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = m_surface;
    info.minImageCount = imageCount;
    info.imageFormat = m_swapchainFormat;
    info.imageColorSpace = chosenFormat.colorSpace;
    info.imageExtent = m_swapchainExtent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    info.oldSwapchain = VK_NULL_HANDLE;

    // Note: on some AMD driver + validation layer combinations this reports a warning like "pCreateInfo->flags has
    // VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)", even though the flags actually passed are 0
    // (flags is never assigned above). It is a false positive and does not affect execution.
    VK_CHECK(vkCreateSwapchainKHR(m_device, &info, nullptr, &m_swapchain));

    VK_CHECK(vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, nullptr));
    m_swapchainImages.resize(imageCount);
    VK_CHECK(vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, m_swapchainImages.data()));
    LOG_INFO("Swap chain: %ux%u, %u images", m_swapchainExtent.width, m_swapchainExtent.height, imageCount);
}

void Context::CreateImageViews() {
    m_swapchainImageViews.resize(m_swapchainImages.size());
    for (size_t i = 0; i < m_swapchainImages.size(); ++i) {
        VkImageViewCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        info.image = m_swapchainImages[i];
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = m_swapchainFormat;
        info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        info.subresourceRange.baseMipLevel = 0;
        info.subresourceRange.levelCount = 1;
        info.subresourceRange.baseArrayLayer = 0;
        info.subresourceRange.layerCount = 1;
        VK_CHECK(vkCreateImageView(m_device, &info, nullptr, &m_swapchainImageViews[i]));
    }
}

// ===========================================================================
// 5. RenderPass: D3D12 has no direct counterpart (it writes attachment state into PSOs and barriers);
//    Vulkan uses it to describe "how this render pass writes attachments and what layout they are in on entry/exit"
// ===========================================================================
void Context::CreateRenderPass() {
    VkAttachmentDescription color{};
    color.format = m_swapchainFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // clear on entry
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // keep the result for the screen
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;      // contents need not be preserved
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;  // ready for presentation on exit

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    // Explicit dependency: let the render pass insert the "present -> render" layout transition for us
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = 0;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    info.attachmentCount = 1;
    info.pAttachments = &color;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    info.dependencyCount = 1;
    info.pDependencies = &dependency;

    VK_CHECK(vkCreateRenderPass(m_device, &info, nullptr, &m_renderPass));
}

void Context::CreateFramebuffers() {
    m_framebuffers.resize(m_swapchainImageViews.size());
    for (size_t i = 0; i < m_swapchainImageViews.size(); ++i) {
        VkImageView attachments[] = {m_swapchainImageViews[i]};
        VkFramebufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        info.renderPass = m_renderPass;
        info.attachmentCount = 1;
        info.pAttachments = attachments;
        info.width = m_swapchainExtent.width;
        info.height = m_swapchainExtent.height;
        info.layers = 1;
        VK_CHECK(vkCreateFramebuffer(m_device, &info, nullptr, &m_framebuffers[i]));
    }
}

// 6. Command buffers: Vulkan makes you create a pool and allocate them yourself; D3D12 uses a similar allocator model.
//    Note "one per frame": once submitted, a command buffer is pending and cannot be reset until its fence signals,
//    so the count must match "frames in flight" rather than sharing one buffer for everything.
void Context::CreateCommandBuffers() {
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; // allow resetting every frame
    poolInfo.queueFamilyIndex = m_graphicsQueueFamily;
    VK_CHECK(vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool));

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_commandPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = common::kFramesInFlight;
    VK_CHECK(vkAllocateCommandBuffers(m_device, &allocInfo, m_commandBuffers.data()));
}

// 7. Synchronization: semaphores order stages inside the GPU; fences make the CPU wait for the GPU.
//    imageAvailable is allocated per "frame in flight"; renderFinished must be allocated per "swap chain image" —
//    presentation is asynchronous, and a semaphore cannot be reused until presentation is truly done with it,
//    so each image gets its own.
void Context::CreateSyncObjects() {
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // starts out "completed", so the first frame does not wait for nothing

    m_renderFinished.resize(m_swapchainImages.size(), VK_NULL_HANDLE);
    for (uint32_t i = 0; i < common::kFramesInFlight; ++i) {
        VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_imageAvailable[i]));
        VK_CHECK(vkCreateFence(m_device, &fenceInfo, nullptr, &m_inFlightFences[i]));
    }
    for (VkSemaphore& semaphore : m_renderFinished) {
        VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &semaphore));
    }
    m_imagesInFlight.assign(m_swapchainImages.size(), VK_NULL_HANDLE);
}

// ===========================================================================
// Per frame: wait on fence -> acquire image -> (demo records commands) -> submit/present
// ===========================================================================
Frame Context::BeginFrame() {
    Frame frame;
    frame.frameIndex = m_currentFrame;
    VkCommandBuffer cmd = m_commandBuffers[frame.frameIndex];

    // Wait on the fence of the previous frame in this slot; once it signals, its command buffer and semaphore are reusable
    VK_CHECK(vkWaitForFences(m_device, 1, &m_inFlightFences[frame.frameIndex], VK_TRUE, UINT64_MAX));

    uint32_t imageIndex = 0;
    const VkResult acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                                   m_imageAvailable[frame.frameIndex],
                                                   VK_NULL_HANDLE, &imageIndex);
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        return frame; // cmd stays NULL so the caller skips this frame; should not happen with a fixed-size window
    }
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
        Check(acquire, "vkAcquireNextImageKHR");
    }

    // The same image may still be in use by an earlier frame; wait for it
    if (m_imagesInFlight[imageIndex] != VK_NULL_HANDLE) {
        VK_CHECK(vkWaitForFences(m_device, 1, &m_imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX));
    }
    m_imagesInFlight[imageIndex] = m_inFlightFences[frame.frameIndex];

    VK_CHECK(vkResetFences(m_device, 1, &m_inFlightFences[frame.frameIndex]));
    VK_CHECK(vkResetCommandBuffer(cmd, 0));

    frame.imageIndex = imageIndex;
    frame.cmd = cmd;
    return frame;
}

void Context::EndFrame(const Frame& frame) {
    // Submit: wait for "image available" before writing the color attachment, then signal "render finished"
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphore waitSemaphore = m_imageAvailable[frame.frameIndex];
    VkSemaphore signalSemaphore = m_renderFinished[frame.imageIndex]; // indexed by image, cannot be by frame

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &waitSemaphore;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &frame.cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &signalSemaphore;
    VK_CHECK(vkQueueSubmit(m_graphicsQueue, 1, &submit, m_inFlightFences[frame.frameIndex]));

    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &signalSemaphore;
    present.swapchainCount = 1;
    present.pSwapchains = &m_swapchain;
    present.pImageIndices = &frame.imageIndex;

    const VkResult presentResult = vkQueuePresentKHR(m_presentQueue, &present);
    if (presentResult != VK_SUCCESS && presentResult != VK_SUBOPTIMAL_KHR &&
        presentResult != VK_ERROR_OUT_OF_DATE_KHR) {
        Check(presentResult, "vkQueuePresentKHR");
    }

    m_currentFrame = (m_currentFrame + 1) % common::kFramesInFlight;
}

void Context::WaitIdle() {
    if (m_device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(m_device);
    }
}

void Context::Shutdown() {
    if (m_device == VK_NULL_HANDLE && m_instance == VK_NULL_HANDLE) {
        return; // already released (calling it once from main and again from the destructor is safe)
    }
    if (m_device != VK_NULL_HANDLE) {
        for (uint32_t i = 0; i < common::kFramesInFlight; ++i) {
            if (m_imageAvailable[i]) vkDestroySemaphore(m_device, m_imageAvailable[i], nullptr);
            if (m_inFlightFences[i]) vkDestroyFence(m_device, m_inFlightFences[i], nullptr);
        }
        for (VkSemaphore semaphore : m_renderFinished) {
            if (semaphore) vkDestroySemaphore(m_device, semaphore, nullptr);
        }
        if (m_commandPool) vkDestroyCommandPool(m_device, m_commandPool, nullptr);
        for (VkFramebuffer fb : m_framebuffers) vkDestroyFramebuffer(m_device, fb, nullptr);
        if (m_renderPass) vkDestroyRenderPass(m_device, m_renderPass, nullptr);
        for (VkImageView view : m_swapchainImageViews) vkDestroyImageView(m_device, view, nullptr);
        if (m_swapchain) vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
        vkDestroyDevice(m_device, nullptr);
        m_device = VK_NULL_HANDLE;
    }

    if (m_surface) vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
    if (m_debugMessenger) {
        vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugMessenger, nullptr);
    }
    if (m_instance) vkDestroyInstance(m_instance, nullptr);

    m_instance = VK_NULL_HANDLE;
    m_debugMessenger = VK_NULL_HANDLE;
    m_surface = VK_NULL_HANDLE;
    m_swapchain = VK_NULL_HANDLE;
    m_renderPass = VK_NULL_HANDLE;
    m_commandPool = VK_NULL_HANDLE;
    m_imageAvailable.fill(VK_NULL_HANDLE);
    m_inFlightFences.fill(VK_NULL_HANDLE);
    m_renderFinished.clear();
    m_swapchainImageViews.clear();
    m_swapchainImages.clear();
    m_framebuffers.clear();
    m_imagesInFlight.clear();
    LOG_INFO("Vulkan resources released");
}

} // namespace vk