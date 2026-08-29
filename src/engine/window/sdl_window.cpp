#include "sdl_window.hpp"

#include "log.hpp"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_init.h>

#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
    // SDL_Init / SDL_Quit 作用于整个进程。多个 SDLWindow 实例（或外部代码）可能同时使用
    // SDL，因此用引用计数保证：只有第一个使用者负责 Init，最后一个使用者才 Quit。
    std::mutex &sdlMutex()
    {
        static std::mutex mutex{};
        return mutex;
    }

    int &sdlRefCount()
    {
        static int count{0};
        return count;
    }

    // 记录 Init 是否由本类发起：若进入时 video 子系统已被外部初始化，就不该由我们 Quit。
    bool &sdlInitOwned()
    {
        static bool owned{false};
        return owned;
    }

    void acquireSDL()
    {
        const std::lock_guard<std::mutex> guard{sdlMutex()};

        if (sdlRefCount() == 0 && SDL_WasInit(SDL_INIT_VIDEO) == 0)
        {
            if (!SDL_Init(SDL_INIT_VIDEO))
            {
                throw std::runtime_error{"SDL_Init(SDL_INIT_VIDEO) failed: " + std::string{SDL_GetError()}};
            }
            sdlInitOwned() = true;
        }
        ++sdlRefCount();
    }

    void releaseSDL() noexcept
    {
        const std::lock_guard<std::mutex> guard{sdlMutex()};

        if (sdlRefCount() == 0)
        {
            return;
        }

        if (--sdlRefCount() == 0 && sdlInitOwned())
        {
            SDL_Quit();
            sdlInitOwned() = false;
        }
    }

    std::runtime_error makeSDLError(const std::string &what)
    {
        return std::runtime_error{what + ": " + std::string{SDL_GetError()}};
    }
} // namespace

// ---------------------------------------------------------------------------
// 构造 / 析构 / 移动
// ---------------------------------------------------------------------------

SDLWindow::SDLWindow(const SDLWindowCreateInfo &info)
{
    create(info);
}

SDLWindow::~SDLWindow() noexcept
{
    destroy();
}

SDLWindow::SDLWindow(SDLWindow &&other) noexcept
    : m_window{std::exchange(other.m_window, nullptr)},
      m_windowId{std::exchange(other.m_windowId, SDL_WindowID{0})},
      m_eventCallback{std::move(other.m_eventCallback)},
      m_pendingWidth{std::exchange(other.m_pendingWidth, 0)},
      m_pendingHeight{std::exchange(other.m_pendingHeight, 0)},
      m_vSync{std::exchange(other.m_vSync, false)},
      m_shouldClose{std::exchange(other.m_shouldClose, false)},
      m_sizeChanged{std::exchange(other.m_sizeChanged, false)}
{
}

SDLWindow &SDLWindow::operator=(SDLWindow &&other) noexcept
{
    if (this != &other)
    {
        destroy();

        m_window = std::exchange(other.m_window, nullptr);
        m_windowId = std::exchange(other.m_windowId, SDL_WindowID{0});
        m_eventCallback = std::move(other.m_eventCallback);
        m_pendingWidth = std::exchange(other.m_pendingWidth, 0);
        m_pendingHeight = std::exchange(other.m_pendingHeight, 0);
        m_vSync = std::exchange(other.m_vSync, false);
        m_shouldClose = std::exchange(other.m_shouldClose, false);
        m_sizeChanged = std::exchange(other.m_sizeChanged, false);
    }
    return *this;
}

void SDLWindow::create(const SDLWindowCreateInfo &info)
{
    acquireSDL();

    // SDL_WINDOW_VULKAN 会让 SDL_CreateWindow 内部自动加载 loader，但这样做失败时只有一句
    // 笼统报错。显式加载一次可拿到明确的 loader 缺失信息；SDL 内部有计数，
    // 必须与 destroy() 里的 SDL_Vulkan_UnloadLibrary() 配对。
    if (!SDL_Vulkan_LoadLibrary(nullptr))
    {
        releaseSDL();
        throw makeSDLError("SDL_Vulkan_LoadLibrary failed");
    }

    SDL_WindowFlags flags{SDL_WINDOW_VULKAN};
    if (info.resizable)
    {
        flags |= SDL_WINDOW_RESIZABLE;
    }
    if (info.fullscreen)
    {
        flags |= SDL_WINDOW_FULLSCREEN;
    }
    if (info.highPixelDensity)
    {
        flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
    }

    m_window = SDL_CreateWindow(
        info.title != nullptr ? info.title : "SDL Window",
        static_cast<int>(info.width),
        static_cast<int>(info.height),
        flags);

    if (!m_window)
    {
        const std::string message{"SDL_CreateWindow failed: " + std::string{SDL_GetError()}};
        SDL_Vulkan_UnloadLibrary();
        releaseSDL();
        throw std::runtime_error{message};
    }

    m_windowId = SDL_GetWindowID(m_window);
    m_vSync = info.vSync;
    m_shouldClose = false;
    m_sizeChanged = false;

    int width{};
    int height{};
    if (SDL_GetWindowSizeInPixels(m_window, &width, &height))
    {
        m_pendingWidth = width;
        m_pendingHeight = height;
    }

    LOG_INFO("Window '{}' created: {}x{} pixels (display scale {:.2f})",
             info.title != nullptr ? info.title : "SDL Window",
             m_pendingWidth,
             m_pendingHeight,
             displayScale());
}

