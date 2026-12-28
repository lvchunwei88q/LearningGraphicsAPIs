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

// How many times BeginFrame retries vkAcquireNextImageKHR (rebuilding through the Resize core each
// time) when the driver keeps answering VK_ERROR_OUT_OF_DATE_KHR. Bounded so a broken or minimized
// surface can never trap the frame loop; after that the frame is skipped (cmd == VK_NULL_HANDLE).
constexpr uint32_t kOutOfDateRetryLimit = 3;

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
    m_swapchain = CreateSwapChain(VK_NULL_HANDLE, nullptr);
    FetchSwapChainImages();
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
// Creates the swap chain and returns its handle WITHOUT storing it in m_swapchain: Init() adopts
// it directly, while RebuildSwapChain() keeps the old handle alive (oldSwapchain handover) until
// the views/framebuffers/semaphores that wrap the old chain have been released.
VkSwapchainKHR Context::CreateSwapChain(VkSwapchainKHR oldSwapchain,
                                        const VkExtent2D* requestedExtent) {
    VkSurfaceCapabilitiesKHR caps{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &caps));

    // 4.1 Format: deliberately prefer a "non-sRGB" format.
    //     An sRGB swap chain encodes the shader's linear output once more: the same 0.06 clear color
    //     becomes about 0.25 on screen, which would not match D3D12 (UNORM). While learning, keep the two APIs visually identical.
    //     On resize the surface format list is queried again; the same preferred entry is chosen, so
    //     m_swapchainFormat stays the same and the existing render pass remains format-compatible.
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
    VkExtent2D extent{};
    if (requestedExtent != nullptr) {
        // Explicit resize target (demo.Resize() for WM_SIZE / the scripted --resize-test). It is
        // clamped into the surface's supported range below. When the user drags the window the
        // requested size already equals caps.currentExtent; a scripted test may request a size
        // before the OS window itself follows.
        extent = *requestedExtent;
    } else {
        extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) { // some platforms let the application choose the size
            extent.width = static_cast<uint32_t>(m_window->Width());
            extent.height = static_cast<uint32_t>(m_window->Height());
        }
    }
    // VUID-VkSwapchainCreateInfoKHR-imageExtent-01274: extent must lie within
    // [minImageExtent, maxImageExtent]. Only apply the upper bound when the surface reports one.
    if (extent.width < caps.minImageExtent.width) extent.width = caps.minImageExtent.width;
    if (extent.height < caps.minImageExtent.height) extent.height = caps.minImageExtent.height;
    if (caps.maxImageExtent.width > 0 && extent.width > caps.maxImageExtent.width) {
        extent.width = caps.maxImageExtent.width;
    }
    if (caps.maxImageExtent.height > 0 && extent.height > caps.maxImageExtent.height) {
        extent.height = caps.maxImageExtent.height;
    }
    m_swapchainExtent = extent;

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
    // TRANSFER_SRC_BIT is required so the back buffer can be copied to a staging buffer for --screenshot.
    // It does not change rendering; it only adds permission to read the image with a transfer operation.
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    // oldSwapchain handover: during a rebuild the old swap chain is passed here and retired by a
    // successful create, letting the driver reuse its presentation resources. The caller destroys
    // the old VkSwapchainKHR (and the views/framebuffers/semaphores wrapping it) afterwards.
    info.oldSwapchain = oldSwapchain;

    // Note: on some AMD driver + validation layer combinations this reports a warning like "pCreateInfo->flags has
    // VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)", even though the flags actually passed are 0
    // (flags is never assigned above). It is a false positive and does not affect execution.
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VK_CHECK(vkCreateSwapchainKHR(m_device, &info, nullptr, &swapchain));

    // Remember the window client size this swap chain was created for: the OUT_OF_DATE/SUBOPTIMAL
    // recovery path compares against it to decide whether the window itself changed size.
    if (m_window != nullptr) {
        m_swapchainWindowWidth = m_window->Width();
        m_swapchainWindowHeight = m_window->Height();
    }
    return swapchain;
}

