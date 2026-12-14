// 窗口：GLFW 只用来开窗口和收输入，不创建任何图形上下文
// D3D12 需要 HWND，Vulkan 需要 VkSurfaceKHR（由 GLFW 帮忙建），所以这层能两边共用
#pragma once

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
// GLFW_EXPOSE_NATIVE_WIN32 之后才能拿到 glfwGetWin32Window
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include <windows.h>

namespace common {

class Window {
public:
    Window() = default;
    ~Window();

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    // 固定大小、不可缩放：省掉交换链重建的所有样板代码
    void Create(int width, int height, const char* title);

    bool ShouldClose() const;  // 点关闭按钮 或 按 ESC
    void PollEvents() const;

    GLFWwindow* Native() const { return m_window; }
    HWND        Handle() const { return glfwGetWin32Window(m_window); } // D3D12 用

    int Width() const { return m_width; }
    int Height() const { return m_height; }

private:
    GLFWwindow* m_window = nullptr;
    int m_width = 0;
    int m_height = 0;
};

} // namespace common