void SDLWindow::destroy() noexcept
{
    if (!m_window)
    {
        return;
    }

    SDL_DestroyWindow(m_window);
    m_window = nullptr;
    m_windowId = 0;

    // 顺序要求：SDL 文档指出所有窗口必须先销毁，再卸载 Vulkan loader。
    SDL_Vulkan_UnloadLibrary();

    releaseSDL();
}

// ---------------------------------------------------------------------------
// 事件
// ---------------------------------------------------------------------------

void SDLWindow::pollEvents()
{
    SDL_Event event{};
    while (SDL_PollEvent(&event))
    {
        switch (event.type)
        {
        case SDL_EVENT_QUIT:
            m_shouldClose = true;
            break;

        case SDL_EVENT_TERMINATING:
            // Android/iOS：进程即将被销毁，没有机会再做清理，直接结束主循环
            m_shouldClose = true;
            break;

        case SDL_EVENT_LOW_MEMORY:
            LOG_WARN("System reported low memory");
            break;

        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            LOG_INFO("Application is entering background");
            break;

        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            if (event.window.windowID == m_windowId)
            {
                m_shouldClose = true;
            }
            break;

        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (event.window.windowID == m_windowId)
            {
                m_pendingWidth = event.window.data1;
                m_pendingHeight = event.window.data2;
                m_sizeChanged = true;
            }
            break;

        default:
            break;
        }

        if (m_eventCallback)
        {
            m_eventCallback(event);
        }
    }
}

bool SDLWindow::shouldClose() const noexcept
{
    return m_shouldClose;
}

void SDLWindow::setShouldClose(const bool close) noexcept
{
    m_shouldClose = close;
}

void SDLWindow::setEventCallback(EventCallback callback)
{
    m_eventCallback = std::move(callback);
}

// ---------------------------------------------------------------------------
// 尺寸 / 显示
// ---------------------------------------------------------------------------

int SDLWindow::pixelWidth() const noexcept
{
    int width{};
    int height{};
    if (m_window)
    {
        SDL_GetWindowSizeInPixels(m_window, &width, &height);
    }
    return width;
}

int SDLWindow::pixelHeight() const noexcept
{
    int width{};
    int height{};
    if (m_window)
    {
        SDL_GetWindowSizeInPixels(m_window, &width, &height);
    }
    return height;
}

bool SDLWindow::consumePixelSizeChange(int &outWidth, int &outHeight) noexcept
{
    if (!m_sizeChanged)
    {
        return false;
    }

    m_sizeChanged = false;
    outWidth = m_pendingWidth;
    outHeight = m_pendingHeight;
    return true;
}

float SDLWindow::displayScale() const noexcept
{
    return m_window ? SDL_GetWindowDisplayScale(m_window) : 1.0F;
}

// ---------------------------------------------------------------------------
// 属性
// ---------------------------------------------------------------------------

void SDLWindow::setTitle(const char *title)
{
    if (m_window && !SDL_SetWindowTitle(m_window, title != nullptr ? title : ""))
    {
        LOG_WARN("Failed to set window title: {}", SDL_GetError());
    }
}

void SDLWindow::setResizable(const bool resizable)
{
    if (m_window && !SDL_SetWindowResizable(m_window, resizable))
    {
        LOG_WARN("Failed to set window resizable={}: {}", resizable, SDL_GetError());
    }
}

void SDLWindow::setFullscreen(const bool fullscreen)
{
    if (m_window && !SDL_SetWindowFullscreen(m_window, fullscreen))
    {
        LOG_WARN("Failed to set window fullscreen={}: {}", fullscreen, SDL_GetError());
    }
}

// ---------------------------------------------------------------------------
// Vulkan 集成
// ---------------------------------------------------------------------------

std::vector<const char *> SDLWindow::getVulkanInstanceExtensions() const
{
    Uint32 count{0};
    // 返回的数组由 SDL 持有，不要释放；只要窗口 / loader 还活着就一直有效
    const char *const *names{SDL_Vulkan_GetInstanceExtensions(&count)};
    if (!names)
    {
        throw makeSDLError("SDL_Vulkan_GetInstanceExtensions failed");
    }

    std::vector<const char *> extensions{};
    extensions.reserve(count);
    for (Uint32 i{0}; i < count; ++i)
    {
        extensions.push_back(names[i]);
    }

    LOG_DEBUG("Vulkan instance extensions required by SDL: {}", count);
    for (const char *name : extensions)
    {
        LOG_DEBUG("  {}", name);
    }

    return extensions;
}

VkSurfaceKHR SDLWindow::createVulkanSurface(const VkInstance instance) const
{
    VkSurfaceKHR surface{VK_NULL_HANDLE};
    if (!SDL_Vulkan_CreateSurface(m_window, instance, nullptr, &surface))
    {
        throw makeSDLError("SDL_Vulkan_CreateSurface failed");
    }
    return surface;
}

bool SDLWindow::vSyncEnabled() const noexcept
{
    return m_vSync;
}

SDL_Window *SDLWindow::nativeHandle() const noexcept
{
    return m_window;
}

SDL_WindowID SDLWindow::windowId() const noexcept
{
    return m_windowId;
}
