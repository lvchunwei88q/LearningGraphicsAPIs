// ---------------------------------------------------------------------------
// 最小 Vulkan 示例：VkPipelineLayout + VkPipeline（PSO）+ 画一个三角形。
//
// 「都创建出来了还是画不出任何东西」的那堆样板——instance / 校验层 / surface / 设备 /
// 交换链 / render pass / 帧缓冲 / 命令缓冲 / 同步 / 帧循环——放在 common/ 里
// （VkContext、DemoRunner）。留在这里的是值得学的步骤：
//
//   1. VkPipelineLayout   <-> D3D12 的 ID3D12RootSignature
//   2. VkPipeline         <-> D3D12 的 ID3D12PipelineState（PSO）
//   3. 录制命令           vkCmdDraw
//
// D3D12 孪生版本是 source/min_triangle/d3d12/TriangleDemo.h。
// ---------------------------------------------------------------------------
#pragma once

// 注意包含顺序：先引入 volk.h（它内部会包含 vulkan.h），
// 之后 glfw3.h 才会声明 glfwCreateWindowSurface 这类 Vulkan 辅助函数。
// VkContext.h 已经保证了这个顺序；这里留着 windows.h 只是为了和 D3D12 版本对称。
#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "ShaderIO.h"
#include "VkCheck.h"

namespace demo {

// common::RunDemo 期望的 demo 契约：Init(context) / DrawFrame(context, info) / Shutdown(context)。
// 窗口、Context 和帧循环都由 DemoRunner 持有，所以 demo 只保存一个指向 context 的指针。
class TriangleDemo {
public:
    void Init(vk::Context& context) {
        m_context = &context;
        CreatePipeline();
    }

    // 静态三角形：没有逐帧常量，所以忽略 FrameInfo（签名仍然和 RunDemo 匹配）。
    void DrawFrame(vk::Context&, const common::FrameInfo&) {
        RenderFrame();
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；随后 context 由 runner 自己关闭。
    void Shutdown(vk::Context&) {
        DestroyPipeline();
    }

private:
    // =======================================================================
    // 1~2. 管线（Vulkan 的 PSO）：字段和 D3D12_GRAPHICS_PIPELINE_STATE_DESC 一一对应。
    //      注意 Vulkan 把它拆成 VkPipelineLayout（= 根签名）+ VkPipeline（= 状态包）
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context->Device();
        const VkExtent2D extent = m_context->Extent();

        // 1.1 读取 SPIR-V（和 D3D12 读 .cso 一样：都是字节块）
        const auto vsCode = common::LoadBinaryFile(SHADER_DIR "/triangle.vs.spv");
        const auto psCode = common::LoadBinaryFile(SHADER_DIR "/triangle.ps.spv");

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
        stages[0].pName = "main"; // dxc 用 -fspv-entrypoint-name=main 把入口改名成这个
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ps;
        stages[1].pName = "main";

        // 2.1 顶点输入：完全为空。顶点由 SV_VertexID 生成（HLSL 没有输入参数）
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 2.2 视口和裁剪矩形。负高度就是地道的 Vulkan Y 翻转：
        //     HLSL/D3D 的裁剪空间 Y 向上，而 Vulkan 的 NDC Y 向下；翻一次两个窗口就完全一样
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
        raster.cullMode = VK_CULL_MODE_NONE; // 和 D3D12 版本一致：两面都画
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        // 2.4 多重采样
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        // 2.5 深度/模板：没有深度缓冲，全部关闭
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

        // 1.2 管线布局 = D3D12 的根签名。这里没有参数，所以是空布局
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
        info.renderPass = m_context->RenderPass();
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline created (VS %zu bytes, PS %zu bytes)", vsCode.size(), psCode.size());

        // 着色器模块一旦烘焙进管线就可以销毁
        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // 逐帧：等 fence / 获取图像 -> 录制 -> 提交/呈现
    // =======================================================================
    void RenderFrame() {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链无效，跳过这一帧（固定大小窗口不会发生）
        }
        RecordCommands(frame);
        m_context->EndFrame(frame);
    }

    void RecordCommands(const vk::Frame& frame) {
        VkCommandBuffer cmd = frame.cmd;

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        VkClearValue clear{};
        clear.color = {{common::kClearColor[0], common::kClearColor[1], common::kClearColor[2],
                        common::kClearColor[3]}};

        // 开始 render pass：除了清屏和附件之外，它还会把图像切到 COLOR_ATTACHMENT 布局
        // （D3D12 里这一步是手写的 ResourceBarrier + ClearRenderTargetView）
        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_context->RenderPass();
        pass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context->Extent();
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline); // 绑定 PSO
        vkCmdDraw(cmd, 3, 1, 0, 0); // 3 个顶点
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
    }

    // 管线属于 demo；销毁顺序和创建顺序相反
    void DestroyPipeline() {
        VkDevice device = m_context->Device();
        if (m_pipeline) vkDestroyPipeline(device, m_pipeline, nullptr);
        if (m_pipelineLayout) vkDestroyPipelineLayout(device, m_pipelineLayout, nullptr);
        m_pipeline = VK_NULL_HANDLE;
        m_pipelineLayout = VK_NULL_HANDLE;
    }

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有（比 demo 活得更久）

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
};

} // namespace demo