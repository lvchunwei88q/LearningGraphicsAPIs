// ---------------------------------------------------------------------------
// [Resource binding test] Vulkan version
//
// This file only owns the "pipeline" half: window, instance/device/swap chain (from VkContext),
// VkPipeline, main loop. How resources are created and bound lives in ShaderBinding.h/.cpp.
//
// D3D12 counterpart: source/resource_binding/d3d12/main.cpp
// ---------------------------------------------------------------------------

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "ShaderBinding.h"
#include "ShaderIO.h"
#include "VkCheck.h"
#include "Window.h"

using namespace common;

namespace {

constexpr const char* kWindowTitle = "Vulkan Resource Binding";

class ResourceBindingDemo {
public:
    void Run(int argc, char** argv) {
        const AppOptions options = ParseCommandLine(argc, argv);

        m_window.Create(kWindowWidth, kWindowHeight, kWindowTitle);
        m_context.Init(m_window);

        m_binding.Create(m_context); // set layout + pipeline layout + vertex/UBO buffers + descriptor set
        CreatePipeline();

        int rendered = 0;
        LOG_INFO("Rendering started: ESC / close the window to exit%s", options.frames > 0 ? " (frame-limited mode)" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            DrawFrame(static_cast<float>(glfwGetTime()));
            ++rendered;
        }

        m_context.WaitIdle();
        LOG_INFO("Rendered %d frames", rendered);
        if (m_pipeline) vkDestroyPipeline(m_context.Device(), m_pipeline, nullptr);
        m_pipeline = VK_NULL_HANDLE;
        m_binding.Shutdown();
        m_context.Shutdown();
    }

private:
    // VkPipeline: fixed-function state + vertex input descriptions; the layout comes from ShaderBinding
    void CreatePipeline() {
        VkDevice device = m_context.Device();
        const VkExtent2D extent = m_context.Extent();

        const auto vsCode = LoadBinaryFile(SHADER_DIR "/resource_binding.vs.spv");
        const auto psCode = LoadBinaryFile(SHADER_DIR "/resource_binding.ps.spv");

        auto makeShaderModule = [device](const std::vector<uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data());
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
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ps;
        stages[1].pName = "main";

        // Vertex input: binding 0 with a per-vertex stride of 20 bytes; attributes 0/1 = POSITION/COLOR
        VkVertexInputBindingDescription bindingDesc{};
        bindingDesc.binding = 0;
        bindingDesc.stride = sizeof(demo::Vertex);
        bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

        VkVertexInputAttributeDescription attrDescs[2]{};
        attrDescs[0].location = 0;
        attrDescs[0].binding = 0;
        attrDescs[0].format = VK_FORMAT_R32G32_SFLOAT;
        attrDescs[0].offset = offsetof(demo::Vertex, position);
        attrDescs[1].location = 1;
        attrDescs[1].binding = 0;
        attrDescs[1].format = VK_FORMAT_R32G32B32_SFLOAT;
        attrDescs[1].offset = offsetof(demo::Vertex, color);

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &bindingDesc;
        vertexInput.vertexAttributeDescriptionCount = 2;
        vertexInput.pVertexAttributeDescriptions = attrDescs;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // Negative-height viewport = the idiomatic Vulkan Y flip (HLSL clip space Y up, Vulkan NDC Y down)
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

        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_FALSE;
        depthStencil.depthWriteEnable = VK_FALSE;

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
        blend.attachmentCount = 1;
        blend.pAttachments = &blendAttachment;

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
        info.layout = m_binding.PipelineLayout(); // resource entry points come from ShaderBinding
        info.renderPass = m_context.RenderPass();
        info.subpass = 0;
        info.basePipelineHandle = VK_NULL_HANDLE;
        info.basePipelineIndex = -1;

        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
        LOG_INFO("VkPipeline created");

        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    void DrawFrame(float time) {
        const vk::Frame frame = m_context.BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
        }

        VkCommandBuffer cmd = frame.cmd;

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        VkClearValue clear{};
        clear.color.float32[0] = kClearColor[0];
        clear.color.float32[1] = kClearColor[1];
        clear.color.float32[2] = kClearColor[2];
        clear.color.float32[3] = kClearColor[3];

        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_context.RenderPass();
        pass.framebuffer = m_context.Framebuffer(frame.imageIndex);
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context.Extent();
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

        // How resources are bound is all inside ShaderBinding::Bind
        m_binding.Bind(cmd, time);

        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context.EndFrame(frame);
    }

    Window m_window;
    vk::Context m_context;
    demo::ShaderBinding m_binding;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
};

} // namespace

int main(int argc, char** argv) {
    try {
        ResourceBindingDemo demo;
        demo.Run(argc, argv);
        return 0;
    } catch (const std::exception& e) {
        LOG_ERROR("Exiting with exception: %s", e.what());
        return 1;
    }
}