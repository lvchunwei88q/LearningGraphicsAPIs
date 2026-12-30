// Vulkan compute_buffer_readback 入口点。
// 公共骨架位于 common/DemoRunner.h；本示例的代码就在同目录下：
//   ComputeReadbackResources.h —— 缓冲、描述符集、管线、一次性 dispatch/copy/fence/map/verify
//   ComputeBufferReadbackDemo.h —— 第 1 帧做一次性校验，之后显示 32x32 色块
#include <volk.h>

#include "VkContext.h"
#include "ComputeBufferReadbackDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ComputeBufferReadbackDemo>(argc, argv, "Vulkan Compute Buffer Readback");
}