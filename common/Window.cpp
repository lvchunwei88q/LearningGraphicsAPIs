#include "Window.h"

#include <stdexcept>

#include "Log.h"

namespace common {

namespace {
bool g_glfwInitialized = false;
}

Window::~Window() {
    if (m_window) {
        glfwDestroyWindow(m_window);
        m_window = nullptr;
    }
    if (g_glfwInitialized) {
        glfwTerminate();
        g_glfwInitialized = false;
    }
}

void Window::Create(int width, int height, const char* title) {
    if (!g_glfwInitialized) {
        if (!glfwInit()) {
            throw std::runtime_error("glfwInit 失败");
        }
        g_glfwInitialized = true;
    }

    // 关键：不要 OpenGL 上下文。两个后端都用各自的原生 API
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    // 固定大小，避免 Vulkan 交换链重建
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);

    m_window = glfwCreateWindow(width, height, title, nullptr, nullptr);
    if (!m_window) {
        throw std::runtime_error("glfwCreateWindow 失败");
    }
    m_width = width;
    m_height = height;

    LOG_INFO("窗口创建完成：%dx%d \"%s\"", width, height, title);
}

bool Window::ShouldClose() const {
    if (!m_window) {
        return true;
    }
    // ESC 也能退出，调试方便
    if (glfwGetKey(m_window, GLFW_KEY_ESCAPE) == GLFW_PRESS) {
        return true;
    }
    return glfwWindowShouldClose(m_window) != 0;
}

void Window::PollEvents() const {
    glfwPollEvents();
}

} // namespace common
