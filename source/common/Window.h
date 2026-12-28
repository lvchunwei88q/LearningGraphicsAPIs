// Window: GLFW is only used to open a window and receive input; it creates no graphics context.
// D3D12 needs an HWND, Vulkan needs a VkSurfaceKHR (which GLFW helps create), so this layer is shared by both.
#pragma once

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
// glfwGetWin32Window is only available after defining GLFW_EXPOSE_NATIVE_WIN32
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

    // Fixed size, not resizable: skips all the boilerplate of swap chain recreation
    void Create(int width, int height, const char* title);

    bool ShouldClose() const;  // close button clicked or ESC pressed
    void PollEvents() const;

    GLFWwindow* Native() const { return m_window; }
    HWND        Handle() const { return glfwGetWin32Window(m_window); } // for D3D12

    int Width() const { return m_width; }
    int Height() const { return m_height; }

private:
    GLFWwindow* m_window = nullptr;
    int m_width = 0;
    int m_height = 0;
};

} // namespace common