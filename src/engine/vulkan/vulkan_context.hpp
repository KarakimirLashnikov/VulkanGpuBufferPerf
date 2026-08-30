#pragma once

#include <volk.h>

#include <vk_mem_alloc.h>
#include <vulkan/vulkan_raii.hpp>

#include <SDL3/SDL.h>

#include "device_selector.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

inline namespace vk1_1 {
/**
 * @brief VulkanContext 的创建参数。
 *
 * 层 / 扩展分为「必需」与「可选」两档：
 *  - required*
 * 缺失即抛异常，用于没有它程序就无法工作的能力（如窗口表面、交换链）；
 *  - optional*  缺失只记 WARN 并跳过，用于没装
 * SDK/驱动不支持的机器上也能跑的能力
 *               （如验证层、debug_utils、portability、各类厂商扩展）。
 *
 * 注意：字符串指针只在构造期间被读取，调用方只需保证它们活到 VulkanContext
 * 构造返回 （字面量与 *_EXTENSION_NAME 宏天然满足）。构造成员内部会另存一份
 * std::string 副本。
 */
struct ContextCreateInfo {
  const char *appName{"VK1.1 App"};
  uint32_t appVersion{vk::makeVersion(1, 0, 0)};
  uint32_t engineVersion{vk::makeVersion(1, 0, 0)};
  uint32_t maxQueryItemCount{32};

  // ---------------- Instance 层（缺失即致命）----------------
  std::vector<const char *> requiredInstanceLayers{};
  // ---------------- Instance 扩展（缺失即致命）----------------
  std::vector<const char *> requiredInstanceExtensions{};
  // ---------------- Instance 层（缺失仅告警）----------------
  std::vector<const char *> optionalInstanceLayers{};
  // ---------------- Instance 扩展（缺失仅告警）----------------
  std::vector<const char *> optionalInstanceExtensions{};

  // ---------------- Physical Device 扩展（缺失致命） ----------
  std::vector<const char *> requiredPhysicalDeviceExtensions{};
  // ---------------- Physical Device 扩展（缺失警告） ----------
  std::vector<const char *> optionalPhysicalDeviceExtensions{};

  /** @brief SDL 窗口；为 nullptr 时自动进入 headless 模式。 */
  SDL_Window *window{nullptr};

  /** @brief 物理设备选择策略（软件实现检测、评分排序、Vulkan profile 校验）。
   */
  DeviceSelectionConfig deviceSelection{};

  // ---------------- 交换链 ----------------
  uint32_t swapchainWidth{1};
  uint32_t swapchainHeight{1};
  /** @brief 0 表示取 surfaceCapabilities.minImageCount。 */
  uint32_t swapchainImageCount{0};
  vk::PresentModeKHR preferredPresentMode{vk::PresentModeKHR::eFifo};
  vk::Format preferredFormat{vk::Format::eB8G8R8Unorm};
  vk::ColorSpaceKHR preferredColorSpace{vk::ColorSpaceKHR::eSrgbNonlinear};

  // ---------------- 帧环缓冲 ----------------

  /**
   * @brief 预分配的帧槽数量上限（运行期不可变）。
   *
   * 采用「超配 + 软上限」策略：构造时一次性分配 frameCapacity 个帧槽
   * （command buffer / descriptor pool / fence / semaphore），运行期调整
   * 实际并行帧数时只改一个整数，不重建任何 Vulkan 对象。
   *
   * 好处：调整零开销、零失效风险，上层按帧槽索引持有的资源（per-frame UBO、
   * staging ring、descriptor set）地址始终有效，不需要 generation 回调。
   *
   * 代价：显存按上限常驻。槽位本身很轻（1 command buffer + 1 fence +
   * 1 descriptor pool + 1 semaphore + 3 个回读 vector），默认 8 可忽略。
   *
   * 有窗口时实际分配数会自动上调到 >= 交换链图像数。
   */
  uint32_t frameCapacity{8};

  /**
   * @brief headless 模式下的初始并行帧数；会被 clamp 到 [1, frameCapacity]。
   *
   * 有窗口时该值无效，初始并行帧数恒等于交换链图像数
   * （之后可用 setFramesInFlight() 下调以降低延迟）。
   */
  uint32_t headlessFramesInFlight{2};

  // ---------------- 静态描述符池 ----------------
  uint32_t maxStaticDescriptorSets{64};
  std::vector<vk::DescriptorPoolSize> staticDescriptorPoolSizes{
      {vk::DescriptorType::eUniformBuffer, 32},
      {vk::DescriptorType::eStorageBuffer, 64},
      {vk::DescriptorType::eCombinedImageSampler, 32},
  };

  // ---------------- 管线缓存 ----------------
  /** @brief 是否启用管线缓存持久化。false 则完全不读不写。 */
  bool enablePipelineCache{true};

  /**
   * @brief 管线缓存文件路径；留空时使用默认路径
   *        （SDL 用户目录 / <appName>.pipeline-cache.bin）。
   *
   * 缓存 blob 由驱动生成，与「vendorID + deviceID + driverVersion +
   * pipelineCacheUUID」绑定。加载时会校验这些字段，不匹配则丢弃重建，
   * 因此驱动升级或换设备后不会误用旧缓存。
   */
  std::string pipelineCachePath{};

  ContextCreateInfo &requireInstanceExt(const char *name) {
    requiredInstanceExtensions.push_back(name);
    return *this;
  }
  ContextCreateInfo &wantInstanceExt(const char *name) {
    optionalInstanceExtensions.push_back(name);
    return *this;
  }

  ContextCreateInfo &requiredPhysicalDeviceExt(const char *name) {
    requiredPhysicalDeviceExtensions.push_back(name);
    return *this;
  }
  ContextCreateInfo &wantPhysicalDeviceExt(const char *name) {
    optionalPhysicalDeviceExtensions.push_back(name);
    return *this;
  }
};

class VulkanContext {
public:
  VulkanContext(const ContextCreateInfo &info);

  /**
   * @brief 析构前自动把管线缓存写回文件。
   *
   * 之所以能在这里安全取数据：m_pipelineCache 的声明位置晚于 m_device，
   * 而成员按声明的逆序析构，所以进入析构函数体时两者都还有效。
   */
  ~VulkanContext() noexcept;

  // 注意：移动后源对象的 m_pipelineCachePath 变为空串，析构时不会写文件；
  // 但移动赋值会直接覆盖目标对象原有的路径，导致其缓存数据丢失。
  // 若需要保留，请在移动前对目标对象显式调用 savePipelineCache()。
  VulkanContext(VulkanContext &&) noexcept = default;
  VulkanContext &operator=(VulkanContext &&) noexcept = default;

  [[nodiscard]] bool isHeadless() const noexcept { return m_headless; }

  [[nodiscard]] const vk::raii::Instance &instance() const noexcept {
    return m_instance;
  }
  [[nodiscard]] const vk::raii::PhysicalDevice &
  physicalDevice() const noexcept {
    return m_physicalDevice;
  }
  [[nodiscard]] const vk::raii::Device &device() const noexcept {
    return m_device;
  }
  [[nodiscard]] const vk::raii::Queue &queue() const noexcept {
    return m_queue;
  }
  [[nodiscard]] const vk::raii::SurfaceKHR &surface() const noexcept {
    return m_surface;
  }
  [[nodiscard]] const vk::raii::SwapchainKHR &swapchain() const noexcept {
    return m_swapchain;
  }

  /** @brief 交换链图像数量；headless 下为 0。 */
  [[nodiscard]] uint32_t swapchainImageCount() const noexcept {
    return static_cast<uint32_t>(m_swapchainImages.size());
  }
  [[nodiscard]] vk::Image swapchainImage(uint32_t index) const noexcept;
  [[nodiscard]] const vk::raii::ImageView &
  swapchainImageView(uint32_t index) const;
  /**
   * @brief 交换链图像的 acquire 完成信号量。
   *
   * 注意它挂在【图像】上而不是帧槽上 —— acquireNextImage 返回的索引
   * 不保证等于帧槽索引（MAILBOX 下会乱序），两者本就解耦。
   */
  [[nodiscard]] const vk::raii::Semaphore &
  swapchainAvailableSemaphore(uint32_t index) const;
  [[nodiscard]] const vk::raii::CommandPool &commandPool() const noexcept {
    return m_commandPool;
  }
  /** @brief 管线缓存；创建管线时请传入它，否则持久化不会有内容。 */
  [[nodiscard]] const vk::raii::PipelineCache &pipelineCache() const noexcept {
    return m_pipelineCache;
  }
  [[nodiscard]] VmaAllocator allocator() const noexcept {
    return m_allocator ? *m_allocator : nullptr;
  }

  [[nodiscard]] uint32_t familyIndex() const noexcept { return m_familyIndex; }
  /** @brief 已分配的帧槽总数（上限），恒等于 frameCapacity 或交换链图像数中的较大者。 */
  [[nodiscard]] uint32_t ringBufferSize() const noexcept {
    return m_frameCapacity;
  }

  // ==================== 帧环缓冲（运行期可调） ====================

  /**
   * @brief 当前实际生效的并行帧数（frames in flight）。
   *
   * 这是真正的流水线深度：取帧槽时按 frameIndex % framesInFlight() 取模，
   * 因此 beginFrame() 等待的 fence 恰好是 N 帧之前的提交。
   */
  [[nodiscard]] uint32_t framesInFlight() const noexcept {
    return m_activeFramesInFlight;
  }

  /** @brief 可设置的最大并行帧数（= ringBufferSize()）。 */
  [[nodiscard]] uint32_t maxFramesInFlight() const noexcept {
    return m_frameCapacity;
  }

  /**
   * @brief 运行期调整并行帧数。
   *
   * - headless：clamp 到 [1, frameCapacity]，是纯粹的吞吐 / 延迟旋钮。
   *   N=1 CPU 与 GPU 完全串行、时间戳最干净；N 越大 GPU 排队越满、吞吐越高。
   * - 有窗口：clamp 到 [1, min(frameCapacity, 交换链图像数)]。
   *   下调到小于图像数可降低输入延迟（GPU 少排几帧），
   *   且**不需要重建交换链** —— acquire 信号量挂在交换链图像上、
   *   fence 挂在帧槽上，两者本就解耦。
   *
   * @warning 调整会先等待所有在飞行帧完成（内部调用 flushInFlightFrames()）。
   *          因为取模映射变了，不 flush 就可能复用一个仍在飞行的帧槽。
   *          这是配置级操作，通常只在 benchmark 的不同阶段之间调用。
   *
   * @return 是否成功；参数会被 clamp 而非拒绝（仅记 WARN）。
   */
  bool setFramesInFlight(uint32_t n);

  /**
   * @brief 等待所有已提交但未完成的帧，并重置它们的 fence。
   *
   * 在切换 benchmark 阶段、销毁前、或需要保证时间线干净时调用。
   * 注意这是全设备级别的同步点，会打断 CPU/GPU 并行。
   */
  void flushInFlightFrames();

  /**
   * @brief 取下一帧要用的帧槽。
   *
   * 内部依次完成：等待该槽上一次提交的 fence → 重置 fence →
   * 重置 command buffer → 重置该帧的描述符池 → 记录帧号并推进帧计数。
   *
   * @return 帧槽索引，范围 [0, framesInFlight())。
   *
   * 典型用法：
   * @code
   *   const uint32_t slot = ctx.beginFrame();
   *   auto &cmd = ctx.frameCommandBuffer(slot);
   *   cmd.begin(...); /* ... *\/ cmd.end();
   *   ctx.queue().submit(submitInfo, *ctx.frameFence(slot));
   * @endcode
   */
  [[nodiscard]] uint32_t beginFrame();

  /** @brief 单调递增的帧号；beginFrame() 每调用一次加一。 */
  [[nodiscard]] uint64_t frameIndex() const noexcept { return m_frameIndex; }

  /** @brief 帧槽的 command buffer。 */
  [[nodiscard]] const vk::raii::CommandBuffer &
  frameCommandBuffer(uint32_t slot) const;
  /** @brief 帧槽的 fence；提交时传它。 */
  [[nodiscard]] const vk::raii::Fence &frameFence(uint32_t slot) const;
  /**
   * @brief 帧槽的渲染完成信号量；有窗口时 present 等待它，headless 下为空。
   */
  [[nodiscard]] const vk::raii::Semaphore &
  frameRenderFinishedSemaphore(uint32_t slot) const;
  /** @brief 帧槽的每帧描述符池；beginFrame() 已重置，可直接分配。 */
  [[nodiscard]] const vk::raii::DescriptorPool &
  frameDescriptorPool(uint32_t slot) const;

  /**
   * @brief 帧槽在 query pool 中的起始索引。
   *
   * query pool 的容量按 frameCapacity 一次性分配且终身不变，
   * 所以第 slot 帧的第 i 条查询落在 frameQueryBase(slot) + i。
   */
  [[nodiscard]] uint32_t frameQueryBase(uint32_t slot) const noexcept {
    return slot * m_maxQueryItemCount;
  }

  /** @brief 帧槽的 timestamp / statistics / occlusion 回读缓冲。 */
  [[nodiscard]] std::vector<uint64_t> &frameTimestampResults(uint32_t slot);
  [[nodiscard]] std::vector<uint64_t> &
  frameStatisticResults(uint32_t slot);
  [[nodiscard]] std::vector<uint64_t> &frameOcclusionResults(uint32_t slot);
  [[nodiscard]] uint32_t maxQueryItemCount() const noexcept {
    return m_maxQueryItemCount;
  }
  [[nodiscard]] float timestampPeriod() const noexcept {
    return m_timestampPeriod;
  }
  [[nodiscard]] vk::Format swapchainFormat() const noexcept {
    return m_swapchainFormat;
  }
  [[nodiscard]] const vk::Extent2D &swapchainExtent() const noexcept {
    return m_swapchainExtent;
  }

  /** @brief 最终真正启用的层 / 扩展（供 VMA、预算统计等按能力分支）。 */
  [[nodiscard]] bool
  isDeviceExtensionEnabled(std::string_view name) const noexcept;
  [[nodiscard]] bool
  isInstanceExtensionEnabled(std::string_view name) const noexcept;

  /** @brief 选中设备的体检报告（含评分依据、软件实现标记、profile 校验结果）。
   */
  [[nodiscard]] const DeviceCandidate &deviceInfo() const noexcept {
    return m_deviceInfo;
  }

  /**
   * @brief 当前设备是否为软件光栅化实现（SwiftShader / llvmpipe 等）。
   *
   * 为 true 时所有 GPU timings 都是 CPU 耗时，性能数据无参考价值。
   */
  [[nodiscard]] bool isSoftwareRasterizer() const noexcept {
    return m_deviceInfo.softwareRasterizer;
  }

  /** @brief 软件实现的标签（非软件实现时为空串）。 */
  [[nodiscard]] std::string_view softwareRasterizerName() const noexcept {
    return m_deviceInfo.softwareVendor;
  }

  /** @brief 实际用于校验的 Vulkan profile 名。 */
  [[nodiscard]] std::string_view profileName() const noexcept {
    return m_deviceInfo.profileChecked;
  }

  /** @brief 设备是否满足该 profile。 */
  [[nodiscard]] bool isProfileSupported() const noexcept {
    return m_deviceInfo.profileSupported;
  }

  /** @brief 管线缓存文件路径；禁用持久化时为空串。 */
  [[nodiscard]] const std::string &pipelineCachePath() const noexcept {
    return m_pipelineCachePath;
  }

  /**
   * @brief 立即把管线缓存写入文件。
   *
   * @param path 为空时写入 ContextCreateInfo::pipelineCachePath（或默认路径）。
   * @return 成功返回 true；未启用、路径为空、设备无效或写入失败返回 false。
   *
   * 析构时会自动调用一次，通常无需手动调用。需要在特定时机落盘
   * （例如长跑任务的阶段结束）时可显式调用。
   *
   * @warning 不要与管线创建并发调用 —— vkGetPipelineCacheData 在与
   *          vkCreate*Pipelines 并发时可能返回不完整的 blob，
   *          而损坏的缓存会让后续所有管线编译失败。
   */
  bool savePipelineCache(std::string_view path = {});

private:
  struct FrameSlot {
    vk::raii::DescriptorPool descriptorPool{nullptr};
    vk::raii::CommandBuffer commandBuffer{nullptr};
    vk::raii::Fence frameFence{nullptr};
    vk::raii::Semaphore renderFinishedSemaphore{nullptr};

    std::vector<uint64_t> timestampQueries{};
    std::vector<uint64_t> pipelineStatisticQueries{};
    std::vector<uint64_t> occlusionQueries{};

    /** @brief 该槽已被使用且 fence 尚未等待；beginFrame() 据此决定是否阻塞。 */
    bool inFlight{};
    /** @brief 该槽最近一次被 beginFrame() 取用时的帧号，便于诊断。 */
    uint64_t frameId{};
  };

  struct VmaAllocatorDeleter {
    inline void operator()(VmaAllocator *p) {
      if (p) {
        vmaDestroyAllocator(*p);
        p = nullptr;
      }
    }
  };

  struct SwapchainImage {
    vk::Image image{};
    vk::raii::ImageView imageView{nullptr};
    vk::raii::Semaphore availableSemaphore{nullptr};
  };

private:
  void initVolk();
  void createInstance(const ContextCreateInfo &info);
  void createDebugMessenger();
  void createSurface(const ContextCreateInfo &info);
  void selectPhysicalDevice(const ContextCreateInfo &info);
  void createDevice(const ContextCreateInfo &info);
  void createQueue();
  void createAllocator();
  void createSwapchain(const ContextCreateInfo &info);
  void createQueryPool();
  void createCommandPool();
  void createStaticDescriptorPool(const ContextCreateInfo &info);
  void createPipelineCache(const ContextCreateInfo &info);
  void allocateRingBuffer(const ContextCreateInfo &info);

  /**
   * @brief 越界安全的帧槽访问；越界时记 ERROR 并返回 nullptr。
   *
   * 让调用方的索引笔误变成一条明确日志，而不是随机崩溃。
   */
  [[nodiscard]] const FrameSlot *frameSlot(uint32_t index,
                                           const char *what) const;
  [[nodiscard]] FrameSlot *frameSlot(uint32_t index, const char *what);

  /** @brief 解析最终使用的缓存路径；未启用时返回空串。 */
  [[nodiscard]] std::string
  resolvePipelineCachePath(const ContextCreateInfo &info) const;

  /** @brief 取回驱动生成的缓存 blob；失败返回空向量。 */
  [[nodiscard]] std::vector<uint8_t> fetchPipelineCacheData() const;

  /** @brief 把 blob 原子写入 path（先写 .tmp 再 rename）。 */
  [[nodiscard]] bool writePipelineCacheFile(std::string_view path,
                                            const std::vector<uint8_t> &data,
                                            std::string &error) const;

private:
  // raii::Context 在 VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0 时不可默认构造，
  // 也没有 nullptr_t 构造，只能用 optional 延后到 initVolk() 里 emplace。
  std::optional<vk::raii::Context> m_context{};
  vk::raii::Instance m_instance{nullptr};

  vk::raii::DebugUtilsMessengerEXT m_debugMessenger{nullptr};

  vk::raii::SurfaceKHR m_surface{nullptr};

  vk::raii::PhysicalDevice m_physicalDevice{nullptr};
  vk::PhysicalDeviceProperties m_properties{};

  vk::raii::Device m_device{nullptr};
  vk::raii::Queue m_queue{nullptr};
  uint32_t m_familyIndex{};

  std::unique_ptr<VmaAllocator, VmaAllocatorDeleter> m_allocator{nullptr};

  vk::raii::SwapchainKHR m_swapchain{nullptr};
  std::vector<SwapchainImage> m_swapchainImages{};

  vk::raii::QueryPool m_timestampQueryPool{nullptr};
  vk::raii::QueryPool m_occlusionQueryPool{nullptr};
  vk::raii::QueryPool m_pipelineStatisticQueryPool{nullptr};
  uint32_t m_totalQueryItemCount{};

  vk::raii::CommandPool m_commandPool{nullptr};

  vk::raii::DescriptorPool m_staticDescriptorPool{nullptr};
  // allocateDescriptorSets 返回 std::vector<DescriptorSet>，
  // vk::raii::DescriptorSets 在 NO_EXCEPTIONS 下没有便捷构造，故直接用 vector。
  std::vector<vk::raii::DescriptorSet> m_staticDescriptorSets{};

  vk::raii::PipelineCache m_pipelineCache{nullptr};
  std::string m_pipelineCachePath{};

  std::unordered_map<uint64_t, vk::raii::DescriptorSetLayout>
      m_descriptorSetLayouts{};
  std::unordered_map<uint64_t, vk::raii::PipelineLayout> m_pipelineLayouts{};
  std::unordered_map<uint64_t, vk::raii::Pipeline> m_pipeline{};

  /** @brief 已分配的帧槽数量，构造后不再变化。 */
  uint32_t m_frameCapacity{};
  /** @brief 当前生效的并行帧数，运行期可通过 setFramesInFlight() 调整。 */
  uint32_t m_activeFramesInFlight{};
  /** @brief 单调递增帧号。 */
  uint64_t m_frameIndex{};
  std::vector<FrameSlot> m_ringBuffer{};

  // ---------- 初始化过程中记录下来的状态 ----------
  // 存 std::string 副本，避免长期持有 ContextCreateInfo 里的外部指针。
  std::vector<std::string> m_enabledInstanceLayers{};
  std::vector<std::string> m_enabledInstanceExtensions{};
  std::vector<std::string> m_enabledDeviceExtensions{};

  uint32_t m_maxQueryItemCount{32};
  float m_timestampPeriod{1.0f};
  vk::Format m_swapchainFormat{vk::Format::eUndefined};
  vk::Extent2D m_swapchainExtent{};
  bool m_debugUtilsEnabled{};
  bool m_validationEnabled{};
  /** @brief 设备是否支持并已启用 pipelineStatisticsQuery。 */
  bool m_pipelineStatisticsEnabled{};
  bool m_headless{};

  // 选中设备的体检报告，供日志与上层按能力分支使用。
  DeviceCandidate m_deviceInfo{};
};

} // namespace vk1_1