void Context::FetchSwapChainImages() {
    uint32_t imageCount = 0;
    VK_CHECK(vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, nullptr));
    m_swapchainImages.resize(imageCount);
    VK_CHECK(vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, m_swapchainImages.data()));
    m_swapchainImages.resize(imageCount);
    LOG_INFO("Swap chain: %ux%u, %u images", m_swapchainExtent.width, m_swapchainExtent.height, imageCount);
}

// ===========================================================================
// Window resize — counterpart of d3d12::Context::Resize / IDXGISwapChain::ResizeBuffers
// ===========================================================================
bool Context::Resize(std::uint32_t width, std::uint32_t height) {
    // Zero-size (minimized) and same-size requests return BEFORE WaitIdle: minimizing must not
    // stall on the GPU (and on some drivers a minimized surface keeps acquiring OUT_OF_DATE), and
    // an unchanged size has nothing to rebuild.
    if (width == 0 || height == 0) {
        LOG_INFO("[resize] zero-size request %ux%u (minimized) -> skip swap chain rebuild; keeping %ux%u",
                 width, height, m_swapchainExtent.width, m_swapchainExtent.height);
        return false;
    }
    if (width == m_swapchainExtent.width && height == m_swapchainExtent.height) {
        LOG_INFO("[resize] request %ux%u equals current size -> nothing to rebuild", width, height);
        return false;
    }
    return RebuildSwapChain(width, height);
}

// The single rebuild core shared by public Resize() and the OUT_OF_DATE/SUBOPTIMAL recovery path.
// Preconditions: width > 0 and height > 0.
bool Context::RebuildSwapChain(std::uint32_t width, std::uint32_t height) {
    // 1) GPU idle: no command buffer or presentation operation may still reference the old swap
    //    chain images, views, framebuffers or semaphores. D3D12 does the same with WaitForGpu();
    //    skipping it would be a use-after-free and would fail ResizeBuffers with
    //    DXGI_ERROR_INVALID_CALL.
    WaitIdle();

    // 2) Drop the lazily allocated capture resources: the staging buffer was sized for the old
    //    extent and m_captureDone has one semaphore per old swap chain image. The next captured
    //    frame re-creates them for the new extent (EnsureCaptureResources).
    DestroyCaptureResources();

    // 3) Create the new swap chain with oldSwapchain handover WHILE the old chain and everything
    //    wrapping it (context image views, framebuffers, renderFinished semaphores) are still alive.
    const VkSwapchainKHR oldSwapchain = m_swapchain;
    const VkExtent2D requestedExtent{width, height};
    const VkSwapchainKHR newSwapchain = CreateSwapChain(oldSwapchain, &requestedExtent);

    // 4) Only AFTER the new swap chain exists, release the objects that wrapped the old one.
    //    A VkImageView created from a swap chain image must not outlive its VkSwapchainKHR, so the
    //    order is: new swap chain -> old framebuffers -> old image views -> old semaphores ->
    //    old swap chain.
    for (VkFramebuffer framebuffer : m_framebuffers) {
        if (framebuffer) vkDestroyFramebuffer(m_device, framebuffer, nullptr);
    }
    m_framebuffers.clear();
    for (VkImageView view : m_swapchainImageViews) {
        if (view) vkDestroyImageView(m_device, view, nullptr);
    }
    m_swapchainImageViews.clear();
    // "Render finished" semaphores are per swap chain image: the new chain may have a different
    // image count, so they are destroyed and re-created for the new images below.
    for (VkSemaphore semaphore : m_renderFinished) {
        if (semaphore) vkDestroySemaphore(m_device, semaphore, nullptr);
    }
    m_renderFinished.clear();
    m_imagesInFlight.clear();

    // 5) Retire the old swap chain (retired by the successful vkCreateSwapchainKHR above and now
    //    unreferenced).
    if (oldSwapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(m_device, oldSwapchain, nullptr);
    }

    // 6) Adopt the new swap chain and fetch its images (the count may differ from the old chain's).
    m_swapchain = newSwapchain;
    m_swapchainOutOfDate = false;
    FetchSwapChainImages();

    // 7) Recreate what owns pixels at the new extent: image views, framebuffers, per-image
    //    semaphores and the images-in-flight table. The render pass only encodes attachment
    //    formats/sample counts/load-store ops/layouts (no pixel extent), so it stays; command
    //    pool/buffers, imageAvailable semaphores, in-flight fences and every pipeline / pipeline
    //    layout / vertex+index buffer are size-independent and stay too.
    CreateImageViews();
    CreateFramebuffers();

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    m_renderFinished.resize(m_swapchainImages.size(), VK_NULL_HANDLE);
    for (VkSemaphore& semaphore : m_renderFinished) {
        VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &semaphore));
    }
    m_imagesInFlight.assign(m_swapchainImages.size(), VK_NULL_HANDLE);

    LOG_INFO("[resize] swap chain rebuilt: %ux%u (%u images, oldSwapchain handover), image views + framebuffers recreated; render pass, pipelines, pipeline layout and command buffers kept (size-independent)",
             m_swapchainExtent.width, m_swapchainExtent.height,
             static_cast<uint32_t>(m_swapchainImages.size()));
    return true;
}

