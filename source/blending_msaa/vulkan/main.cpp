// Vulkan blending_msaa 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；示例代码与本文件同级：
//   BlendingMsaaResources.h — 一次性设置：4x MSAA 颜色/深度目标、resolved 图像、离屏 render pass、
//                             立方体/四边形缓冲、不透明 + 透明 MSAA 管线（一对着色器）+ present 管线
//   BlendingMsaaDemo.h      — 逐帧录制：不透明立方体 -> 透明四边形远->近 -> resolve -> present
#include <volk.h>
#include "VkContext.h"
#include "BlendingMsaaDemo.h"
#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::BlendingMsaaDemo>(argc, argv, "Vulkan Blending and MSAA");
}