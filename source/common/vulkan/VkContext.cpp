#include "VkContext.h"

#include "Log.h"
#include "VkCheck.h"

#include <cstring>
#include <stdexcept>

namespace vk {

namespace {

// 校验层回调：Debug 构建下所有"你用错 API"的提示都从这里出来
VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* /*userData*/) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        LOG_WARN("[Vulkan 校验层] %s", data->pMessage);
    } else {
        LOG_INFO("[Vulkan 校验层] %s", data->pMessage);
    }
    return VK_FALSE; // 返回 TRUE 会中止掉出错的那次调用，学习阶段返回 FALSE 便于观察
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

    // Vulkan 的函数入口不是简单链接 lib，而是运行时从 vulkan-1.dll 里逐个取函数指针，
    // volk 把这件事包成一行。必须在调用任何 vk* 之前做
    if (volkInitialize() != VK_SUCCESS) {
        throw std::runtime_error("volkInitialize 失败（vulkan-1.dll 没找到？检查显卡驱动/Vulkan Runtime）");
    }
    LOG_INFO("volk 初始化完成");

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

    LOG_INFO("Vulkan 设备与交换链就绪（%ux%u，%u 帧在飞）", m_swapchainExtent.width,
             m_swapchainExtent.height, common::kFramesInFlight);
}