bool Context::RecoverSwapChainFromOutOfDate(const char* reason) {
    // VK_ERROR_OUT_OF_DATE_KHR / VK_SUBOPTIMAL_KHR recovery: the driver says the swap chain no
    // longer matches the surface. Rebuild through the SAME RebuildSwapChain() core that public
    // Resize() uses (no second ad-hoc path). Target extent: follow the window if its client size
    // changed since the swap chain was created; otherwise rebuild at the current extent (same-size
    // rebuild is allowed here because OUT_OF_DATE/SUBOPTIMAL can happen without a size change:
    // monitor move, DPI change, driver reset).
    VkExtent2D desired = m_swapchainExtent;
    if (m_window != nullptr && m_window->Width() > 0 && m_window->Height() > 0) {
        const int windowWidth = m_window->Width();
        const int windowHeight = m_window->Height();
        if (windowWidth != m_swapchainWindowWidth || windowHeight != m_swapchainWindowHeight) {
            desired.width = static_cast<std::uint32_t>(windowWidth);
            desired.height = static_cast<std::uint32_t>(windowHeight);
        }
    }
    if (desired.width == 0 || desired.height == 0) {
        return false; // cannot create a zero-size swap chain; keep the old one and skip this frame
    }
    LOG_INFO("[resize] %s -> rebuild via the same Resize/RebuildSwapChain path (%ux%u -> %ux%u)",
             reason, m_swapchainExtent.width, m_swapchainExtent.height, desired.width,
             desired.height);
    RebuildSwapChain(desired.width, desired.height);
    return true;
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

    // Deferred OUT_OF_DATE/SUBOPTIMAL recovery: the previous frame's acquire or present asked for
    // a rebuild. Do it BEFORE touching the swap chain again, through the same core as Resize().
    // (D3D12 has no out-of-date acquire; its equivalent is ResizeBuffers/WaitForGpu in
    // Context::Resize. If the window is minimized the rebuild is refused and this frame is skipped.)
    if (m_swapchainOutOfDate) {
        if (!RecoverSwapChainFromOutOfDate(
                "deferred OUT_OF_DATE/SUBOPTIMAL from the previous frame")) {
            return frame; // cmd stays NULL: caller skips this frame
        }
    }

    // Wait on the fence of the previous frame in this slot; once it signals, its command buffer and semaphore are reusable
    VK_CHECK(vkWaitForFences(m_device, 1, &m_inFlightFences[frame.frameIndex], VK_TRUE, UINT64_MAX));

    uint32_t imageIndex = 0;
    VkResult acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                             m_imageAvailable[frame.frameIndex],
                                             VK_NULL_HANDLE, &imageIndex);
    // VK_ERROR_OUT_OF_DATE_KHR: NO image was acquired (DXGI has no such acquire code; its nearest
    // analogue is Present/Resize reporting a stale swap chain). Rebuild immediately through the
    // same Resize/RebuildSwapChain path for the current window size and retry the acquire on the
    // new swap chain. Bounded by kOutOfDateRetryLimit so a broken or minimized surface can never
    // spin forever; if it is still out of date afterwards the frame is skipped (cmd NULL).
    for (uint32_t attempt = 0;
         acquire == VK_ERROR_OUT_OF_DATE_KHR && attempt < kOutOfDateRetryLimit; ++attempt) {
        if (!RecoverSwapChainFromOutOfDate(
                "vkAcquireNextImageKHR returned VK_ERROR_OUT_OF_DATE_KHR")) {
            return frame; // cmd stays NULL: minimized, caller skips this frame
        }
        imageIndex = 0;
        acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                        m_imageAvailable[frame.frameIndex], VK_NULL_HANDLE,
                                        &imageIndex);
    }
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        return frame; // still out of date after bounded retries: skip this frame (cmd stays NULL)
    }
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
        Check(acquire, "vkAcquireNextImageKHR");
    }
    if (acquire == VK_SUBOPTIMAL_KHR) {
        // The image is usable, but the swap chain no longer matches the surface. Present this
        // frame normally, then rebuild through the same Resize/RebuildSwapChain path at the start
        // of the next BeginFrame (rebuilding here would invalidate the just-acquired image).
        LOG_INFO("[resize] vkAcquireNextImageKHR returned VK_SUBOPTIMAL_KHR -> rebuild via the same Resize/RebuildSwapChain path on the next frame");
        m_swapchainOutOfDate = true;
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

// ---------------------------------------------------------------------------
// Frame capture: copy the just-rendered swap chain image into a host-visible staging buffer.
// D3D12's equivalent uses a COPY_SOURCE barrier + CopyTextureRegion into a READBACK buffer;
// in Vulkan the same idea is a layout transition to TRANSFER_SRC_OPTIMAL + vkCmdCopyImageToBuffer.
// ---------------------------------------------------------------------------
uint32_t Context::FindMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const {
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memoryProperties);
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i) {
        if ((typeFilter & (1u << i)) != 0 &&
            (memoryProperties.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    throw std::runtime_error("Vulkan: no memory type satisfies the requested capture buffer properties");
}

void Context::EnsureCaptureResources() {
    if (m_captureBuffer != VK_NULL_HANDLE) {
        return; // already allocated; reused for every captured frame
    }

    m_captureWidth = m_swapchainExtent.width;
    m_captureHeight = m_swapchainExtent.height;
    m_captureBufferSize = static_cast<VkDeviceSize>(m_captureWidth) * m_captureHeight * 4;

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = m_captureBufferSize;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; // GPU writes the image copy here
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(m_device, &bufferInfo, nullptr, &m_captureBuffer));

    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(m_device, m_captureBuffer, &requirements);
    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex = FindMemoryType(
        requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(m_device, &allocInfo, nullptr, &m_captureMemory));
    VK_CHECK(vkBindBufferMemory(m_device, m_captureBuffer, m_captureMemory, 0));

    // A dedicated primary command buffer for the copy (allocated from the existing pool; freed in Shutdown).
    VkCommandBufferAllocateInfo cmdAlloc{};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = m_commandPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(m_device, &cmdAlloc, &m_captureCmd));

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_captureStart));
    // One "capture done" semaphore per swap chain image: each is only re-signaled after that image
    // has been acquired again, i.e. after the presentation engine has consumed it.
    m_captureDone.resize(m_swapchainImages.size(), VK_NULL_HANDLE);
    for (VkSemaphore& semaphore : m_captureDone) {
        VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &semaphore));
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VK_CHECK(vkCreateFence(m_device, &fenceInfo, nullptr, &m_captureFence));
}

