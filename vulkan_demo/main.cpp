// ---------------------------------------------------------------------------
// 极简 Vulkan：实例 / 设备 / 交换链 / 管线(PSO) / 画一个三角形
//
// 和 D3D12 那版的对照表（建议两个窗口并排看）：
//
//   D3D12                          Vulkan
//   -----------------------------  ---------------------------------
//   ID3D12Device                   VkInstance + VkPhysicalDevice + VkDevice
//   ID3D12CommandQueue             VkQueue（从 VkDevice 取）+ VkCommandPool
//   DXGI swapchain + RTV           VkSwapchainKHR + VkImageView + VkFramebuffer
//   ID3D12RootSignature            VkPipelineLayout
//   ID3D12PipelineState (PSO)      VkPipeline
//   D3D12_RESOURCE_BARRIER         vkCmdPipelineBarrier（本例由 RenderPass 代劳）
//   fence + Win32 事件             VkFence + VkSemaphore
//
// 依赖：
//   * GLFW：开窗口 + 建 VkSurfaceKHR（glfwCreateWindowSurface）
//   * volk：Vulkan 函数指针加载器。Vulkan 的入口不是简单链接 lib，
//           而是运行时从 vulkan-1.dll 里逐个取函数指针，volk 把这件事包成一行 volkInitialize()
// ---------------------------------------------------------------------------

// 注意包含顺序：先把 vulkan.h 拉进来（volk.h 会做这件事），
// 之后 glfw3.h 才会声明 glfwCreateWindowSurface 等 Vulkan 辅助函数
#include <windows.h>

#include <volk.h>

#include "Window.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "AppCommon.h"
#include "Log.h"
#include "ShaderIO.h"

using namespace common;

namespace {

constexpr uint32_t kFramesInFlight = 2; // 同时最多两帧在 GPU 里
constexpr int kWindowWidth = 1280;
constexpr int kWindowHeight = 720;
constexpr float kClearColor[4] = {0.06f, 0.05f, 0.10f, 1.0f}; // 和 D3D12 版保持一致

void VkCheck(VkResult result, const char* expression) {
    if (result != VK_SUCCESS) {
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer), "Vulkan 调用失败 (VkResult=%d)：%s",
                      static_cast<int>(result), expression);
        throw std::runtime_error(buffer);
    }
}

#define VK_CHECK(call) ::VkCheck((call), #call)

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

class VulkanTriangleDemo {
public:
    void Run(int argc, char** argv) {
        const AppOptions options = ParseCommandLine(argc, argv);

        if (volkInitialize() != VK_SUCCESS) {
            throw std::runtime_error("volkInitialize 失败（vulkan-1.dll 没找到？检查显卡驱动/Vulkan Runtime）");
        }
        LOG_INFO("volk 初始化完成");

        // 与 D3D12 版同序：窗口 → 实例/设备 → 交换链 → 管线 → 主循环
        m_window.Create(kWindowWidth, kWindowHeight, "Vulkan 最小三角形");
        CreateInstance();
        SetupDebugMessenger();
        CreateSurface();
        PickPhysicalDevice();
        CreateLogicalDevice();
        CreateSwapChain();
        CreateImageViews();
        CreateRenderPass();
        CreatePipeline();
        CreateFramebuffers();
        CreateCommandBuffer();
        CreateSyncObjects();
        LOG_INFO("Vulkan 初始化完成");

        int rendered = 0;
        LOG_INFO("开始渲染：ESC / 关窗退出%s", options.frames > 0 ? "（限帧模式）" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            DrawFrame();
            ++rendered;
        }

        VK_CHECK(vkDeviceWaitIdle(m_device));
        LOG_INFO("共渲染 %d 帧", rendered);
        Shutdown();
    }

private:
    // =======================================================================
    // 1. 实例：Vulkan 的"根对象"，要在这里声明 App 信息、扩展、校验层
    //    对应 D3D12 里直接 CreateDXGIFactory2 + D3D12CreateDevice 的合体
    // =======================================================================
    void CreateInstance() {
        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "Vulkan 最小三角形";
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

    void SetupDebugMessenger() {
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

    // 2. 表面：窗口的"可呈现区域"，D3D12 里由 DXGI 交换链直接绑 HWND，Vulkan 要单独建
    void CreateSurface() {
        VK_CHECK(glfwCreateWindowSurface(m_instance, m_window.Native(), nullptr, &m_surface));
        LOG_INFO("VkSurfaceKHR 创建完成");
    }

    // =======================================================================
    // 3. 选物理设备 + 建逻辑设备
    //    对应 D3D12 的 EnumAdapters1 循环 + D3D12CreateDevice
    // =======================================================================
    void PickPhysicalDevice() {
        uint32_t count = 0;
        VK_CHECK(vkEnumeratePhysicalDevices(m_instance, &count, nullptr));
        if (count == 0) {
            throw std::runtime_error("这台机器上没有 Vulkan 设备");
        }
        std::vector<VkPhysicalDevice> devices(count);
        VK_CHECK(vkEnumeratePhysicalDevices(m_instance, &count, devices.data()));

        for (VkPhysicalDevice device : devices) {
            if (auto family = FindGraphicsQueueFamily(device)) {
                m_physicalDevice = device;
                m_graphicsQueueFamily = *family;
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

    // 找一个既能画图、又能往这个窗口呈现的队列族
    std::optional<uint32_t> FindGraphicsQueueFamily(VkPhysicalDevice device) const {
        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());

        for (uint32_t i = 0; i < count; ++i) {
            const bool canDraw = (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
            VkBool32 canPresent = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_surface, &canPresent);
            if (canDraw && canPresent) {
                return i;
            }
        }
        return std::nullopt;
    }

    void CreateLogicalDevice() {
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

    // =======================================================================
    // 4. 交换链：一列可呈现的图像。D3D12 里 DXGI 帮你管，Vulkan 全要自己来
    // =======================================================================
    void CreateSwapChain() {
        VkSurfaceCapabilitiesKHR caps{};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &caps));

        // 4.1 格式：优先 8bit sRGB
        uint32_t formatCount = 0;
        VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &formatCount, nullptr));
        std::vector<VkSurfaceFormatKHR> formats(formatCount);
        VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &formatCount, formats.data()));

