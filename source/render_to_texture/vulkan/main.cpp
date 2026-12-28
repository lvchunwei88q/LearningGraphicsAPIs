// Vulkan render_to_texture 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；示例代码与本文件同级：
//   RenderToTextureResources.h — 一次性创建（离屏 pass/目标、立方体缓冲、采样器、描述符、管线）
//   RenderToTextureDemo.h      — 逐帧两 pass 录制（立方体 -> 离屏、屏障、全屏 present、屏障）
#include <volk.h>

#include "VkContext.h"
#include "RenderToTextureDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::RenderToTextureDemo>(argc, argv, "Vulkan Render To Texture");
}