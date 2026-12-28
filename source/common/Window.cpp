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

    // ESC closes the window, exactly like the close button, by setting GLFW's should-close flag
    // inside the key callback. Both close paths are therefore observed during PollEvents(), which
    // lets DemoRunner tell that the frame about to be drawn is the last one (it arms --screenshot
    // on that frame only). Polling glfwGetKey directly would let ESC flip ShouldClose() between
    // frames, after the last frame had already been drawn without capture.
    glfwSetKeyCallback(m_window, [](GLFWwindow* window, int key, int /*scancode*/, int action,
                                    int /*mods*/) {
        if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS) {
            glfwSetWindowShouldClose(window, GLFW_TRUE);
        }
    });

    LOG_INFO("Window created: %dx%d \"%s\"", width, height, title);
}

bool Window::ShouldClose() const {
    if (!m_window) {
        return true;
    }
    return glfwWindowShouldClose(m_window) != 0;
}

void Window::PollEvents() const {
    glfwPollEvents();
}

} // namespace common