// ===========================================================================
// 1. 实例：Vulkan 的"根对象"，要在这里声明 App 信息、扩展、校验层
//    对应 D3D12 里 CreateDXGIFactory2 + D3D12CreateDevice 的合体
// ===========================================================================
void Context::CreateInstance() {
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LearningGraphicsAPIs";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "LearningGraphicsAPIs";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_2; // 1.1 起才有负高度视口(Y 翻转)，这里要 1.2

    // GLFW 帮我们算出平台相关的扩展：VK_KHR_surface + VK_KHR_win32_surface
    uint32_t glfwExtensionCount = 0;
    const char** glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
    std::vector<const char*> extensions(glfwExtensions, glfwExtensions + glfwExtensionCount);
    for (uint32_t i = 0; i < glfwExtensionCount; ++i) {
        LOG_INFO("实例扩展：%s", extensions[i]);
    }

#ifndef NDEBUG
    if (HasValidationLayer()) {
        m_validationEnabled = true;
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        LOG_INFO("已启用 VK_LAYER_KHRONOS_validation");
    } else {
        LOG_WARN("没找到 VK_LAYER_KHRONOS_validation，跳过校验层（安装 Vulkan SDK 后重启终端即可）");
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
    // 实例建好后把所有实例级函数指针装进 volk 的全局表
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

// 2. 表面：窗口的"可呈现区域"。D3D12 里 DXGI 交换链直接绑 HWND，Vulkan 要单独建
void Context::CreateSurface() {
    VK_CHECK(glfwCreateWindowSurface(m_instance, m_window->Native(), nullptr, &m_surface));
    LOG_INFO("VkSurfaceKHR 创建完成");
}

// ===========================================================================
// 3. 选物理设备 + 建逻辑设备
//    对应 D3D12 的 EnumAdapters1 循环 + D3D12CreateDevice
// ===========================================================================
void Context::PickPhysicalDevice() {
    uint32_t count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(m_instance, &count, nullptr));
    if (count == 0) {
        throw std::runtime_error("这台机器上没有 Vulkan 设备");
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
        throw std::runtime_error("没有同时支持图形队列和窗口呈现的设备");
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
    LOG_INFO("选择显卡：%s（Vulkan %u.%u.%u）", props.deviceName,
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

    VkPhysicalDeviceFeatures features{}; // 这次什么特性都不要

    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = deviceExtensions;
    info.pEnabledFeatures = &features;

    VK_CHECK(vkCreateDevice(m_physicalDevice, &info, nullptr, &m_device));
    volkLoadDevice(m_device); // 装好设备级函数指针

    vkGetDeviceQueue(m_device, m_graphicsQueueFamily, 0, &m_graphicsQueue);
    m_presentQueue = m_graphicsQueue; // 本例图形队列兼做呈现队列
}

// ===========================================================================
// 4. 交换链：一列可呈现的图像。D3D12 里 DXGI 帮你管，Vulkan 全要自己来
// ===========================================================================
void Context::CreateSwapChain() {
    VkSurfaceCapabilitiesKHR caps{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &caps));

    // 4.1 格式：故意优先挑"非 sRGB"格式。
    //     sRGB 交换链会把着色器输出的线性颜色再编码一次，同一个清屏色 0.06 在屏幕上
    //     会变成约 0.25，和 D3D12 那边(UNORM)对不上；学习阶段先让两个 API 画面一致。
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

    // 4.2 尺寸与呈现模式。FIFO 是唯一保证支持的（等于垂直同步，不撕裂）
    m_swapchainFormat = chosenFormat.format;
    m_swapchainExtent = caps.currentExtent;
    if (m_swapchainExtent.width == UINT32_MAX) { // 有的平台让应用自己决定尺寸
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

    // 注意：部分 AMD 驱动 + 校验层组合下，这里会报一条 "pCreateInfo->flags has
    // VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)" 的警告，
    // 实际传入的 flags 是 0（上面没有给 flags 赋过值），属于误报，不影响运行。
    VK_CHECK(vkCreateSwapchainKHR(m_device, &info, nullptr, &m_swapchain));

    VK_CHECK(vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, nullptr));
    m_swapchainImages.resize(imageCount);
    VK_CHECK(vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, m_swapchainImages.data()));
    LOG_INFO("交换链：%ux%u，%u 张图像", m_swapchainExtent.width, m_swapchainExtent.height, imageCount);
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
// 5. RenderPass：D3D12 没有对应物（它把附件状态写在 PSO 和屏障里），
//    Vulkan 用它描述"这一遍渲染会怎么写附件、进出时是什么布局"
// ===========================================================================
void Context::CreateRenderPass() {
    VkAttachmentDescription color{};
    color.format = m_swapchainFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;    // 进来先清屏
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;  // 画完留着给屏幕看
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;      // 内容不需要保留
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;  // 出去就能呈现

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    // 显式依赖：让 RenderPass 自动帮我们插入"呈现→渲染"的布局转换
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

// 6. 命令缓冲：Vulkan 必须自己开池子、自己分配，D3D12 也是类似的分配器模型
//    注意"每帧一个"：命令缓冲提交后处于 pending 状态，在对应 fence 通过前不能重置，
//    所以它必须和"帧在飞"数量一致，而不是全场共用一个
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

// 7. 同步：信号量管 GPU 内部各阶段，fence 管 CPU 等 GPU
//    imageAvailable 按"帧在飞"分配；renderFinished 必须按"交换链图像"分配 ——
//    呈现操作是异步的，信号量在呈现真正用完前不能复用，所以每张图像各配一个
void Context::CreateSyncObjects() {
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // 初始就"已完成"，第一帧不用白等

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
// 每帧：等围栏 → 取图像 → (demo 录命令) → 提交/呈现
// ===========================================================================
Frame Context::BeginFrame() {
    Frame frame;
    frame.frameIndex = m_currentFrame;
    VkCommandBuffer cmd = m_commandBuffers[frame.frameIndex];

    // 等这一槽上上一帧的 fence，说明它的命令缓冲和信号量都能复用了
    VK_CHECK(vkWaitForFences(m_device, 1, &m_inFlightFences[frame.frameIndex], VK_TRUE, UINT64_MAX));

    uint32_t imageIndex = 0;
    const VkResult acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                                   m_imageAvailable[frame.frameIndex],
                                                   VK_NULL_HANDLE, &imageIndex);
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        return frame; // cmd 保持 NULL，上层跳过这一帧；窗口固定时理论上看不到
    }
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
        Check(acquire, "vkAcquireNextImageKHR");
    }

    // 同一张图像可能还被更早的帧用着，等它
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
    // 提交：等"图像可用了"再写颜色附件，写完发"渲染完成"
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphore waitSemaphore = m_imageAvailable[frame.frameIndex];
    VkSemaphore signalSemaphore = m_renderFinished[frame.imageIndex]; // 按图像取，不能按帧取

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
        return; // 已经释放过（demo 手动调一次 + 析构再调一次是安全的）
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
    LOG_INFO("Vulkan 资源已释放");
}

} // namespace vk
