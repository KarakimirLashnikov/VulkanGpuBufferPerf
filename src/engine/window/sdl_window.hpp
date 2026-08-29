#pragma once

// 必须在 SDL_vulkan.h 之前包含：SDL_vulkan.h 检测到 VULKAN_CORE_H_ 后会跳过自身的
// VkInstance / VkSurfaceKHR typedef，否则同一 TU 里会出现两套（可能不兼容的）定义。
#include <vulkan/vulkan_core.h>

#include <SDL3/SDL_video.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdint>
#include <functional>
#include <vector>

inline namespace v3
{
    struct SDLWindowCreateInfo
    {
        const char *title{"SDL Window"};
        uint32_t width{1280};
        uint32_t height{720};
        /**
         * @brief 垂直同步偏好。
         *
         * 注意：VSync 本身不是窗口属性，而是交换链的 present mode。窗口只负责保存该偏好，
         * 由 VulkanContext 在创建交换链时映射到 VK_PRESENT_MODE_FIFO_KHR（开）
         * 或 MAILBOX / IMMEDIATE（关）。
         */
        bool vSync{false};
        bool resizable{false};
        bool fullscreen{false};
        /** @brief 高 DPI 后缓冲，桌面端 Retina 与移动端都应开启。 */
        bool highPixelDensity{true};
    };

    /**
     * @brief 基于 SDL3 的 Vulkan 窗口。
     *
     * 生命周期：构造时引用计数式地 SDL_Init(SDL_INIT_VIDEO) 并加载 Vulkan loader，
     * 析构时 SDL_DestroyWindow + SDL_Vulkan_UnloadLibrary + 引用计数归零才 SDL_Quit。
     * 因此允许同时存在多个实例，也不会把外部代码已初始化的 SDL 提前关掉。
     *
     * !!! 析构顺序 !!!
     * 析构会卸载 Vulkan loader。SDL 文档明确警告："Once the library has actually been
     * unloaded, if any Vulkan instances remain, they will likely crash the program."
     * 因此必须先销毁 VkSurfaceKHR / VkInstance 等 Vulkan 对象，再让 SDLWindow 析构
     * （典型做法：把 VulkanContext 声明在 SDLWindow 之前，或显式先 reset）。
     *
     * 线程要求：SDL 的窗口与事件 API 只能在主线程调用（SDL 文档明确标注
     * "This function should only be called on the main thread"）。
     */
    class SDLWindow
    {
    public:
        using EventCallback = std::function<void(const SDL_Event &)>;

        explicit SDLWindow(const SDLWindowCreateInfo &info);
        ~SDLWindow() noexcept;

        SDLWindow(const SDLWindow &) = delete;
        SDLWindow &operator=(const SDLWindow &) = delete;
        SDLWindow(SDLWindow &&other) noexcept;
        SDLWindow &operator=(SDLWindow &&other) noexcept;

        /**
         * @brief 泵取事件队列并处理窗口相关状态（关闭请求、像素尺寸变化）。
         *
         * 每个事件都会先被内部处理，再原样转发给 setEventCallback 注册的回调，
         * 因此输入处理可以在应用层完成而无需改动本类。
         */
        void pollEvents();

        bool shouldClose() const noexcept;
        void setShouldClose(bool close = true) noexcept;

        /** @brief 可绘制区域尺寸（像素），用于交换链与视口；高 DPI 下大于窗口逻辑尺寸。 */
        int pixelWidth() const noexcept;
        int pixelHeight() const noexcept;

        /**
         * @brief 取出自上次调用以来发生的像素尺寸变化。
         * @return true 表示尺寸变过，此时应重建交换链。
         */
        bool consumePixelSizeChange(int &outWidth, int &outHeight) noexcept;

        /** @brief 内容显示缩放（像素密度 × 显示器内容缩放），用于 UI 布局。 */
        float displayScale() const noexcept;

        void setTitle(const char *title);
        void setResizable(bool resizable);
        void setFullscreen(bool fullscreen);

        void setEventCallback(EventCallback callback);

        /** @brief 创建 VkInstance 所需的平台相关扩展名。数组由 SDL 持有，指针长期有效。 */
        std::vector<const char *> getVulkanInstanceExtensions() const;
        /** @brief 为本窗口创建 VkSurfaceKHR，返回的句柄需由调用方销毁。 */
        VkSurfaceKHR createVulkanSurface(VkInstance instance) const;

        bool vSyncEnabled() const noexcept;
        SDL_Window *nativeHandle() const noexcept;
        SDL_WindowID windowId() const noexcept;

    private:
        void create(const SDLWindowCreateInfo &info);
        void destroy() noexcept;

        SDL_Window *m_window{};
        SDL_WindowID m_windowId{};
        EventCallback m_eventCallback{};
        int m_pendingWidth{};
        int m_pendingHeight{};
        bool m_vSync{};
        bool m_shouldClose{};
        bool m_sizeChanged{};
    };
}
