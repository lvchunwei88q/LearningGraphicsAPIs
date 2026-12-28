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
            throw std::runtime_error("glfwInit failed");
        }
        g_glfwInitialized = true;
    }

    // Key point: no OpenGL context. Both backends use their own native API
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    // Fixed size, avoiding Vulkan swap chain recreation
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);

    m_window = glfwCreateWindow(width, height, title, nullptr, nullptr);
    if (!m_window) {
        throw std::runtime_error("glfwCreateWindow failed");
    }
    m_width = width;
    m_height = height;

    LOG_INFO("Window created: %dx%d \"%s\"", width, height, title);
}

bool Window::ShouldClose() const {
    if (!m_window) {
        return true;
    }
    // ESC also exits, handy for debugging
    if (glfwGetKey(m_window, GLFW_KEY_ESCAPE) == GLFW_PRESS) {
        return true;
    }
    return glfwWindowShouldClose(m_window) != 0;
}

void Window::PollEvents() const {
    glfwPollEvents();
}

} // namespace common