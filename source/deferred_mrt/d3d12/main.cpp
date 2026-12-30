// D3D12 deferred_mrt 入口点。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例的代码就在本文件旁边：
//   DeferredMrtResources.h —— 一次性设置（两套根签名/PSO、albedo + normal + depth G-buffer、RTV/DSV/SRV 堆、立方体缓冲）
//   DeferredMrtDemo.h      —— 逐帧录制：pass 1 立方体 -> G-buffer MRT + 深度，pass 2 全屏光照/深度可视化 -> 后备缓冲
#include "DeferredMrtDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::DeferredMrtDemo>(argc, argv, "D3D12 Deferred MRT");
}