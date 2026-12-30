// ---------------------------------------------------------------------------
// [计算缓冲回读] Vulkan 示例 —— 逐帧录制
//
// 有意思的部分只发生一次，在第一次 DrawFrame 时：
//   ComputeBufferReadbackResources::RunValidation() 录制并提交 compute dispatch、
//   缓冲屏障、vkCmdCopyBuffer 到主机可见的暂存缓冲，等一个 VkFence，映射它，然后把 1024 个
//   float4 结果和 CPU 参考值比较（容差 0）。它的结果决定 ExitOk()。
//
// 之后每一帧只是用全屏三角形（compute_readback_present.hlsl）把已经校验过的输出缓冲画成
// 32x32 的色块，走 VkContext 自带的 render pass。
// 输出缓冲在那次一次性校验之后就不再被写入，所以呈现 pass 只在片元阶段把它绑定为只读存储缓冲；
// 没有逐帧计算、没有逐帧屏障、也没有逐帧回读。画面故意是静态的
// （--freeze-time 在视觉上没有影响），这样截图可复现，校验结果也和帧时机无关。
//
// --expect-failure（负向对照）：
//   ConfigureExpectFailure(true) 会让第一次 DrawFrame 推入 breakLastElement = 1，告诉着色器
//   在最后一个元素的 X 通道上省掉最后的 +1。回读比较必须精确报出那处不匹配
//   （第 1023 个元素，通道 0，差值 -1.0）并返回非零退出码；IsFinished() 在首帧之后就结束运行，
//   这样负向对照不需要 --frames 也能及时退出。
// ---------------------------------------------------------------------------
#pragma once

#include <windows.h>

#include <volk.h>

#include "VkContext.h"

#include <cstdint>

#include "AppCommon.h"
#include "CommonConfig.h"
#include "Log.h"
#include "VkCheck.h"
#include "ComputeReadbackResources.h"

namespace demo {

class ComputeBufferReadbackDemo {
public:
    // 当解析到 --expect-failure 时，由 DemoRunner 在 Init 之后、第一次 DrawFrame 之前调用。
    // 此时 GPU 侧还没跑任何东西，所以存下这个标志就够了。
    void ConfigureExpectFailure(bool expectFailure) {
        m_expectFailure = expectFailure;
        if (m_expectFailure) {
            LOG_INFO("[ComputeReadback] --expect-failure: negative control enabled; the shader will drop +1 on the last element's X channel and the run must exit non-zero");
        }
    }

    void Init(vk::Context& context) {
        m_context = &context;
        m_resources.Init(context);
    }

    void DrawFrame(vk::Context&, const common::FrameInfo&) {
        // 一次性的 GPU 计算 + 回读 + 数值校验在首帧执行，此时 DemoRunner 已经把 --expect-failure
        // 传进来（ConfigureExpectFailure），而输出缓冲还没呈现。这是 compute 着色器唯一运行的地方。
        if (!m_resources.ValidationRan()) {
            m_resources.RunValidation(m_expectFailure);
        }
        RenderPresentFrame();
    }

    // 由 DemoRunner 在 WaitIdle() 之后调用；这里只释放 demo 自己持有的资源。
    void Shutdown(vk::Context&) {
        m_resources.Shutdown();
        m_context = nullptr;
    }

    // --expect-failure 是负向对照：回读检查本来就该失败，所以呈现完第一帧就停下，
    // 不用等 --frames 或窗口关闭。正常运行则一直保持到 --frames 到达或用户关闭窗口。
    bool IsFinished() const { return m_expectFailure && m_resources.ValidationRan(); }

    // 只有在正常回读校验中 1024 个元素全部匹配时才为 true。对 --expect-failure 它永远是 false，
    // 这样 DemoRunner 会返回退出码 1（故意造成的不匹配不能被当成成功）。
    bool ExitOk() const { return m_resources.ExitOk(); }

private:
    void RenderPresentFrame() {
        const vk::Frame frame = m_context->BeginFrame();
        if (frame.cmd == VK_NULL_HANDLE) {
            return; // 交换链无效，跳过这一帧（固定大小窗口不会发生）
        }

        const VkExtent2D extent = m_context->Extent();
        VkCommandBuffer cmd = frame.cmd;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

        // VkContext 自带的 render pass：颜色附件 = 交换链格式，loadOp CLEAR = kClearColor，
        // initialLayout UNDEFINED，finalLayout PRESENT_SRC_KHR，所以后台缓冲不需要手动屏障
        // （D3D12 里要手动做 PRESENT -> RENDER_TARGET -> PRESENT）。
        VkClearValue backBufferClear{};
        backBufferClear.color.float32[0] = common::kClearColor[0];
        backBufferClear.color.float32[1] = common::kClearColor[1];
        backBufferClear.color.float32[2] = common::kClearColor[2];
        backBufferClear.color.float32[3] = common::kClearColor[3];

        VkRenderPassBeginInfo presentPass{};
        presentPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        presentPass.renderPass = m_context->RenderPass();
        presentPass.framebuffer = m_context->Framebuffer(frame.imageIndex);
        presentPass.renderArea.offset = {0, 0};
        presentPass.renderArea.extent = extent;
        presentPass.clearValueCount = 1;
        presentPass.pClearValues = &backBufferClear;

        vkCmdBeginRenderPass(cmd, &presentPass, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipeline());

        // 呈现 set 0 的 binding 0：已校验的输出缓冲，作为只读存储缓冲
        // （D3D12：根描述符表里堆条目 [2] 处的输出 SRV）。
        const VkDescriptorSet presentSet = m_resources.PresentDescriptorSet();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_resources.PresentPipelineLayout(),
                                0, 1, &presentSet, 0, nullptr);

        // 没有顶点或索引缓冲：VSMain 从 gl_VertexIndex 0..2 构造全屏三角形
        // （D3D12：IASetPrimitiveTopology(TRIANGLELIST) + DrawInstanced(3, 1, 0, 0)）。
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        VK_CHECK(vkEndCommandBuffer(cmd));
        m_context->EndFrame(frame);
    }

    vk::Context* m_context = nullptr; // 由 DemoRunner 持有（比 demo 活得更久）
    ComputeBufferReadbackResources m_resources;
    bool m_expectFailure = false;
};

} // namespace demo