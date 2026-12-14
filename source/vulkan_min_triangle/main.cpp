// ---------------------------------------------------------------------------
// 极简 Vulkan：VkPipelineLayout + VkPipeline(PSO) + 画一个三角形
//
// 实例 / 校验层 / 表面 / 设备 / 交换链 / RenderPass / Framebuffer / 命令缓冲 / 同步
// 这些"建完还画不了东西"的样板代码已经搬到 common/vulkan/VkContext.h，
// 所以这里只剩下真正要对着学的两步：
//
//   1. VkPipelineLayout   ←→ D3D12 的 ID3D12RootSignature
//   2. VkPipeline         ←→ D3D12 的 ID3D12PipelineState (PSO)
//   3. 录制命令           vkCmdDraw
//
// 依赖：
//   * GLFW：开窗口 + 建 VkSurfaceKHR（glfwCreateWindowSurface）
//   * volk：函数指针加载器 —— Vulkan 的入口不是简单链接 lib，
//           而是运行时从 vulkan-1.dll 里逐个取函数指针（已在 VkContext::Init 里调好）
// ---------------------------------------------------------------------------

// 注意包含顺序：先把 volk.h 拉进来（它内部包含 vulkan.h），
// 之后 glfw3.h 才会声明 glfwCreateWindowSurface 等 Vulkan 辅助函数。
// VkContext.h 已经保证了这一点，这里保留 Windows.h 只是为了和 D3D12 版对称
#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "Window.h"

using namespace common;

namespace {

class VulkanTriangleDemo {
public:
    void Run(int argc, char** argv) {
        const AppOptions options = ParseCommandLine(argc, argv);

        // 窗口 + 实例 + 设备 + 交换链 + RenderPass + 同步，一行搞定（细节见 VkContext.cpp）
        m_window.Create(kWindowWidth, kWindowHeight, "Vulkan 最小三角形");
        m_context.Init(m_window);

        CreatePipeline();

        int rendered = 0;
        LOG_INFO("开始渲染：ESC / 关窗退出%s", options.frames > 0 ? "（限帧模式）" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            DrawFrame();
            ++rendered;
        }

        m_context.WaitIdle();
        LOG_INFO("共渲染 %d 帧", rendered);
        DestroyPipeline();
        m_context.Shutdown();
    }

private:
    // =======================================================================
    // 1~2. 管线（Vulkan 的 PSO）：字段和 D3D12_GRAPHICS_PIPELINE_STATE_DESC 一一对应
    //      注意 Vulkan 拆成了 VkPipelineLayout（=根签名）+ VkPipeline（=状态集合）
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context.Device();
        const VkExtent2D extent = m_context.Extent();

        // 1.1 读 SPIR-V（和 D3D12 读 .cso 一样，都是字节块）
        const auto vsCode = LoadBinaryFile(SHADER_DIR "/triangle.vs.spv");
        const auto psCode = LoadBinaryFile(SHADER_DIR "/triangle.ps.spv");

        auto makeShaderModule = [device](const std::vector<uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data()); // 必须是 4 字节对齐的 SPIR-V
            VkShaderModule module = VK_NULL_HANDLE;
            VK_CHECK(vkCreateShaderModule(device, &info, nullptr, &module));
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

        // 2.1 顶点输入：全空。顶点由 SV_VertexID 生成（HLSL 里没有输入参数）
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 2.2 视口与裁剪。负高度是 Vulkan 惯用的 Y 翻转写法：
        //     HLSL/D3D 的裁剪空间 Y 朝上，Vulkan 的 NDC Y 朝下，翻转一次两边画面就一致了
        VkViewport viewport{};
        viewport.x = 0.0f;
        viewport.y = static_cast<float>(extent.height);
        viewport.width = static_cast<float>(extent.width);
        viewport.height = -static_cast<float>(extent.height);
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;

        VkRect2D scissor{};
        scissor.offset = {0, 0};
        scissor.extent = extent;

        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.pViewports = &viewport;
        viewportState.scissorCount = 1;
        viewportState.pScissors = &scissor;

        // 2.3 光栅化
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.depthClampEnable = VK_FALSE;
        raster.rasterizerDiscardEnable = VK_FALSE;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE; // 和 D3D12 版一样：双面都画
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        // 2.4 多重采样
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        // 2.5 深度模板：没有深度缓冲，全关
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_FALSE;
        depthStencil.depthWriteEnable = VK_FALSE;

        // 2.6 混合：不混合，直接覆盖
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

        // 1.2 管线布局 = D3D12 的根签名。这里没有参数，空布局
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 2.7 组装 VkPipeline（= PSO）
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
        info.renderPass = m_context.RenderPass();
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline 创建完成（VS %zu 字节，PS %zu 字节）", vsCode.size(), psCode.size());

        // 着色器模块编进管线后就可以销毁了
        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // 每帧：等围栏/取图像 → 录制 → 提交/呈现
    // =======================================================================
    void DrawFrame() {
        const vk::Frame frame = m_context.BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链失效，跳过这一帧（窗口固定时不会发生）
        }
        RecordCommands(frame);
        m_context.EndFrame(frame);
    }

    void RecordCommands(const vk::Frame& frame) {        VkCommandBuffer cmd = frame.cmd;

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        VkClearValue clear{};
        clear.color = {{kClearColor[0], kClearColor[1], kClearColor[2], kClearColor[3]}};

        // RenderPass 开始：除了清屏和附件，还顺带把图像切到 COLOR_ATTACHMENT 布局
        // （D3D12 里这一步是手写的 ResourceBarrier + ClearRenderTargetView）
        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_context.RenderPass();
        pass.framebuffer = m_context.Framebuffer(frame.imageIndex);
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context.Extent();
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline); // 绑定 PSO
        vkCmdDraw(cmd, 3, 1, 0, 0); // 3 个顶点
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
    }

    // 管线归 demo 自己管，销毁顺序和创建相反
    void DestroyPipeline() {
        VkDevice device = m_context.Device();
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        m_pipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
    }

    Window m_window;
    vk::Context m_context;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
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
