// D3D12 最小三角形入口点。
// 所有公共骨架（命令行、窗口、context、帧循环、计时、异常）都在
// common/DemoRunner.h；示例本身位于同目录的 TriangleDemo.h。
#include "TriangleDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::TriangleDemo>(argc, argv, "D3D12 Minimal Triangle");
}