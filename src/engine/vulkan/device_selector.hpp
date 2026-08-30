#ifndef VULKAN_GPU_BUFFER_PERF_DEVICE_SELECTOR_HPP
#define VULKAN_GPU_BUFFER_PERF_DEVICE_SELECTOR_HPP

#include <volk.h>

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// 必须与 vulkan_context.hpp 的声明方式一致（同为 inline），
// 否则先被 include 时会把 vk1_1 定成非内联命名空间，后续再打开即报 C2049。
inline namespace vk1_1 {
/**
 * @brief 物理设备的硬件类别。
 *
 * 与 vk::PhysicalDeviceType 的区别：后者是驱动自报的粗分类，
 * 而 DeviceClass 额外把「软件光栅化实现」单独拎出来，
 * 因为对本项目（GPU buffer 性能测量）来说，软件实现意味着数据完全无参考价值。
 */
enum class DeviceClass : uint8_t {
  Unknown, ///< 驱动自报 eOther，无法归类
  SoftwareCpu, ///< 纯软件光栅化：SwiftShader / llvmpipe / lavapipe / MS Basic
               ///< Render ...
  VirtualGpu, ///< 虚拟机穿透 GPU
  Integrated, ///< 集成 GPU（移动平台的绝对主力：Adreno / Mali / PowerVR）
  Discrete,   ///< 独显
};

/**
 * @brief 设备选择偏好。
 *
 * Auto 不表示"随便选"，而是在满足硬约束的设备里按评分挑最高分；
 * HighPerformance / LowPower 只是给对应类别加权。
 */
enum class DevicePreference : uint8_t {
  Auto,            ///< 按评分自动挑
  HighPerformance, ///< 偏向独显
  LowPower,        ///< 偏向集显（移动端省电）
};

/**
 * @brief 单个物理设备的体检结果。
 *
 * 每个字段都参与评分或诊断，notes 记录打分依据，便于在低端机上排查
 * "为什么选了这块 GPU"。
 */
struct DeviceCandidate {
  uint32_t index{}; ///< 在 vkEnumeratePhysicalDevices 结果中的下标
  std::string name{};
  uint32_t vendorId{};
  uint32_t deviceId{};
  uint32_t driverVersion{};
  uint32_t apiVersion{};
  vk::PhysicalDeviceType type{vk::PhysicalDeviceType::eOther};
  DeviceClass deviceClass{DeviceClass::Unknown};

  bool softwareRasterizer{};
  std::string softwareVendor{}; ///< 命中的软件实现标签，如 "SwiftShader"

  // ---- 队列族（已按硬需求筛过）----
  uint32_t queueFamilyIndex{~0u};
  bool queueRequirementsMet{};
  bool graphics{};
  bool compute{};

  // ---- 本项目关心的能力 ----
  bool timestampQuery{}; ///< 能否做 timestamp 计时（本项目的核心需求）
  float timestampPeriod{};
  VkDeviceSize deviceLocalMemory{};
  uint32_t maxImageDimension2D{};

  // ---- Vulkan profile 校验 ----
  bool profileSupported{};
  std::string profileChecked{};

  // ---- 结果 ----
  bool eligible{}; ///< 是否满足所有硬性门槛（false 则不参与排序）
  int64_t score{};
  std::vector<std::string> notes{};
};

/** @brief 设备选择配置。 */
struct DeviceSelectionConfig {
  DevicePreference preference{DevicePreference::Auto};

  /**
   * @brief 要求设备满足的 Vulkan profile 名。
   *
   * 留空则由 resolveDefaultProfileName() 按平台自动决定：
   *  -
   * Android：VP_ANDROID_baseline_2021（api-version 1.0.68，专为低端安卓设计）
   *  - 其他：VP_LUNARG_minimum_requirements_1_1
   */
  std::string profileName{};

  /** @brief profile spec 版本；0 表示取该 profile 自带的版本。 */
  uint32_t profileSpecVersion{0};

  /** @brief profile 不满足时是否视为硬门槛。false 则只记 WARN 并扣大分。 */
  bool requireProfile{false};

  /** @brief 允许软件光栅化设备参与选择（仍会强力降权并告警）。 */
  bool allowSoftwareRasterizer{true};

  bool requireTimestampQuery{true};
  bool requireCompute{true};
  bool requireGraphics{true};
  /** @brief 非 headless 时置 true：要求队列族支持 present。 */
  bool requirePresent{false};

  /** @brief 强制指定第 N 个设备（跳过评分）。<0 表示自动。 */
  int32_t forcedIndex{-1};
};

/** @brief 按平台给出默认 profile 名。 */
[[nodiscard]] std::string_view resolveDefaultProfileName() noexcept;

/** @brief 列出当前运行时可用的 profile 名（用于诊断与日志）。 */
[[nodiscard]] std::vector<std::string> enumerateAvailableProfiles();

/**
 * @brief 检测是否为软件光栅化实现。
 * @return 命中的实现标签（"SwiftShader" 等）；非软件实现返回空串。
 *
 * 判据优先级：deviceName 关键词 > deviceType==eCpu > vendorId 黑名单。
 * 只用 vendorId 会误伤（如 Mesa
 * 也有真实硬件驱动），只用名字会漏掉改过名的实现， 所以两条路都走。
 */
[[nodiscard]] std::string_view
detectSoftwareRasterizer(uint32_t vendorId, vk::PhysicalDeviceType type,
                         std::string_view deviceName) noexcept;

/** @brief 把 vk::PhysicalDeviceType 映射到 DeviceClass。 */
[[nodiscard]] DeviceClass classifyDevice(vk::PhysicalDeviceType type,
                                         bool software) noexcept;

/** @brief 供日志使用的类别名。 */
[[nodiscard]] std::string_view
deviceClassName(DeviceClass deviceClass) noexcept;

/**
 * @brief 体检所有物理设备。
 * @param surface 非 headless 时传入，用于判定队列族的 present 支持。
 */
[[nodiscard]] std::vector<DeviceCandidate>
inspectPhysicalDevices(const vk::raii::Instance &instance,
                       const vk::raii::SurfaceKHR *surface,
                       const DeviceSelectionConfig &config);

/**
 * @brief 从体检结果中挑出最优设备。
 * @return 选中设备在 candidates 中的下标；无可用设备时返回 -1。
 */
[[nodiscard]] int32_t
pickBestDevice(const std::vector<DeviceCandidate> &candidates);
} // namespace vk1_1

#endif // VULKAN_GPU_BUFFER_PERF_DEVICE_SELECTOR_HPP