        VkSurfaceFormatKHR chosenFormat = formats[0];
        // 故意优先挑"非 sRGB"格式：sRGB 交换链会把着色器输出的线性颜色再编码一次，
        // 同一个清屏色 0.06 在屏幕上会变成约 0.25，和 D3D12 那边(UNORM)对不上，
        // 学习阶段先让两个 API 画面一致。想要正确色彩管理就把它换成 *_SRGB 那版。
        for (const auto& f : formats) {
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
                f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosenFormat = f;
                break;
            }
        }

        // 4.2 呈现模式：FIFO 是唯一保证支持的（等于垂直同步，不撕裂）
        m_swapchainFormat = chosenFormat.format;
        m_swapchainExtent = caps.currentExtent;
        if (m_swapchainExtent.width == UINT32_MAX) { // 有的平台让应用自己决定尺寸
            m_swapchainExtent.width = static_cast<uint32_t>(m_window.Width());
            m_swapchainExtent.height = static_cast<uint32_t>(m_window.Height());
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

    void CreateImageViews() {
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

    // =======================================================================
    // 5. RenderPass：D3D12 没有对应物（它把附件状态写在 PSO 和屏障里），
    //    Vulkan 用它描述"这一遍渲染会怎么写附件、进出时是什么布局"
    // =======================================================================
    void CreateRenderPass() {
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

    // =======================================================================
    // 6. 管线（Vulkan 的 PSO）：字段和 D3D12_GRAPHICS_PIPELINE_STATE_DESC 一一对应
    //    注意 Vulkan 拆成了 VkPipelineLayout（=根签名）+ VkPipeline（=状态集合）
    // =======================================================================
    void CreatePipeline() {
        // 6.1 读 SPIR-V（和 D3D12 读 .cso 一样，都是字节块）
        const auto vsCode = LoadBinaryFile(SHADER_DIR "/triangle.vs.spv");
        const auto psCode = LoadBinaryFile(SHADER_DIR "/triangle.ps.spv");

        auto makeShaderModule = [this](const std::vector<uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data()); // 必须是 4 字节对齐的 SPIR-V
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(m_device, &info, nullptr, &module));
            return module;
        };
        VkShaderModule vs = makeShaderModule(vsCode);
        VkShaderModule ps = makeShaderModule(psCode);

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main"; // dxc 用 -fspv-entrypoint-name=main 改成这个名字
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ps;
        stages[1].pName = "main";

        // 6.2 顶点输入：全空。顶点由 SV_VertexID 生成（HLSL 里没有输入参数）
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 6.3 视口与裁剪。负高度是 Vulkan 惯用的 Y 翻转写法：
        //     HLSL/D3D 的裁剪空间 Y 朝上，Vulkan 的 NDC Y 朝下，翻转一次两边画面就一致了
        VkViewport viewport{};
        viewport.x = 0.0f;
        viewport.y = static_cast<float>(m_swapchainExtent.height);
        viewport.width = static_cast<float>(m_swapchainExtent.width);
        viewport.height = -static_cast<float>(m_swapchainExtent.height);
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;

        VkRect2D scissor{};
        scissor.offset = {0, 0};
        scissor.extent = m_swapchainExtent;

        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.pViewports = &viewport;
        viewportState.scissorCount = 1;
        viewportState.pScissors = &scissor;

        // 6.4 光栅化
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.depthClampEnable = VK_FALSE;
        raster.rasterizerDiscardEnable = VK_FALSE;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE; // 和 D3D12 版一样：双面都画
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        // 6.5 多重采样
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        // 6.6 深度模板：没有深度缓冲，全关
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_FALSE;
        depthStencil.depthWriteEnable = VK_FALSE;

        // 6.7 混合：不混合，直接覆盖
        VkPipelineColorBlendAttachmentState blendAttachment{};
        blendAttachment.blendEnable = VK_FALSE;
        blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
        blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
        blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        VkPipelineColorBlendStateCreateInfo blend{};
        blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.logicOpEnable = VK_FALSE;
        blend.attachmentCount = 1;
        blend.pAttachments = &blendAttachment;

        // 6.8 管线布局 = D3D12 的根签名。这里没有参数，空布局
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        VK_CHECK(vkCreatePipelineLayout(m_device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 6.9 组装 VkPipeline（= PSO）
        VkGraphicsPipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        info.stageCount = 2;
        info.pStages = stages;
        info.pVertexInputState = &vertexInput;
        info.pInputAssemblyState = &inputAssembly;
        info.pViewportState = &viewportState;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depthStencil;
        info.pColorBlendState = &blend;
        info.layout = m_pipelineLayout;
        info.renderPass = m_renderPass;
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline 创建完成（VS %zu 字节，PS %zu 字节）", vsCode.size(), psCode.size());

        // 着色器模块编进管线后就可以销毁了
        vkDestroyShaderModule(m_device, vs, nullptr);
        vkDestroyShaderModule(m_device, ps, nullptr);
    }

    void CreateFramebuffers() {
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

    // 7. 命令缓冲：Vulkan 必须自己开池子、自己分配，D3D12 也是类似的分配器模型
    //    注意"每帧一个"：命令缓冲提交后处于 pending 状态，在对应 fence 通过前不能重置，
    //    所以它必须和"帧在飞"数量一致，而不是全场共用一个
    void CreateCommandBuffer() {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; // 允许每帧重置
        poolInfo.queueFamilyIndex = m_graphicsQueueFamily;
        VK_CHECK(vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool));

        VkCommandBufferAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = m_commandPool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = kFramesInFlight;
        VK_CHECK(vkAllocateCommandBuffers(m_device, &allocInfo, m_commandBuffers.data()));
    }

    // 8. 同步：信号量管 GPU 内部各阶段，fence 管 CPU 等 GPU
    //    imageAvailable 按"帧在飞"分配；renderFinished 必须按"交换链图像"分配 ——
    //    呈现操作是异步的，信号量在呈现真正用完前不能复用，所以每张图像各配一个
    void CreateSyncObjects() {
        VkSemaphoreCreateInfo semaphoreInfo{};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // 初始就"已完成"，第一帧不用白等

        m_renderFinished.resize(m_swapchainImages.size(), VK_NULL_HANDLE);
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_imageAvailable[i]));
            VK_CHECK(vkCreateFence(m_device, &fenceInfo, nullptr, &m_inFlightFences[i]));
        }
        for (VkSemaphore& semaphore : m_renderFinished) {
            VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &semaphore));
        }
        m_imagesInFlight.assign(m_swapchainImages.size(), VK_NULL_HANDLE);
    }

    // =======================================================================
    // 每帧
    // =======================================================================
    void DrawFrame() {
        const uint32_t frame = m_currentFrame;
        VkCommandBuffer cmd = m_commandBuffers[frame];

        // 等这一槽位上上一帧的 fence，说明它的命令缓冲和信号量都能复用了
        VK_CHECK(vkWaitForFences(m_device, 1, &m_inFlightFences[frame], VK_TRUE, UINT64_MAX));

        uint32_t imageIndex = 0;
        VkResult acquire = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX,
                                                 m_imageAvailable[frame], VK_NULL_HANDLE, &imageIndex);
        if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
            return; // 窗口尺寸变了才会发生；本例窗口固定，理论上看不到
        }
        if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
            VkCheck(acquire, "vkAcquireNextImageKHR");
        }

        // 同一张图像可能还被更早的帧用着，等它
        if (m_imagesInFlight[imageIndex] != VK_NULL_HANDLE) {
            VK_CHECK(vkWaitForFences(m_device, 1, &m_imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX));
        }
        m_imagesInFlight[imageIndex] = m_inFlightFences[frame];

        VK_CHECK(vkResetFences(m_device, 1, &m_inFlightFences[frame]));
        VK_CHECK(vkResetCommandBuffer(cmd, 0));
        RecordCommands(cmd, imageIndex);

        // 提交：等"图像可用了"再写颜色附件，写完发"渲染完成"
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &m_imageAvailable[frame];
        submit.pWaitDstStageMask = &waitStage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &m_renderFinished[imageIndex]; // 按图像取，不能按帧取
        VK_CHECK(vkQueueSubmit(m_graphicsQueue, 1, &submit, m_inFlightFences[frame]));

        VkPresentInfoKHR present{};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &m_renderFinished[imageIndex];
        present.swapchainCount = 1;
        present.pSwapchains = &m_swapchain;
        present.pImageIndices = &imageIndex;

        const VkResult presentResult = vkQueuePresentKHR(m_presentQueue, &present);
        if (presentResult != VK_SUCCESS && presentResult != VK_SUBOPTIMAL_KHR &&
            presentResult != VK_ERROR_OUT_OF_DATE_KHR) {
            VkCheck(presentResult, "vkQueuePresentKHR");
        }

        m_currentFrame = (m_currentFrame + 1) % kFramesInFlight;
    }

    void RecordCommands(VkCommandBuffer cmd, uint32_t imageIndex) {
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        VkClearValue clear{};
        clear.color = {{kClearColor[0], kClearColor[1], kClearColor[2], kClearColor[3]}};

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_renderPass;
        pass.framebuffer = m_framebuffers[imageIndex];
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_swapchainExtent;
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline); // 绑定 PSO
        vkCmdDraw(cmd, 3, 1, 0, 0); // 3 个顶点
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
    }

    bool HasValidationLayer() const {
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

    void Shutdown() {
        if (m_device == VK_NULL_HANDLE) {
            return;
        }
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            if (m_imageAvailable[i]) vkDestroySemaphore(m_device, m_imageAvailable[i], nullptr);
            if (m_inFlightFences[i]) vkDestroyFence(m_device, m_inFlightFences[i], nullptr);
        }
        for (VkSemaphore semaphore : m_renderFinished) {
            if (semaphore) vkDestroySemaphore(m_device, semaphore, nullptr);
        }
        if (m_commandPool) vkDestroyCommandPool(m_device, m_commandPool, nullptr);
        for (VkFramebuffer fb : m_framebuffers) vkDestroyFramebuffer(m_device, fb, nullptr);
        if (m_pipeline) vkDestroyPipeline(m_device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
        if (m_renderPass) vkDestroyRenderPass(m_device, m_renderPass, nullptr);
        for (VkImageView view : m_swapchainImageViews) vkDestroyImageView(m_device, view, nullptr);
        if (m_swapchain) vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
        vkDestroyDevice(m_device, nullptr);
        m_device = VK_NULL_HANDLE;

        if (m_surface) vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
        if (m_debugMessenger) {
            vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugMessenger, nullptr);
        }
        if (m_instance) vkDestroyInstance(m_instance, nullptr);
        LOG_INFO("Vulkan 资源已释放");
    }

private:
    Window m_window;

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
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;

    VkCommandPool m_commandPool = VK_NULL_HANDLE;
    std::array<VkCommandBuffer, kFramesInFlight> m_commandBuffers{};

    std::array<VkSemaphore, kFramesInFlight> m_imageAvailable{};
    std::vector<VkSemaphore> m_renderFinished; // 每张交换链图像一个
    std::array<VkFence, kFramesInFlight> m_inFlightFences{};
    std::vector<VkFence> m_imagesInFlight;
    uint32_t m_currentFrame = 0;
};

} // namespace

int main(int argc, char** argv) {
    try {
        VulkanTriangleDemo demo;
        demo.Run(argc, argv);
        return 0;
    } catch (const std::exception& e) {
        LOG_ERROR("异常退出：%s", e.what());
        return 1;
    }
}
