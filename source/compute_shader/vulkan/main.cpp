// Vulkan compute_shader 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；示例代码与本文件同级：
//   ComputeShaderResources.h — 一次性创建（storage/sampled 图像、采样器、compute + present 集、管线）
//   ComputeShaderDemo.h      — 逐帧录制（dispatch -> 屏障 -> 全屏 present -> 屏障）
#include <volk.h>

#include "VkContext.h"
#include "ComputeShaderDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ComputeShaderDemo>(argc, argv, "Vulkan Compute Shader");
}