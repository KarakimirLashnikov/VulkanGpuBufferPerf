#pragma once

#include <volk.h>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan_raii.hpp>

#include <functional>
#include <vector>
#include <cstdint>

inline namespace vk1_1
{
    using GetVkSurfaceExtensionFunc = std::function<std::vector<const char*>(void)>;
    using CreateVkSurfaceFunc = std::function<VkSurfaceKHR(VkInstance)>;

    struct ContextCreateInfo
    {
        const char *appName{"VK1.1 App"};
        uint32_t appVersion{vk::makeVersion(1, 0, 0)};
        uint32_t maxQueryItemCount{32};
        GetVkSurfaceExtensionFunc getSurfaceExtensionFunc{};
        CreateVkSurfaceFunc createSurfaceFunc{};
        bool enableValidationLayer{true};
        bool headless{false};
    };

    class VulkanContext
    {
    public:
        VulkanContext(const ContextCreateInfo &info);
        ~VulkanContext() noexcept;
        VulkanContext(VulkanContext &&) noexcept = default;
        VulkanContext &operator=(VulkanContext &&) noexcept = default;

    private:
        struct FrameSlot
        {
            vk::raii::DescriptorPool descriptorPool{nullptr};
            vk::raii::CommandBuffer commandBuffer{nullptr};
            vk::raii::Fence frameFence{nullptr};
            vk::raii::Semaphore renderFinishedSemaphore{nullptr};

            std::vector<uint64_t> timestampQueries{};
            std::vector<uint64_t> pipelineStatisticQueries{};
            std::vector<uint64_t> occlusionQueries{};
        };

        struct VmaAllocatorDeleter
        {
            inline void operator() (VmaAllocator* p) {
                if (p) {
                    vmaDestroyAllocator(*p);
                    p = nullptr;
                }
            }
        };

        struct SwapchainImage
        {
            vk::Image image{};
            vk::raii::ImageView imageView{nullptr};
            vk::raii::Semaphore availableSemaphore{nullptr};
        };

    private:
        vk::raii::Instance m_instance{nullptr};
        vk::raii::SurfaceKHR m_surface{nullptr};
        vk::raii::PhysicalDevice m_physicalDevice{nullptr};
        vk::raii::Device m_device{nullptr};
        std::unique_ptr<VmaAllocator, VmaAllocatorDeleter> m_allocator{nullptr};
        vk::raii::SwapchainKHR m_swapchain{nullptr};
        vk::raii::DebugUtilsMessengerEXT m_debugMessenger{nullptr};
        vk::raii::QueryPool m_timestampQueryPool{nullptr};
        vk::raii::QueryPool m_occlusionQueryPool{nullptr};
        vk::raii::QueryPool m_pipelineStatisticQueryPool{nullptr};
        vk::raii::Queue m_queue{nullptr};
        vk::raii::CommandPool m_commandPool{nullptr};
        vk::raii::DescriptorPool m_staticDescriptorPool{nullptr};
        vk::raii::DescriptorSets m_staticDescriptorSets{nullptr};
        vk::raii::PipelineCache m_pipelineCache{nullptr};

        std::unordered_map<uint64_t, vk::raii::DescriptorSetLayout> m_descriptorSetLayouts{};
        std::unordered_map<uint64_t, vk::raii::PipelineLayout> m_pipelineLayouts{};
        std::unordered_map<uint64_t, vk::raii::Pipeline> m_pipeline{};

        std::vector<FrameSlot> m_ringBuffer{};
        std::vector<SwapchainImage> m_swapchainImages{};

        vk::PhysicalDeviceProperties m_properties{};
        uint32_t m_familyIndex{};
        uint32_t m_ringBufferSize{};
        uint32_t m_totalQueryItemCount{};
        float m_timestampPeriod{};
        bool m_enableValidationLayer{};
        bool m_headless{};
    };

}

namespace vk1_2
{

}

namespace vk1_3
{
}

namespace vk1_4
{
}