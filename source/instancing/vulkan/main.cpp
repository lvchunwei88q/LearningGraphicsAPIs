// Vulkan instancing 入口点。
// 公共骨架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）位于
// common/DemoRunner.h；本示例的代码就在同目录下：
//   InstancingResources.h —— 一次性创建（render pass、深度、立方体缓冲、125 个实例、管线）
//   InstancingDemo.h      —— 每帧更新常量并录制命令
#include <volk.h>

#include "VkContext.h"
#include "InstancingDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::InstancingDemo>(argc, argv, "Vulkan Instancing");
}