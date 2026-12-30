// Vulkan resource_states 入口点。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例的代码就在本文件旁边：
//   ResourceStatesResources.h —— 一次性设置（scene render pass、offscreen/copyTarget/depth 图像 + 视图、采样器、display/compute 描述符集、3 个 pipeline、立方体缓冲）
//   ResourceStatesDemo.h      —— 逐帧录制：scene -> [STATE 1] display 1 -> [STATE 2] copy -> [STATE 3] compute UAV -> [STATE 4] display 2 -> [STATE 5]
#include <volk.h>

#include "VkContext.h"
#include "ResourceStatesDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ResourceStatesDemo>(argc, argv, "Vulkan Resource States");
}