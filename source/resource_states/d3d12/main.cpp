// D3D12 resource_states 入口点。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例的代码就在本文件旁边：
//   ResourceStatesResources.h —— 一次性设置（3 个根签名、3 个 PSO、offscreen/copyTarget/depth 纹理、RTV/DSV/SRV/UAV 堆、立方体缓冲）
//   ResourceStatesDemo.h      —— 逐帧录制：scene -> display 1 -> copy -> compute UAV -> display 2，带显式 [STATE] barrier
#include "ResourceStatesDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ResourceStatesDemo>(argc, argv, "D3D12 Resource States");
}