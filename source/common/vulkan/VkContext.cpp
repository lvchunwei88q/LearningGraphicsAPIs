#include "VkContext.h"

#include "Log.h"
#include "VkCheck.h"

#include <cstring>
#include <stdexcept>

namespace vk {

namespace {

// 校验层回调：Debug 构建下每条「你用错了 API」的消息都从这里经过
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
    return VK_FALSE; // 返回 TRUE 会中止那个出错的调用；学习阶段返回 FALSE 让问题保持可观察
}

// 当驱动反复返回 VK_ERROR_OUT_OF_DATE_KHR 时，BeginFrame 重试 vkAcquireNextImageKHR 的次数上限
// （每次都走 Resize 核心重建）。有上限是为了让坏掉的或最小化的 surface 永远不会把帧循环卡死；
// 超过上限后跳过这一帧（cmd == VK_NULL_HANDLE）。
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

    // Vulkan 入口点不是链接到某个库上的；它们是在运行时从 vulkan-1.dll 逐个取出的函数指针，
    // volk 把这件事包成了一个调用。必须发生在任何 vk* 调用之前。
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
// 1. Instance：Vulkan 的「根对象」。应用信息、扩展和校验层都在这里声明。
//    对应 D3D12 里 CreateDXGIFactory2 + D3D12CreateDevice 合起来的作用
// ===========================================================================
void Context::CreateInstance() {
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LearningGraphicsAPIs";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "LearningGraphicsAPIs";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_2; // 负高度视口（Y 翻转）需要 1.1+，这里就用 1.2

    // GLFW 帮我们算好平台相关的扩展：VK_KHR_surface + VK_KHR_win32_surface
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
    // instance 一旦创建，就把所有 instance 级函数指针加载进 volk 的全局表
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

// 2. Surface：窗口的「可呈现区域」。D3D12 的 DXGI 交换链直接绑在 HWND 上；Vulkan 要单独创建它
void Context::CreateSurface() {
    VK_CHECK(glfwCreateWindowSurface(m_instance, m_window->Native(), nullptr, &m_surface));
    LOG_INFO("VkSurfaceKHR created");
}

// ===========================================================================
// 3. 挑物理设备 + 创建逻辑设备
//    对应 D3D12 里的 EnumAdapters1 循环 + D3D12CreateDevice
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

    VkPhysicalDeviceFeatures features{}; // 这次不请求任何特性

    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = deviceExtensions;
    info.pEnabledFeatures = &features;

    VK_CHECK(vkCreateDevice(m_physicalDevice, &info, nullptr, &m_device));
    volkLoadDevice(m_device); // 加载 device 级函数指针

    vkGetDeviceQueue(m_device, m_graphicsQueueFamily, 0, &m_graphicsQueue);
    m_presentQueue = m_graphicsQueue; // 这个例子里图形队列同时充当呈现队列
}

// ===========================================================================
// 4. 交换链：一排可呈现的图像。D3D12 里由 DXGI 替你管；Vulkan 里全得自己来
// ===========================================================================
// 创建交换链并返回它的句柄，但不存进 m_swapchain：Init() 直接接管它，而 RebuildSwapChain()
// 会让旧句柄保持存活（oldSwapchain 交接），直到包着旧链的视图/帧缓冲/信号量都被释放为止。
VkSwapchainKHR Context::CreateSwapChain(VkSwapchainKHR oldSwapchain,
                                        const VkExtent2D* requestedExtent) {
    VkSurfaceCapabilitiesKHR caps{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &caps));

    // 4.1 格式：故意优先选「非 sRGB」格式。
    //     sRGB 交换链会把着色器输出的线性值再编码一遍：同样的 0.06 清屏色在屏幕上会变成约 0.25，
    //     和 D3D12（UNORM）对不上。学习阶段让两个 API 在视觉上保持一致。
    //     缩放时会重新查询 surface 格式列表；仍然选中同一个优先项，所以 m_swapchainFormat 不变，
    //     现有的 render pass 也仍然格式兼容。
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