void Context::RecordCaptureCommands(const Frame& frame) {
    VK_CHECK(vkResetCommandBuffer(m_captureCmd, 0));
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(m_captureCmd, &beginInfo));

    // The render pass left the image in PRESENT_SRC_KHR; copy requires TRANSFER_SRC_OPTIMAL.
    VkImageMemoryBarrier toTransfer{};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = m_swapchainImages[frame.imageIndex];
    toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    toTransfer.subresourceRange.baseMipLevel = 0;
    toTransfer.subresourceRange.levelCount = 1;
    toTransfer.subresourceRange.baseArrayLayer = 0;
    toTransfer.subresourceRange.layerCount = 1;
    toTransfer.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(m_captureCmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &toTransfer);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;   // 0 = tightly packed rows (width * 4 bytes)
    region.bufferImageHeight = 0; // 0 = tightly packed rows
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {m_captureWidth, m_captureHeight, 1};
    vkCmdCopyImageToBuffer(m_captureCmd, m_swapchainImages[frame.imageIndex],
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_captureBuffer, 1, &region);

    // Return the image to PRESENT_SRC_KHR so vkQueuePresentKHR sees the layout it expects.
    VkImageMemoryBarrier toPresent = toTransfer;
    toPresent.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    toPresent.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toPresent.dstAccessMask = 0;
    vkCmdPipelineBarrier(m_captureCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &toPresent);

    VK_CHECK(vkEndCommandBuffer(m_captureCmd));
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

