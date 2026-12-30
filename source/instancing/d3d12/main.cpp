// D3D12 instancing 入口点。
// 公共骨架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）位于
// common/DemoRunner.h；本示例的代码就在同目录下：
//   InstancingResources.h —— 一次性创建（根签名、PSO、立方体缓冲、生成的 125 个实例）
//   InstancingDemo.h      —— 每帧更新常量并调用一次 DrawIndexedInstanced
#include "InstancingDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::InstancingDemo>(argc, argv, "D3D12 Instancing");
}