    // 4.2 尺寸和呈现模式。FIFO 是唯一保证被支持的（等于垂直同步，不撕裂）
    m_swapchainFormat = chosenFormat.format;
    VkExtent2D extent{};
    if (requestedExtent != nullptr) {
        // 显式指定的缩放目标（demo.Resize() 处理 WM_SIZE / 脚本化的 --resize-test 时用）。
        // 下面会把它夹到 surface 支持的范围内。用户拖动窗口时，请求的尺寸已经等于
        // caps.currentExtent；而脚本化测试可能在操作系统窗口还没跟上之前就请求某个尺寸。
        extent = *requestedExtent;
    } else {
        extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) { // 有些平台让应用自己选尺寸
            extent.width = static_cast<uint32_t>(m_window->Width());
            extent.height = static_cast<uint32_t>(m_window->Height());
        }
    }
    // VUID-VkSwapchainCreateInfoKHR-imageExtent-01274：extent 必须落在
    // [minImageExtent, maxImageExtent] 内。只有 surface 报告了上限时才用上限夹。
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
    // 需要 TRANSFER_SRC_BIT，后台缓冲才能在 --screenshot 时被拷贝到暂存缓冲。
    // 它不改变渲染；只是额外允许用传输操作读取这张图像。
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    // oldSwapchain 交接：重建期间把旧交换链传到这里，创建成功后它就被退役，驱动可以复用它的
    // 呈现资源。调用方随后销毁旧的 VkSwapchainKHR（以及包着它的视图/帧缓冲/信号量）。
    info.oldSwapchain = oldSwapchain;

    // 注意：在某些 AMD 驱动 + 校验层的组合上，这里会报诸如「pCreateInfo->flags has
    // VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)」的警告，尽管实际传入的 flags 是 0
    // （上面从没给 flags 赋值）。这是误报，不影响执行。
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VK_CHECK(vkCreateSwapchainKHR(m_device, &info, nullptr, &swapchain));

    // 记住这条交换链是为哪个窗口客户区尺寸创建的：OUT_OF_DATE/SUBOPTIMAL 的恢复路径
    // 会和它比较，用来判断窗口本身是否改了尺寸。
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
// 窗口缩放 —— 对应 d3d12::Context::Resize / IDXGISwapChain::ResizeBuffers
// ===========================================================================
bool Context::Resize(std::uint32_t width, std::uint32_t height) {
    // 零尺寸（最小化）和尺寸不变的请求在 WaitIdle 之前就返回：最小化绝不能卡在 GPU 上
    // （而且有些驱动上最小化的 surface 会一直返回 OUT_OF_DATE），尺寸没变也没什么可重建的。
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

// 公开的 Resize() 和 OUT_OF_DATE/SUBOPTIMAL 恢复路径共用的唯一重建核心。
// 前提条件：width > 0 且 height > 0。
bool Context::RebuildSwapChain(std::uint32_t width, std::uint32_t height) {
    // 1) GPU 空闲：任何命令缓冲或呈现操作都不能再引用旧的交换链图像、视图、帧缓冲或信号量。
    //    D3D12 用 WaitForGpu() 做同样的事；跳过它就是 use-after-free，而且会让 ResizeBuffers
    //    以 DXGI_ERROR_INVALID_CALL 失败。
    WaitIdle();

    // 2) 丢弃懒分配的捕获资源：暂存缓冲是按旧 extent 分配的，m_captureDone 则是每个旧交换链
    //    图像一个信号量。下一帧被捕获时会按新 extent 重新创建它们（EnsureCaptureResources）。
    DestroyCaptureResources();

    // 3) 在旧链和包着它的一切（context 的图像视图、帧缓冲、renderFinished 信号量）都还活着的时候，
    //    用 oldSwapchain 交接创建新交换链。
    const VkSwapchainKHR oldSwapchain = m_swapchain;
    const VkExtent2D requestedExtent{width, height};
    const VkSwapchainKHR newSwapchain = CreateSwapChain(oldSwapchain, &requestedExtent);

    // 4) 只有在新交换链创建好之后，才释放包着旧链的对象。
    //    由交换链图像创建的 VkImageView 不能比它的 VkSwapchainKHR 活得更久，所以顺序是：
    //    新交换链 -> 旧帧缓冲 -> 旧图像视图 -> 旧信号量 -> 旧交换链。
    for (VkFramebuffer framebuffer : m_framebuffers) {
        if (framebuffer) vkDestroyFramebuffer(m_device, framebuffer, nullptr);
    }
    m_framebuffers.clear();
    for (VkImageView view : m_swapchainImageViews) {
        if (view) vkDestroyImageView(m_device, view, nullptr);
    }
    m_swapchainImageViews.clear();
    // 「渲染完成」信号量是按交换链图像分配的：新链的图像数量可能不同，所以销毁它们并在下面
    // 为新的图像重新创建。
    for (VkSemaphore semaphore : m_renderFinished) {
        if (semaphore) vkDestroySemaphore(m_device, semaphore, nullptr);
    }
    m_renderFinished.clear();
    m_imagesInFlight.clear();

    // 5) 让旧交换链退役（上面的 vkCreateSwapchainKHR 成功后它已退役，现在已经没有引用）。
    if (oldSwapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(m_device, oldSwapchain, nullptr);
    }

    // 6) 接管新交换链并取出它的图像（数量可能和旧链不同）。
    m_swapchain = newSwapchain;
    m_swapchainOutOfDate = false;
    FetchSwapChainImages();

    // 7) 重建所有按新 extent 持有像素的东西：图像视图、帧缓冲、逐图像信号量和
    //    images-in-flight 表。render pass 只编码附件的格式/采样数/加载-存储操作/布局
    //    （不含像素尺寸），所以保留；命令池/命令缓冲、imageAvailable 信号量、在途 fence
    //    以及所有管线 / 管线布局 / 顶点+索引缓冲都与尺寸无关，也保留。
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
    // VK_ERROR_OUT_OF_DATE_KHR / VK_SUBOPTIMAL_KHR 恢复：驱动说交换链已经和 surface 对不上了。
    // 走和公开 Resize() 完全相同的 RebuildSwapChain() 核心重建（不另开第二条临时路径）。
    // 目标 extent：如果窗口客户区尺寸在交换链创建之后变了，就跟随窗口；否则按当前 extent 重建
    // （这里允许同尺寸重建，因为 OUT_OF_DATE/SUBOPTIMAL 可能在尺寸没变时发生：换显示器、
    // DPI 变化、驱动重置）。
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
        return false; // 零尺寸的交换链创建不了；保留旧的并跳过这一帧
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
// 5. RenderPass：D3D12 没有直接对应物（它把附件状态写进 PSO 和屏障里）；
//    Vulkan 用它描述「这个 render pass 如何写入附件，以及进出时附件处于什么布局」
// ===========================================================================
void Context::CreateRenderPass() {
    VkAttachmentDescription color{};
    color.format = m_swapchainFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // 进入时清除
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // 保留结果供屏幕显示
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;      // 不要求保留原有内容
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;  // 退出时已可供呈现

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    // 显式依赖：让 render pass 替我们插入「呈现 -> 渲染」的布局转换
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

// 6. 命令缓冲：Vulkan 让你自己创建池并分配它们；D3D12 用的是类似的分配器模型。
//    注意「每帧一个」：命令缓冲一旦提交就处于挂起状态，在它的 fence 发信号之前不能重置，
//    所以数量必须匹配「在途帧数」，而不是所有东西共用一个缓冲。
void Context::CreateCommandBuffers() {
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; // 允许每帧重置
    poolInfo.queueFamilyIndex = m_graphicsQueueFamily;
    VK_CHECK(vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool));

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_commandPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = common::kFramesInFlight;
    VK_CHECK(vkAllocateCommandBuffers(m_device, &allocInfo, m_commandBuffers.data()));
}

// 7. 同步：信号量在 GPU 内部给阶段排序；fence 让 CPU 等 GPU。
//    imageAvailable 按「在途帧」分配；renderFinished 必须按「交换链图像」分配——
//    呈现是异步的，信号量在呈现真正用完它之前不能复用，所以每张图像各有一个。
void Context::CreateSyncObjects() {
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // 初始就是「已完成」，第一帧不用白等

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
// 逐帧流程：等 fence -> 获取图像 ->（demo 录制命令）-> 提交/呈现
// ===========================================================================
Frame Context::BeginFrame() {
    Frame frame;
    frame.frameIndex = m_currentFrame;
    VkCommandBuffer cmd = m_commandBuffers[frame.frameIndex];

    // 延迟的 OUT_OF_DATE/SUBOPTIMAL 恢复：上一帧的获取或呈现要求重建。要在再次碰交换链之前
    // 就做，并且走和 Resize() 相同的核心。
    // （D3D12 没有过期的获取；它的等价物是 Context::Resize 里的 ResizeBuffers/WaitForGpu。
    // 如果窗口最小化了，重建会被拒绝，这一帧就跳过。）
    if (m_swapchainOutOfDate) {
        if (!RecoverSwapChainFromOutOfDate(
                "deferred OUT_OF_DATE/SUBOPTIMAL from the previous frame")) {
            return frame; // cmd 保持 NULL：调用方跳过这一帧
        }
    }

    // 等这个槽位上一帧的 fence；它一发信号，对应的命令缓冲和信号量就能复用了
    VK_CHECK(vkWaitForFences(m_device, 1, &m_inFlightFences[frame.frameIndex], VK_TRUE, UINT64_MAX));

    uint32_t imageIndex = 0;
    VkResult acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                             m_imageAvailable[frame.frameIndex],
                                             VK_NULL_HANDLE, &imageIndex);
    // VK_ERROR_OUT_OF_DATE_KHR：没有获取到任何图像（DXGI 没有这种获取返回码；它最接近的
    // 类比是 Present/ResizeBuffers 报告交换链已过期）。立刻走同一个 Resize/RebuildSwapChain
    // 路径按当前窗口尺寸重建，再在新交换链上重试获取。用 kOutOfDateRetryLimit 限制次数，
    // 这样坏掉的或最小化的 surface 永远不会空转；如果之后仍然过期就跳过这一帧（cmd 为 NULL）。
    for (uint32_t attempt = 0;
         acquire == VK_ERROR_OUT_OF_DATE_KHR && attempt < kOutOfDateRetryLimit; ++attempt) {
        if (!RecoverSwapChainFromOutOfDate(
                "vkAcquireNextImageKHR returned VK_ERROR_OUT_OF_DATE_KHR")) {
            return frame; // cmd 保持 NULL：已最小化，调用方跳过这一帧
        }
        imageIndex = 0;
        acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                        m_imageAvailable[frame.frameIndex], VK_NULL_HANDLE,
                                        &imageIndex);
    }
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        return frame; // 有限次重试后仍然过期：跳过这一帧（cmd 保持 NULL）
    }
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
        Check(acquire, "vkAcquireNextImageKHR");
    }
    if (acquire == VK_SUBOPTIMAL_KHR) {
        // 图像可用，但交换链已经和 surface 对不上了。正常呈现这一帧，然后在下一个
        // BeginFrame 开头走同一个 Resize/RebuildSwapChain 路径重建（在这里重建会让刚获取的
        // 图像失效）。
        LOG_INFO("[resize] vkAcquireNextImageKHR returned VK_SUBOPTIMAL_KHR -> rebuild via the same Resize/RebuildSwapChain path on the next frame");
        m_swapchainOutOfDate = true;
    }

    // 同一张图像可能还被更早的帧占着；等它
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
// 帧捕获：把刚渲染完的交换链图像拷贝到主机可见的暂存缓冲。
// D3D12 的等价做法是用 COPY_SOURCE 屏障 + CopyTextureRegion 拷到 READBACK 缓冲；
// Vulkan 里同样的思路是转换到 TRANSFER_SRC_OPTIMAL 布局 + vkCmdCopyImageToBuffer。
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
        return; // 已经分配过；每一帧捕获都复用它
    }

    m_captureWidth = m_swapchainExtent.width;
    m_captureHeight = m_swapchainExtent.height;
    m_captureBufferSize = static_cast<VkDeviceSize>(m_captureWidth) * m_captureHeight * 4;

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = m_captureBufferSize;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; // GPU 把图像拷贝写到这里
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

    // 为拷贝专门分配一个主命令缓冲（从已有的命令池里分配；在 Shutdown 里释放）。
    VkCommandBufferAllocateInfo cmdAlloc{};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = m_commandPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(m_device, &cmdAlloc, &m_captureCmd));

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_captureStart));
    // 每个交换链图像一个「捕获完成」信号量：只有在那张图像再次被获取之后（也就是呈现引擎
    // 已经用完它之后），这个信号量才会被重新发信号。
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

    // render pass 把图像留在了 PRESENT_SRC_KHR；拷贝需要 TRANSFER_SRC_OPTIMAL。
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
    region.bufferRowLength = 0;   // 0 = 行紧密排布（width * 4 字节）
    region.bufferImageHeight = 0; // 0 = 行紧密排布
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {m_captureWidth, m_captureHeight, 1};
    vkCmdCopyImageToBuffer(m_captureCmd, m_swapchainImages[frame.imageIndex],
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_captureBuffer, 1, &region);

    // 把图像还回 PRESENT_SRC_KHR，让 vkQueuePresentKHR 看到它期望的布局。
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
    // 幂等：从没捕获过东西时调用也安全（所有句柄都是 VK_NULL_HANDLE）。
    if (m_device != VK_NULL_HANDLE) {
        // 拷贝命令缓冲属于 m_commandPool，所以要在池还活着的时候释放它。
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

    // 提交：在写颜色附件之前等「图像可用」，然后发「渲染完成」信号。
    // 捕获模式下这次提交发的是 m_captureStart 信号；捕获提交等它、并发 m_captureDone 信号，
    // 由 Present 去等。这样链路是 imageAvailable -> 渲染 -> 拷贝 -> 呈现，
    // 每个信号量都恰好一次发信号、一次等待（合法的二值信号量模式）。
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
        // Present 等待的逐图像信号量；捕获提交在拷贝完成后给它发信号。
        VkSemaphore captureDone = m_captureDone[frame.imageIndex];
        // 拷贝命令缓冲不能在 render pass 完成之前开始：等 m_captureStart。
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
        // 两者都不是致命的：这一帧已交给呈现引擎，但交换链过期了（D3D12 的对应情况是
        // Present 失败 / ResizeBuffers 返回 DXGI_ERROR_INVALID_CALL，只不过在 Vulkan 里
        // 这是预期内且可恢复的）。安排在下一次 BeginFrame 开头走同一个 Resize/RebuildSwapChain
        // 路径重建。
        LOG_INFO("[resize] vkQueuePresentKHR returned %s -> rebuild via the same Resize/RebuildSwapChain path on the next frame",
                 presentResult == VK_ERROR_OUT_OF_DATE_KHR ? "VK_ERROR_OUT_OF_DATE_KHR"
                                                           : "VK_SUBOPTIMAL_KHR");
        m_swapchainOutOfDate = true;
    } else if (presentResult != VK_SUCCESS) {
        Check(presentResult, "vkQueuePresentKHR");
    }

    if (m_captureRequested) {
        // 等拷贝完成，然后线性读取暂存缓冲（主机一致性内存）。
        VK_CHECK(vkWaitForFences(m_device, 1, &m_captureFence, VK_TRUE, UINT64_MAX));

        void* mapped = nullptr;
        VK_CHECK(vkMapMemory(m_device, m_captureMemory, 0, VK_WHOLE_SIZE, 0, &mapped));
        const auto* source = static_cast<const std::uint8_t*>(mapped);
        const std::size_t pixelCount = static_cast<std::size_t>(m_captureWidth) * m_captureHeight;
        m_capturedRgba.resize(pixelCount * 4);

        // 优先选用的交换链格式是 B8G8R8A8_UNORM；我们的契约是 RGBA8，所以交换 R 和 B。
        // 交换链图像的第 0 行就在最上面，所以不需要垂直翻转（demo 的负高度视口已经补偿了
        // Vulkan 翻转的 Y 裁剪空间）。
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

        // 为下一次捕获提交重置 fence（严格来说等到 wait 之前再重置也行，这里显式做）。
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
        return; // 已经释放过了（在 main 里调用一次、析构函数再调用一次也安全）
    }
    if (m_device != VK_NULL_HANDLE) {
        for (uint32_t i = 0; i < common::kFramesInFlight; ++i) {
            if (m_imageAvailable[i]) vkDestroySemaphore(m_device, m_imageAvailable[i], nullptr);
            if (m_inFlightFences[i]) vkDestroyFence(m_device, m_inFlightFences[i], nullptr);
        }
        for (VkSemaphore semaphore : m_renderFinished) {
            if (semaphore) vkDestroySemaphore(m_device, semaphore, nullptr);
        }
        // 捕获资源：拷贝命令缓冲属于 m_commandPool，所以所有捕获对象都在池本身销毁之前释放
        // （和 resize 重建用的是同一个辅助函数）。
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
    // 「Vulkan resources released」这一行由 common/DemoRunner.h 在本函数返回后紧接着打印，
    // 这样 D3D12 和 Vulkan 给出同样的 启动 -> "Rendered ... in total" ->
    // "<Backend> resources released" 的收尾序列。
}

} // namespace vk