void Context::DestroyCaptureResources() {
    // Idempotent: Safe to call when nothing was ever captured (all handles are VK_NULL_HANDLE).
    if (m_device != VK_NULL_HANDLE) {
        // The copy command buffer belongs to m_commandPool, so free it while the pool is alive.
        if (m_captureCmd) {
            vkFreeCommandBuffers(m_device, m_commandPool, 1, &m_captureCmd);
            m_captureCmd = VK_NULL_HANDLE;
        }
        if (m_captureBuffer) {
            vkDestroyBuffer(m_device, m_captureBuffer, nullptr);
            m_captureBuffer = VK_NULL_HANDLE;
        }
        if (m_captureMemory) {
            vkFreeMemory(m_device, m_captureMemory, nullptr);
            m_captureMemory = VK_NULL_HANDLE;
        }
        if (m_captureStart) {
            vkDestroySemaphore(m_device, m_captureStart, nullptr);
            m_captureStart = VK_NULL_HANDLE;
        }
        for (VkSemaphore semaphore : m_captureDone) {
            if (semaphore) vkDestroySemaphore(m_device, semaphore, nullptr);
        }
        if (m_captureFence) {
            vkDestroyFence(m_device, m_captureFence, nullptr);
            m_captureFence = VK_NULL_HANDLE;
        }
    }
    m_captureDone.clear();
    m_captureBufferSize = 0;
    m_captureWidth = 0;
    m_captureHeight = 0;
    m_capturedRgba.clear();
    m_hasCapture = false;
    m_captureRequested = false;
}

