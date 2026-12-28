// ---------------------------------------------------------------------------
// Minimal Vulkan: VkPipelineLayout + VkPipeline (PSO) + draw one triangle
//
// The "you still cannot draw anything after creating it" boilerplate — instance / validation layers / surface /
// device / swap chain / render pass / framebuffers / command buffers / synchronization — has been moved to
// common/vulkan/VkContext.h, so all that remains here are the two steps really worth studying:
//
//   1. VkPipelineLayout   <-> ID3D12RootSignature in D3D12
//   2. VkPipeline         <-> ID3D12PipelineState (PSO) in D3D12
//   3. Recording commands   vkCmdDraw
//
// Dependencies:
//   * GLFW: open the window + create the VkSurfaceKHR (glfwCreateWindowSurface)
//   * volk: function pointer loader — Vulkan entry points are not simply linked against a lib;
//           function pointers are fetched one by one from vulkan-1.dll at runtime (already done in VkContext::Init)
// ---------------------------------------------------------------------------

// Note the include order: pull in volk.h first (it includes vulkan.h internally),
// and only afterwards does glfw3.h declare Vulkan helpers such as glfwCreateWindowSurface.
// VkContext.h already guarantees this; Windows.h is kept here only to mirror the D3D12 version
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

        // Window + instance + device + swap chain + render pass + sync in one call (details in VkContext.cpp)
        m_window.Create(kWindowWidth, kWindowHeight, "Vulkan Minimal Triangle");
        m_context.Init(m_window);

        CreatePipeline();

        int rendered = 0;
        LOG_INFO("Rendering started: ESC / close the window to exit%s", options.frames > 0 ? " (frame-limited mode)" : "");
        while (!ShouldQuit(options, rendered, m_window)) {
            m_window.PollEvents();
            DrawFrame();
            ++rendered;
        }

        m_context.WaitIdle();
        LOG_INFO("Rendered %d frames", rendered);
        DestroyPipeline();
        m_context.Shutdown();
    }

private:
    // =======================================================================
    // 1~2. Pipeline (Vulkan's PSO): fields map one-to-one to D3D12_GRAPHICS_PIPELINE_STATE_DESC.
    //      Note Vulkan splits it into VkPipelineLayout (= root signature) + VkPipeline (= state bundle)
    // =======================================================================
    void CreatePipeline() {
        VkDevice device = m_context.Device();
        const VkExtent2D extent = m_context.Extent();

        // 1.1 Read SPIR-V (just like D3D12 reads .cso: both are blobs of bytes)
        const auto vsCode = LoadBinaryFile(SHADER_DIR "/triangle.vs.spv");
        const auto psCode = LoadBinaryFile(SHADER_DIR "/triangle.ps.spv");

        auto makeShaderModule = [device](const std::vector<uint8_t>& code) {
            VkShaderModuleCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            info.codeSize = code.size();
            info.pCode = reinterpret_cast<const uint32_t*>(code.data()); // must be 4-byte aligned SPIR-V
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
        stages[0].pName = "main"; // dxc renamed it to this with -fspv-entrypoint-name=main
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ps;
        stages[1].pName = "main";

        // 2.1 Vertex input: completely empty. Vertices are generated from SV_VertexID (the HLSL has no input parameters)
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        // 2.2 Viewport and scissor. A negative height is the idiomatic Vulkan Y flip:
        //     HLSL/D3D clip space has Y up while Vulkan NDC has Y down; flipping once makes both windows identical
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

        // 2.3 Rasterization
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.depthClampEnable = VK_FALSE;
        raster.rasterizerDiscardEnable = VK_FALSE;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE; // same as the D3D12 version: draw both sides
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.depthBiasEnable = VK_FALSE;
        raster.lineWidth = 1.0f;

        // 2.4 Multisampling
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        // 2.5 Depth/stencil: no depth buffer, all off
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = VK_FALSE;
        depthStencil.depthWriteEnable = VK_FALSE;

        // 2.6 Blending: none, just overwrite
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

        // 1.2 Pipeline layout = D3D12's root signature. No parameters here, so an empty layout
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &m_pipelineLayout));

        // 2.7 Assemble VkPipeline (= PSO)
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
        LOG_INFO("VkPipeline created (VS %zu bytes, PS %zu bytes)", vsCode.size(), psCode.size());

        // Shader modules can be destroyed once they are baked into the pipeline
        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, ps, nullptr);
    }

    // =======================================================================
    // Per frame: wait on fence/acquire image -> record -> submit/present
    // =======================================================================
    void DrawFrame() {
        const vk::Frame frame = m_context.BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // swap chain invalid, skip this frame (does not happen with a fixed-size window)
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

        // Begin the render pass: besides clearing and attachments, it also switches the image to the COLOR_ATTACHMENT layout
        // (in D3D12 this step is a hand-written ResourceBarrier + ClearRenderTargetView)
        VkRenderPassBeginInfo pass{};
        pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        pass.renderPass = m_context.RenderPass();
        pass.framebuffer = m_context.Framebuffer(frame.imageIndex);
        pass.renderArea.offset = {0, 0};
        pass.renderArea.extent = m_context.Extent();
        pass.clearValueCount = 1;
        pass.pClearValues = &clear;

        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline); // bind the PSO
        vkCmdDraw(cmd, 3, 1, 0, 0); // 3 vertices
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
    }

    // The pipeline belongs to the demo; destruction order is the reverse of creation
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
        LOG_ERROR("Exiting with exception: %s", e.what());
        return 1;
    }
}