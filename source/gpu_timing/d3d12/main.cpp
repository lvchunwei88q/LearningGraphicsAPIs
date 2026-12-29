// D3D12 gpu_timing 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例的代码就在本文件旁边：
//   GpuTimingResources.h —— depth_test 立方体场景 + D3D12 时间戳查询堆 / 回读缓冲
//   GpuTimingDemo.h      —— 逐帧录制、WaitForGpu + 回读，并每渲染一帧打印一次
//                          "[TIMING] frame=<N> ms=<value>"
#include "GpuTimingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::GpuTimingDemo>(argc, argv, "D3D12 GPU Timing");
}