void Context::EndFrame(const Frame& frame) {
    if (m_captureRequested) {
        EnsureCaptureResources();
        RecordCaptureCommands(frame);
    }

    // Submit: wait for "image available" before writing the color attachment, then signal "render finished".
    // In capture mode the submit signals m_captureStart instead; the capture submit waits on it and
    // signals m_captureDone, which Present waits on. This keeps the chain imageAvailable -> render -> copy -> present
    // with every semaphore having exactly one signal and one wait (the valid binary-semaphore pattern).
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphore waitSemaphore = m_imageAvailable[frame.frameIndex];
    VkSemaphore signalSemaphore = m_captureRequested ? m_captureStart : m_renderFinished[frame.imageIndex];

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

    VkSemaphore presentWaitSemaphore = signalSemaphore;
    if (m_captureRequested) {
        // Per-image semaphore that Present waits on; the capture submit signals it after the copy.
        VkSemaphore captureDone = m_captureDone[frame.imageIndex];
        // The copy command buffer must not start before the render pass has finished: wait on m_captureStart.
        VkPipelineStageFlags captureWaitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo captureSubmit{};
        captureSubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        captureSubmit.waitSemaphoreCount = 1;
        captureSubmit.pWaitSemaphores = &m_captureStart;
        captureSubmit.pWaitDstStageMask = &captureWaitStage;
        captureSubmit.commandBufferCount = 1;
        captureSubmit.pCommandBuffers = &m_captureCmd;
        captureSubmit.signalSemaphoreCount = 1;
        captureSubmit.pSignalSemaphores = &captureDone;
        VK_CHECK(vkQueueSubmit(m_graphicsQueue, 1, &captureSubmit, m_captureFence));
        presentWaitSemaphore = captureDone;
    }

    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &presentWaitSemaphore;
    present.swapchainCount = 1;
    present.pSwapchains = &m_swapchain;
    present.pImageIndices = &frame.imageIndex;

    const VkResult presentResult = vkQueuePresentKHR(m_presentQueue, &present);
    if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR) {
        // Neither is fatal: the frame was handed to the presentation engine, but the swap chain
        // is stale (D3D12 counterpart: a failed Present / ResizeBuffers returning
        // DXGI_ERROR_INVALID_CALL, except here it is expected and recoverable). Schedule a rebuild
        // through the same Resize/RebuildSwapChain path at the start of the next BeginFrame.
        LOG_INFO("[resize] vkQueuePresentKHR returned %s -> rebuild via the same Resize/RebuildSwapChain path on the next frame",
                 presentResult == VK_ERROR_OUT_OF_DATE_KHR ? "VK_ERROR_OUT_OF_DATE_KHR"
                                                           : "VK_SUBOPTIMAL_KHR");
        m_swapchainOutOfDate = true;
    } else if (presentResult != VK_SUCCESS) {
        Check(presentResult, "vkQueuePresentKHR");
    }

    if (m_captureRequested) {
        // Wait for the copy to finish, then read the staging buffer linearly (host-coherent memory).
        VK_CHECK(vkWaitForFences(m_device, 1, &m_captureFence, VK_TRUE, UINT64_MAX));

        void* mapped = nullptr;
        VK_CHECK(vkMapMemory(m_device, m_captureMemory, 0, VK_WHOLE_SIZE, 0, &mapped));
        const auto* source = static_cast<const std::uint8_t*>(mapped);
        const std::size_t pixelCount = static_cast<std::size_t>(m_captureWidth) * m_captureHeight;
        m_capturedRgba.resize(pixelCount * 4);

        // The preferred swap chain format is B8G8R8A8_UNORM; our contract is RGBA8, so swap R and B.
        // The swap chain image stores row 0 at the top, so no vertical flip is needed (the demo's
        // negative-height viewport already compensates Vulkan's flipped Y clip space).
        const bool bgra = (m_swapchainFormat == VK_FORMAT_B8G8R8A8_UNORM ||
                           m_swapchainFormat == VK_FORMAT_B8G8R8A8_SRGB);
        for (std::size_t i = 0; i < pixelCount; ++i) {
            const std::uint8_t* p = source + i * 4;
            std::uint8_t* dst = m_capturedRgba.data() + i * 4;
            if (bgra) {
                dst[0] = p[2];
                dst[1] = p[1];
                dst[2] = p[0];
                dst[3] = p[3];
            } else {
                dst[0] = p[0];
                dst[1] = p[1];
                dst[2] = p[2];
                dst[3] = p[3];
            }
        }
        vkUnmapMemory(m_device, m_captureMemory);
        m_hasCapture = true;

        // Reset the fence for the next capture submit (not strictly needed until wait, but explicit).
        VK_CHECK(vkResetFences(m_device, 1, &m_captureFence));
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
        // Capture resources: the copy command buffer belongs to m_commandPool, so every capture
        // object is released before the pool itself is destroyed (same helper the resize rebuild uses).
        DestroyCaptureResources();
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
    m_swapchainOutOfDate = false;
    m_swapchainWindowWidth = 0;
    m_swapchainWindowHeight = 0;
    // The "Vulkan resources released" line is printed by common/DemoRunner.h right after this
    // function returns, so D3D12 and Vulkan produce the same startup -> "Rendered ... in total" ->
    // "<Backend> resources released" ending sequence.
}

} // namespace vk