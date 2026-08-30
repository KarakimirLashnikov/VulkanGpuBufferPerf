#include "vulkan_context.hpp"

#include <SDL3/SDL_vulkan.h>

#include "core/log.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

#ifndef NDEBUG
constexpr bool bEnableValidationLayer{true};
#else
constexpr bool bEnableValidationLayer{false};
#endif

// -----------------------------------------------------------------------
// 校验层回调：把 Vulkan 的消息按严重级别转发到 spdlog。
// 返回 VK_FALSE —— 不中断触发该消息的命令。
// -----------------------------------------------------------------------
VKAPI_ATTR VkBool32 VKAPI_CALL debugUtilsCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*types*/,
    const VkDebugUtilsMessengerCallbackDataEXT *data, void * /*userData*/) {
  const char *message = (data != nullptr && data->pMessage != nullptr)
                            ? data->pMessage
                            : "<no message>";

  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    LOG_ERROR("[Vulkan] {}", message);
  } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    LOG_WARN("[Vulkan] {}", message);
  } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT) {
    LOG_INFO("[Vulkan] {}", message);
  } else {
    LOG_DEBUG("[Vulkan] {}", message);
  }

  return VK_FALSE;
}

// -----------------------------------------------------------------------
// 层 / 扩展名字收集工具
// -----------------------------------------------------------------------
enum class Requirement {
  Mandatory, // 缺失 => 抛异常
  Optional   // 缺失 => 记 WARN 并跳过
};

[[nodiscard]] std::string_view nameOf(const vk::LayerProperties &props) {
  return props.layerName.data();
}

[[nodiscard]] std::string_view nameOf(const vk::ExtensionProperties &props) {
  return props.extensionName.data();
}

template <typename Props>
[[nodiscard]] bool hasName(const std::vector<Props> &available,
                           std::string_view name) {
  return std::ranges::any_of(
      available, [name](const Props &props) { return nameOf(props) == name; });
}

template <typename Props>
void collect(std::span<const char *const> wanted,
             const std::vector<Props> &available,
             std::vector<const char *> &out, Requirement requirement) {
  for (const char *name : wanted) {
    if (name == nullptr || *name == '\0') {
      continue;
    }

    const bool alreadyAdded =
        std::ranges::any_of(out, [name](const char *existing) {
          return existing != nullptr && std::string_view{existing} == name;
        });

    if (hasName(available, name)) {
      if (!alreadyAdded) {
        out.push_back(name);
      }
      continue;
    }

    if (requirement == Requirement::Mandatory) {
      LOG_CRITICAL("必需的 Vulkan 层/扩展不可用: {}", name);
      throw std::runtime_error{std::string{"unsupported Vulkan requirement: "} +
                               name};
    }

    LOG_WARN("可选的 Vulkan 层/扩展不可用，已跳过: {}", name);
  }
}

[[nodiscard]] bool containsName(const std::vector<const char *> &list,
                                std::string_view name) {
  return std::ranges::any_of(list, [name](const char *entry) {
    return entry != nullptr && std::string_view{entry} == name;
  });
}

[[nodiscard]] std::vector<std::string>
toOwnedList(const std::vector<const char *> &list) {
  std::vector<std::string> owned{};
  owned.reserve(list.size());
  for (const char *entry : list) {
    if (entry != nullptr) {
      owned.emplace_back(entry);
    }
  }
  return owned;
}

[[nodiscard]] std::string joinNames(const std::vector<const char *> &list) {
  std::string joined{};
  for (const char *entry : list) {
    if (entry == nullptr) {
      continue;
    }
    if (!joined.empty()) {
      joined += ", ";
    }
    joined += entry;
  }
  return joined;
}

[[nodiscard]] std::string describeResult(vk::Result result) {
  return std::string{vk::to_string(result)};
}

// -----------------------------------------------------------------------
// 管线缓存文件读写
//
// 缓存 blob 由驱动输出，Vulkan 规范要求其开头必须是
// VkPipelineCacheHeaderVersionOne（headerSize / headerVersion / vendorID /
// deviceID / pipelineCacheUUID），因此无需自定义 magic ——
// 直接校验这几个字段即可判断缓存是否与当前设备匹配。
// -----------------------------------------------------------------------
namespace fs = std::filesystem;

constexpr const char *kPipelineCacheTempSuffix{".tmp"};
constexpr const char *kPipelineCacheFileSuffix{".pipeline-cache.bin"};

// VkPipelineCacheHeaderVersionOne = 4 个 uint32 + 16 字节 UUID，无 padding
constexpr size_t kPipelineCacheHeaderOneSize{32};

struct CacheCompatibility {
  bool valid{};
  const char *reason{};
};

/**
 * @brief 校验缓存 blob 是否与当前设备匹配。
 *
 * 只读取标准头的前 5 个字段，因此允许 headerSize 大于本结构
 * （驱动可以在头部追加私有字段）。
 */
[[nodiscard]] CacheCompatibility checkPipelineCacheHeader(
    const std::vector<uint8_t> &data,
    const vk::PhysicalDeviceProperties &props) {
  if (data.size() < kPipelineCacheHeaderOneSize) {
    return {false, "文件过短，不是有效的管线缓存"};
  }

  vk::PipelineCacheHeaderVersionOne header{};
  std::memcpy(&header, data.data(), sizeof(header));

  if (header.headerSize < kPipelineCacheHeaderOneSize) {
    return {false, "headerSize 非法"};
  }
  if (header.headerVersion != vk::PipelineCacheHeaderVersion::eOne) {
    return {false, "headerVersion 不是已知的 1 版"};
  }
  if (header.vendorID != props.vendorID || header.deviceID != props.deviceID) {
    return {false, "vendorID / deviceID 与当前设备不符"};
  }
  if (std::memcmp(header.pipelineCacheUUID.data(),
                  props.pipelineCacheUUID.data(), VK_UUID_SIZE) != 0) {
    return {false, "pipelineCacheUUID 与当前驱动不符（驱动可能已升级）"};
  }

  return {true, nullptr};
}

[[nodiscard]] std::vector<uint8_t> readFileBytes(const fs::path &path,
                                                 std::string &error) {
  std::error_code ec{};
  if (!fs::exists(path, ec)) {
    return {}; // 首次运行，没有缓存文件属正常情况
  }

  std::ifstream stream{path, std::ios::binary};
  if (!stream) {
    error = "无法打开文件: " + path.string();
    return {};
  }

  // 流式读取：管线缓存文件通常只有几十 KB ~ 几 MB，
  // 不值得为省一次重分配去走 file_size 的 error_code 分支。
  std::vector<uint8_t> bytes{std::istreambuf_iterator<char>{stream},
                             std::istreambuf_iterator<char>{}};
  if (stream.bad()) {
    error = "读取失败: " + path.string();
    return {};
  }
  return bytes;
}

/**
 * @brief 原子写入：先写 .tmp 再 rename。
 *
 * 避免进程被杀 / 断电留下半截文件 —— 损坏的缓存会导致后续所有管线编译失败，
 * 比没有缓存更糟。
 */
[[nodiscard]] bool writeFileBytesAtomic(const fs::path &path,
                                        const std::vector<uint8_t> &data,
                                        std::string &error) {
  std::error_code ec{};
  if (const fs::path parent{path.parent_path()}; !parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      error = "无法创建目录 '" + parent.string() + "': " + ec.message();
      return false;
    }
  }

  fs::path tempPath{path};
  tempPath += kPipelineCacheTempSuffix;

  {
    std::ofstream stream{tempPath, std::ios::binary | std::ios::trunc};
    if (!stream) {
      error = "无法打开临时文件: " + tempPath.string();
      return false;
    }
    if (!data.empty()) {
      stream.write(reinterpret_cast<const char *>(data.data()),
                   static_cast<std::streamsize>(data.size()));
    }
    stream.flush();
    if (!stream) {
      error = "写入失败: " + tempPath.string();
      return false;
    }
  } // 必须先关闭流，再 rename（Windows 上文件句柄会阻止 rename）

  fs::rename(tempPath, path, ec);
  if (ec) {
    std::error_code removeEc{};
    fs::remove(tempPath, removeEc);
    error = "无法替换 '" + path.string() + "': " + ec.message();
    return false;
  }

  return true;
}
} // namespace

namespace vk1_1 {
VulkanContext::VulkanContext(const ContextCreateInfo &info)
    : m_maxQueryItemCount{info.maxQueryItemCount}, m_headless{!info.window} {
  initVolk();
  createInstance(info);
  createDebugMessenger();
  createSurface(info);
  selectPhysicalDevice(info);
  createDevice(info);
  createQueue();
  createAllocator();
  createSwapchain(info); // 这一步确定 m_frameCapacity 与初始并行帧数
  createQueryPool();
  createCommandPool();
  createStaticDescriptorPool(info);
  createPipelineCache(info); // 依赖 m_properties（设备 UUID）做缓存校验
  allocateRingBuffer(info);
}

// -----------------------------------------------------------------------
// volk：加载 loader，并把 vkGetInstanceProcAddr 同时喂给 hpp 的默认 dispatcher
// 和 raii::Context。注意 volk 的 vkGetInstanceProcAddr 是全局变量，
// 只有在 volkInitialize() 成功之后才非空。
// -----------------------------------------------------------------------
void VulkanContext::initVolk() {
  if (volkInitialize() != VK_SUCCESS) {
    LOG_CRITICAL(
        "volkInitialize 失败：未找到 Vulkan loader（检查驱动 / SDK 安装）");
    throw std::runtime_error{"volkInitialize failed"};
  }

  // 只加载 vkCreateInstance / vkEnumerateInstance* 这几个全局函数。
  VULKAN_HPP_DEFAULT_DISPATCHER.init(vkGetInstanceProcAddr);

  // raii::Context 在 VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0 时只有这个构造。
  m_context.emplace(vkGetInstanceProcAddr);
}

// -----------------------------------------------------------------------
// Instance：层 / 扩展的收集与校验
// -----------------------------------------------------------------------
void VulkanContext::createInstance(const ContextCreateInfo &info) {
  // ---- 1) 枚举可用层 ----
  const auto layerResult = m_context->enumerateInstanceLayerProperties();
  if (!layerResult.has_value()) {
    LOG_CRITICAL("vkEnumerateInstanceLayerProperties 失败: {}",
                 describeResult(layerResult.result));
    throw std::runtime_error{"vkEnumerateInstanceLayerProperties failed"};
  }
  const auto &layerProps = layerResult.value;

  // ---- 2) 层：内置策略（验证层）+ 用户 ----
  std::vector<const char *> enabledLayers{};

  if constexpr (bEnableValidationLayer) {
    // 没装 SDK 的机器上不存在，按可选处理。
    static constexpr const char *kValidationLayer[]{
        "VK_LAYER_KHRONOS_validation"};
    collect(kValidationLayer, layerProps, enabledLayers, Requirement::Optional);
  }

  collect(info.requiredInstanceLayers, layerProps, enabledLayers,
          Requirement::Mandatory);
  collect(info.optionalInstanceLayers, layerProps, enabledLayers,
          Requirement::Optional);

  // ---- 3) 扩展：全局查询 + 每个启用层的专属查询 ----
  // 层自己导出的扩展不会出现在 layerName == nullptr
  // 的结果里，必须按层再查一次再合并。
  std::vector<vk::ExtensionProperties> extensionProps{};

  const auto globalExt =
      m_context->enumerateInstanceExtensionProperties(nullptr);
  if (!globalExt.has_value()) {
    LOG_CRITICAL("vkEnumerateInstanceExtensionProperties 失败: {}",
                 describeResult(globalExt.result));
    throw std::runtime_error{"vkEnumerateInstanceExtensionProperties failed"};
  }
  extensionProps = globalExt.value;

  for (const char *layer : enabledLayers) {
    const std::string layerName{layer};
    const auto perLayerExt =
        m_context->enumerateInstanceExtensionProperties(layerName);
    if (perLayerExt.has_value()) {
      extensionProps.insert(extensionProps.end(), perLayerExt->begin(),
                            perLayerExt->end());
    } else {
      LOG_WARN("查询层 {} 的扩展失败: {}", layer,
               describeResult(perLayerExt.result));
    }
  }

  // ---- 4) 扩展：窗口 / 内置策略 / 用户 ----
  std::vector<const char *> enabledExtensions{};

  if (!m_headless) {
    // SDL3 的 getVulkanInstanceExtensions() 返回值已包含
    // VK_KHR_surface，不要再手动追加。
    uint32_t count{};
    auto ext = SDL_Vulkan_GetInstanceExtensions(&count);
    std::vector<const char *> windowExtensions{ext, ext + count};
    collect(windowExtensions, extensionProps, enabledExtensions,
            Requirement::Mandatory);
  }

  collect(info.requiredInstanceExtensions, extensionProps, enabledExtensions,
          Requirement::Mandatory);

  // debug_utils 由 loader 提供：开了验证层要用，没开也允许（可独立挂
  // messenger）。
  static constexpr const char *kDebugUtils[]{VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
  static constexpr const char *kPortability[]{
      VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME};
  collect(kDebugUtils, extensionProps, enabledExtensions,
          Requirement::Optional);
  collect(kPortability, extensionProps, enabledExtensions,
          Requirement::Optional);

  collect(info.optionalInstanceExtensions, extensionProps, enabledExtensions,
          Requirement::Optional);

  // ---- 5) flags：启用 portability 就必须置位，否则 MoltenVK
  // 上物理设备列表为空 ----
  vk::InstanceCreateFlags flags{};
  if (containsName(enabledExtensions,
                   VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
    flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
  }

  // ---- 6) 创建 ----
  const vk::ApplicationInfo appInfo{vk::ApplicationInfo{}
                                        .setPApplicationName(info.appName)
                                        .setApplicationVersion(info.appVersion)
                                        .setPEngineName("VulkanGpuBufferPerf")
                                        .setEngineVersion(info.engineVersion)
                                        .setApiVersion(VK_API_VERSION_1_1)};

  const vk::InstanceCreateInfo instanceInfo{
      vk::InstanceCreateInfo{}
          .setFlags(flags)
          .setPApplicationInfo(&appInfo)
          .setEnabledLayerCount(static_cast<uint32_t>(enabledLayers.size()))
          .setPpEnabledLayerNames(enabledLayers.data())
          .setEnabledExtensionCount(
              static_cast<uint32_t>(enabledExtensions.size()))
          .setPpEnabledExtensionNames(enabledExtensions.data())};

  auto instanceResult = m_context->createInstance(instanceInfo);
  if (!instanceResult.has_value()) {
    LOG_CRITICAL("vkCreateInstance 失败: {}",
                 describeResult(instanceResult.result));
    throw std::runtime_error{"vkCreateInstance failed: " +
                             describeResult(instanceResult.result)};
  }

  // 关键：必须转移给成员，否则局部 raii::Instance 出作用域即
  // vkDestroyInstance。
  m_instance = std::move(instanceResult.value);

  m_enabledInstanceLayers = toOwnedList(enabledLayers);
  m_enabledInstanceExtensions = toOwnedList(enabledExtensions);
  m_debugUtilsEnabled =
      containsName(enabledExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  m_validationEnabled =
      containsName(enabledLayers, "VK_LAYER_KHRONOS_validation");

  LOG_INFO("Vulkan instance 已创建 | api=1.1 | layers=[{}] | extensions=[{}]",
           joinNames(enabledLayers), joinNames(enabledExtensions));

  // ---- 7) 装载 instance 级函数：volk 的 C 侧 + hpp 的默认 dispatcher ----
  volkLoadInstance(*m_instance);
  VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Instance{*m_instance});
}

// -----------------------------------------------------------------------
// DebugUtilsMessenger
// -----------------------------------------------------------------------
void VulkanContext::createDebugMessenger() {
  if (!m_debugUtilsEnabled) {
    LOG_WARN("VK_EXT_debug_utils 不可用，跳过 DebugUtilsMessenger{}",
             m_validationEnabled ? "" : "（验证层也未启用）");
    return;
  }

  const vk::DebugUtilsMessengerCreateInfoEXT createInfo{
      vk::DebugUtilsMessengerCreateInfoEXT{}
          .setMessageSeverity(
              vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose |
              vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
              vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
              vk::DebugUtilsMessageSeverityFlagBitsEXT::eError)
          .setMessageType(vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
                          vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
                          vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance)
          .setPfnUserCallback(&debugUtilsCallback)
          .setPUserData(nullptr)};

  auto messenger = m_instance.createDebugUtilsMessengerEXT(createInfo);
  if (!messenger.has_value()) {
    LOG_WARN("创建 DebugUtilsMessenger 失败: {}",
             describeResult(messenger.result));
    return;
  }

  m_debugMessenger = std::move(messenger.value);
}

// -----------------------------------------------------------------------
// Surface（headless 时整个跳过）
// -----------------------------------------------------------------------
void VulkanContext::createSurface(const ContextCreateInfo &info) {
  if (m_headless) {
    return;
  }

  VkSurfaceKHR surface{};
  bool success =
      SDL_Vulkan_CreateSurface(info.window, *m_instance, nullptr, &surface);
  if (!success) {
    throw std::runtime_error{"createSurfaceFunc 返回 VK_NULL_HANDLE"};
  }
  m_surface = vk::raii::SurfaceKHR{m_instance, surface};
}

// -----------------------------------------------------------------------
// 物理设备 + 队列族
// -----------------------------------------------------------------------
void VulkanContext::selectPhysicalDevice(const ContextCreateInfo &info) {
  auto devices = m_instance.enumeratePhysicalDevices();
  if (!devices.has_value()) {
    LOG_CRITICAL("vkEnumeratePhysicalDevices 失败: {}",
                 describeResult(devices.result));
    throw std::runtime_error{"vkEnumeratePhysicalDevices failed"};
  }
  if (devices.value.empty()) {
    LOG_CRITICAL("未找到任何支持 Vulkan 的物理设备");
    throw std::runtime_error{"no Vulkan physical device available"};
  }

  // ---- 组装选择配置 ----
  // 非 headless 时才要求队列族支持 present。
  DeviceSelectionConfig config{info.deviceSelection};
  config.requirePresent = !m_headless;

  const std::vector<DeviceCandidate> candidates = inspectPhysicalDevices(
      m_instance, m_headless ? nullptr : &m_surface, config);

  if (candidates.empty()) {
    LOG_CRITICAL("物理设备体检未产生任何结果");
    throw std::runtime_error{"no Vulkan physical device candidate"};
  }

  // ---- 记录各设备的体检结果，便于排查"为什么选了这块 GPU" ----
  for (const DeviceCandidate &candidate : candidates) {
    std::string notes{};
    for (const std::string &note : candidate.notes) {
      if (!notes.empty()) {
        notes += "; ";
      }
      notes += note;
    }

    LOG_INFO(
        "设备[{}] {} | vendor=0x{:04X} | 类别={} | score={} | 本地显存={} "
        "MiB | profile({})={} | timestamp={} | 可用={}{}",
        candidate.index, candidate.name, candidate.vendorId,
        deviceClassName(candidate.deviceClass), candidate.score,
        candidate.deviceLocalMemory / (1024 * 1024), candidate.profileChecked,
        candidate.profileSupported ? "支持" : "不支持",
        candidate.timestampQuery ? "是" : "否",
        candidate.eligible ? "是" : "否", notes.empty() ? "" : (" | " + notes));
  }

  // ---- 挑选 ----
  int32_t chosenIndex = (config.forcedIndex >= 0) ? config.forcedIndex
                                                  : pickBestDevice(candidates);

  if (chosenIndex < 0 ||
      chosenIndex >= static_cast<int32_t>(candidates.size())) {
    LOG_CRITICAL("没有满足硬性要求的物理设备（共体检 {} 个）",
                 candidates.size());
    throw std::runtime_error{"no eligible Vulkan physical device"};
  }

  const DeviceCandidate &chosen = candidates[static_cast<size_t>(chosenIndex)];

  // 强制指定时可能挑到不合格设备，这里给出明确提示而不是静默使用。
  if (!chosen.eligible) {
    LOG_WARN("设备[{}] {} 不满足部分硬性要求，但被显式指定使用", chosen.index,
             chosen.name);
  }

  if (!m_headless &&
      chosen.queueFamilyIndex == std::numeric_limits<uint32_t>::max()) {
    LOG_CRITICAL("设备[{}] {} 上找不到支持 present 的队列族", chosen.index,
                 chosen.name);
    throw std::runtime_error{"no suitable Vulkan queue family"};
  }

  m_deviceInfo = chosen;
  m_physicalDevice = devices.value[static_cast<size_t>(chosenIndex)];
  m_properties = m_physicalDevice.getProperties();
  m_timestampPeriod = m_properties.limits.timestampPeriod;
  m_familyIndex = chosen.queueFamilyIndex;

  // ---- 软件光栅化告警 ----
  // 这类设备上测出的 GPU 时间其实是 CPU 时间，数据完全不可信，
  // 必须显式打出来，否则很容易被误当成真机结果。
  if (m_deviceInfo.softwareRasterizer) {
    LOG_WARN("==============================================================");
    LOG_WARN("正在使用软件光栅化实现: {} (设备: {})",
             m_deviceInfo.softwareVendor, m_deviceInfo.name);
    LOG_WARN("所有 GPU timings 反映的是 CPU 耗时，性能数据不具备参考价值。");
    LOG_WARN("若这是模拟器 / CI 环境属正常现象；若在真机上出现请检查驱动。");
    LOG_WARN("==============================================================");
  }

  if (!m_deviceInfo.profileSupported) {
    LOG_WARN("设备 {} 不满足 profile [{}]，部分能力可能缺失", m_deviceInfo.name,
             m_deviceInfo.profileChecked);
  }

  LOG_INFO("已选择物理设备[{}]: {} | vendor=0x{:04X} | 队列族={} | "
           "timestampPeriod={} ns | profile({})={}",
           m_deviceInfo.index, m_deviceInfo.name, m_deviceInfo.vendorId,
           m_familyIndex, m_timestampPeriod, m_deviceInfo.profileChecked,
           m_deviceInfo.profileSupported ? "支持" : "不支持");
}

// -----------------------------------------------------------------------
// 逻辑设备 + device 扩展（同样分必需 / 可选两档）
// -----------------------------------------------------------------------
void VulkanContext::createDevice(const ContextCreateInfo &info) {
  const auto extPropsResult =
      m_physicalDevice.enumerateDeviceExtensionProperties(nullptr);
  if (!extPropsResult.has_value()) {
    LOG_CRITICAL("vkEnumerateDeviceExtensionProperties 失败: {}",
                 describeResult(extPropsResult.result));
    throw std::runtime_error{"vkEnumerateDeviceExtensionProperties failed"};
  }

  const auto &extProps = extPropsResult.value;

  std::vector<const char *> deviceExtensions{};

  if (!m_headless) {
    static constexpr const char *kSwapchain[]{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    collect(kSwapchain, extProps, deviceExtensions, Requirement::Mandatory);
  }

  constexpr float kQueuePriority = 1.0f;
  const vk::DeviceQueueCreateInfo queueInfo{
      vk::DeviceQueueCreateInfo{}
          .setQueueFamilyIndex(m_familyIndex)
          .setQueueCount(1)
          .setPQueuePriorities(&kQueuePriority)};

  // 启用需要的 feature。本项目用 pipeline statistics 采集顶点/片元/计算
  // 着色器调用次数，而该能力必须在建设备时显式打开 —— 否则后续
  // vkCreateQueryPool 会以 VUID-VkQueryPoolCreateInfo-queryType-00791 直接失败。
  const vk::PhysicalDeviceFeatures availableFeatures =
      m_physicalDevice.getFeatures();

  vk::PhysicalDeviceFeatures enabledFeatures{};
  m_pipelineStatisticsEnabled = (availableFeatures.pipelineStatisticsQuery == VK_TRUE);
  enabledFeatures.pipelineStatisticsQuery =
      m_pipelineStatisticsEnabled ? VK_TRUE : VK_FALSE;

  const vk::DeviceCreateInfo deviceInfo{
      vk::DeviceCreateInfo{}
          .setQueueCreateInfos(queueInfo)
          .setPEnabledFeatures(&enabledFeatures)
          .setEnabledExtensionCount(
              static_cast<uint32_t>(deviceExtensions.size()))
          .setPpEnabledExtensionNames(deviceExtensions.data())};
  // 注意：Vulkan 1.1 起 device 层已废弃，不要再 setEnabledLayerCount。

  auto deviceResult = m_physicalDevice.createDevice(deviceInfo);
  if (!deviceResult.has_value()) {
    LOG_CRITICAL("vkCreateDevice 失败: {}",
                 describeResult(deviceResult.result));
    throw std::runtime_error{"vkCreateDevice failed: " +
                             describeResult(deviceResult.result)};
  }

  m_device = std::move(deviceResult.value);
  m_enabledDeviceExtensions = toOwnedList(deviceExtensions);

  LOG_INFO("Vulkan device 已创建 | extensions=[{}]",
           joinNames(deviceExtensions));

  // 装载 device 级函数
  volkLoadDevice(*m_device);
  VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Device{*m_device});
}

void VulkanContext::createQueue() {
  m_queue = m_device.getQueue(m_familyIndex, 0);
}

// -----------------------------------------------------------------------
// VMA：走 volk 提供的动态函数指针
// -----------------------------------------------------------------------
void VulkanContext::createAllocator() {
  VmaVulkanFunctions functions{};
  functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
  functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;

  VmaAllocatorCreateInfo createInfo{};
  createInfo.flags = 0;
  if (isDeviceExtensionEnabled(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
    createInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
  }
  createInfo.instance = *m_instance;
  createInfo.physicalDevice = *m_physicalDevice;
  createInfo.device = *m_device;
  createInfo.vulkanApiVersion = VK_API_VERSION_1_1;
  createInfo.pVulkanFunctions = &functions;

  VmaAllocator allocator{};
  if (vmaCreateAllocator(&createInfo, &allocator) != VK_SUCCESS) {
    LOG_CRITICAL("vmaCreateAllocator 失败");
    throw std::runtime_error{"vmaCreateAllocator failed"};
  }

  m_allocator.reset(new VmaAllocator{allocator});
}

// -----------------------------------------------------------------------
// 交换链；同时确定帧槽容量与初始并行帧数
// -----------------------------------------------------------------------
void VulkanContext::createSwapchain(const ContextCreateInfo &info) {
  if (m_headless) {
    // 容量固定为 frameCapacity，实际并行帧数取用户值并 clamp。
    m_frameCapacity = std::max(1u, info.frameCapacity);
    m_activeFramesInFlight =
        std::clamp(info.headlessFramesInFlight, 1u, m_frameCapacity);

    if (info.headlessFramesInFlight > m_frameCapacity) {
      LOG_WARN("headlessFramesInFlight={} 超过 frameCapacity={}，已调整为 {}",
               info.headlessFramesInFlight, m_frameCapacity,
               m_activeFramesInFlight);
    }

    LOG_INFO("headless 模式：跳过交换链 | 帧槽容量={} | 并行帧数={}",
             m_frameCapacity, m_activeFramesInFlight);
    return;
  }

  const auto caps = m_physicalDevice.getSurfaceCapabilitiesKHR(*m_surface);
  if (!caps.has_value()) {
    LOG_CRITICAL("vkGetPhysicalDeviceSurfaceCapabilitiesKHR 失败: {}",
                 describeResult(caps.result));
    throw std::runtime_error{"getSurfaceCapabilitiesKHR failed"};
  }

  const auto formats = m_physicalDevice.getSurfaceFormatsKHR(*m_surface);
  if (!formats.has_value() || formats.value.empty()) {
    LOG_CRITICAL("表面未暴露任何可用格式");
    throw std::runtime_error{"no surface format available"};
  }

  const auto presentModes =
      m_physicalDevice.getSurfacePresentModesKHR(*m_surface);
  if (!presentModes.has_value() || presentModes.value.empty()) {
    LOG_CRITICAL("表面未暴露任何可用 present mode");
    throw std::runtime_error{"no present mode available"};
  }

  // ---- 表面格式 ----
  vk::SurfaceFormatKHR surfaceFormat{info.preferredFormat,
                                     info.preferredColorSpace};
  const bool preferredAvailable = std::ranges::any_of(
      formats.value, [&info](const vk::SurfaceFormatKHR &candidate) {
        return candidate.format == info.preferredFormat &&
               candidate.colorSpace == info.preferredColorSpace;
      });
  if (!preferredAvailable) {
    if (formats.value.size() == 1 &&
        formats.value.front().format == vk::Format::eUndefined) {
      surfaceFormat = {info.preferredFormat, formats.value.front().colorSpace};
    } else {
      surfaceFormat = formats.value.front();
    }
  }

  // ---- Present mode：FIFO 一定被支持，作为兜底 ----
  vk::PresentModeKHR presentMode = vk::PresentModeKHR::eFifo;
  if (std::ranges::any_of(presentModes.value, [&info](vk::PresentModeKHR mode) {
        return mode == info.preferredPresentMode;
      })) {
    presentMode = info.preferredPresentMode;
  }

  // ---- 尺寸 ----
  vk::Extent2D extent{caps.value.currentExtent};
  if (caps.value.currentExtent.width == 0xFFFFFFFFu ||
      caps.value.currentExtent.height == 0xFFFFFFFFu) {
    extent.width =
        std::clamp(info.swapchainWidth, caps.value.minImageExtent.width,
                   caps.value.maxImageExtent.width);
    extent.height =
        std::clamp(info.swapchainHeight, caps.value.minImageExtent.height,
                   caps.value.maxImageExtent.height);
  }

  // ---- 图像数量 ----
  uint32_t imageCount =
      std::max(info.swapchainImageCount ? info.swapchainImageCount
                                        : caps.value.minImageCount,
               caps.value.minImageCount);
  if (caps.value.maxImageCount > 0) {
    imageCount = std::min(imageCount, caps.value.maxImageCount);
  }

  // ---- Composite alpha ----
  vk::CompositeAlphaFlagBitsKHR compositeAlpha =
      vk::CompositeAlphaFlagBitsKHR::eOpaque;
  if (!static_cast<bool>(caps.value.supportedCompositeAlpha &
                         vk::CompositeAlphaFlagBitsKHR::eOpaque)) {
    if (static_cast<bool>(caps.value.supportedCompositeAlpha &
                          vk::CompositeAlphaFlagBitsKHR::ePreMultiplied)) {
      compositeAlpha = vk::CompositeAlphaFlagBitsKHR::ePreMultiplied;
    } else if (static_cast<bool>(
                   caps.value.supportedCompositeAlpha &
                   vk::CompositeAlphaFlagBitsKHR::ePostMultiplied)) {
      compositeAlpha = vk::CompositeAlphaFlagBitsKHR::ePostMultiplied;
    } else {
      compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eInherit;
    }
  }

  const vk::SwapchainCreateInfoKHR createInfo{
      vk::SwapchainCreateInfoKHR{}
          .setSurface(*m_surface)
          .setMinImageCount(imageCount)
          .setImageFormat(surfaceFormat.format)
          .setImageColorSpace(surfaceFormat.colorSpace)
          .setImageExtent(extent)
          .setImageArrayLayers(1)
          .setImageUsage(vk::ImageUsageFlagBits::eColorAttachment |
                         vk::ImageUsageFlagBits::eTransferDst)
          .setImageSharingMode(vk::SharingMode::eExclusive)
          .setPreTransform(caps.value.currentTransform)
          .setCompositeAlpha(compositeAlpha)
          .setPresentMode(presentMode)
          .setClipped(VK_TRUE)
          .setOldSwapchain(nullptr)};

  auto swapchainResult = m_device.createSwapchainKHR(createInfo);
  if (!swapchainResult.has_value()) {
    LOG_CRITICAL("vkCreateSwapchainKHR 失败: {}",
                 describeResult(swapchainResult.result));
    throw std::runtime_error{"vkCreateSwapchainKHR failed: " +
                             describeResult(swapchainResult.result)};
  }
  m_swapchain = std::move(swapchainResult.value);

  // ---- 图像视图 + 每图一个 acquire 信号量 ----
  const auto images = m_swapchain.getImages();
  if (!images.has_value()) {
    LOG_CRITICAL("vkGetSwapchainImagesKHR 失败: {}",
                 describeResult(images.result));
    throw std::runtime_error{"getSwapchainImagesKHR failed"};
  }

  m_swapchainImages.clear();
  m_swapchainImages.reserve(images.value.size());

  const vk::ImageSubresourceRange subresourceRange{
      vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

  for (vk::Image image : images.value) {
    SwapchainImage slot{};
    slot.image = image;

    const vk::ImageViewCreateInfo viewInfo{
        vk::ImageViewCreateInfo{}
            .setImage(image)
            .setViewType(vk::ImageViewType::e2D)
            .setFormat(surfaceFormat.format)
            .setSubresourceRange(subresourceRange)};

    auto viewResult = m_device.createImageView(viewInfo);
    if (!viewResult.has_value()) {
      LOG_CRITICAL("vkCreateImageView 失败: {}",
                   describeResult(viewResult.result));
      throw std::runtime_error{"vkCreateImageView failed"};
    }
    slot.imageView = std::move(viewResult.value);

    auto semaphoreResult = m_device.createSemaphore(vk::SemaphoreCreateInfo{});
    if (!semaphoreResult.has_value()) {
      LOG_CRITICAL("vkCreateSemaphore 失败: {}",
                   describeResult(semaphoreResult.result));
      throw std::runtime_error{"vkCreateSemaphore failed"};
    }
    slot.availableSemaphore = std::move(semaphoreResult.value);

    m_swapchainImages.push_back(std::move(slot));
  }

  m_swapchainFormat = surfaceFormat.format;
  m_swapchainExtent = extent;

  const uint32_t createdImageCount =
      static_cast<uint32_t>(m_swapchainImages.size());

  // 容量必须至少覆盖交换链图像数，否则帧槽不够用；
  // 超出部分闲置，供 setFramesInFlight() 上调时直接使用。
  m_frameCapacity = std::max(std::max(1u, info.frameCapacity),
                             createdImageCount);
  // 有窗口时初始并行帧数恒等于交换链图像数。
  m_activeFramesInFlight = createdImageCount;

  LOG_INFO("交换链已创建 | {}x{} | format={} | images={} | presentMode={}",
           extent.width, extent.height, vk::to_string(surfaceFormat.format),
           createdImageCount, vk::to_string(presentMode));
  LOG_INFO("帧槽容量={} | 并行帧数={}", m_frameCapacity,
           m_activeFramesInFlight);
}

// -----------------------------------------------------------------------
// Query pool：容量 = 每帧条目数 × 帧槽容量
//
// 注意用的是【容量】而不是当前并行帧数：query pool 创建后大小不可变，
// 按容量分配后运行期调整帧数不会打乱既有帧的查询索引布局。
// -----------------------------------------------------------------------
void VulkanContext::createQueryPool() {
  const uint32_t itemCount = std::max(1u, m_maxQueryItemCount);
  const uint32_t frames = std::max(1u, m_frameCapacity);
  m_totalQueryItemCount = itemCount * frames;

  const vk::QueryPoolCreateInfo timestampInfo{
      vk::QueryPoolCreateInfo{}
          .setQueryType(vk::QueryType::eTimestamp)
          .setQueryCount(m_totalQueryItemCount)};

  const vk::QueryPoolCreateInfo occlusionInfo{
      vk::QueryPoolCreateInfo{}
          .setQueryType(vk::QueryType::eOcclusion)
          .setQueryCount(m_totalQueryItemCount)};

  constexpr vk::QueryPipelineStatisticFlags kStatistics =
      vk::QueryPipelineStatisticFlagBits::eInputAssemblyVertices |
      vk::QueryPipelineStatisticFlagBits::eInputAssemblyPrimitives |
      vk::QueryPipelineStatisticFlagBits::eVertexShaderInvocations |
      vk::QueryPipelineStatisticFlagBits::eClippingInvocations |
      vk::QueryPipelineStatisticFlagBits::eClippingPrimitives |
      vk::QueryPipelineStatisticFlagBits::eFragmentShaderInvocations |
      vk::QueryPipelineStatisticFlagBits::eComputeShaderInvocations;

  const vk::QueryPoolCreateInfo statisticInfo{
      vk::QueryPoolCreateInfo{}
          .setQueryType(vk::QueryType::ePipelineStatistics)
          .setQueryCount(m_totalQueryItemCount)
          .setPipelineStatistics(kStatistics)};

  struct PoolRequest {
    const char *name;
    const vk::QueryPoolCreateInfo *info;
    vk::raii::QueryPool &target;
  };

  std::vector<PoolRequest> requests{
      {"timestamp", &timestampInfo, m_timestampQueryPool},
      {"occlusion", &occlusionInfo, m_occlusionQueryPool},
  };

  if (m_pipelineStatisticsEnabled) {
    requests.push_back({"pipelineStatistic", &statisticInfo,
                        m_pipelineStatisticQueryPool});
  } else {
    // 设备不支持就退化：统计查询不可用，但 timestamp / occlusion 照常工作。
    LOG_WARN("设备不支持 pipelineStatisticsQuery，已跳过统计查询池");
  }

  for (PoolRequest &request : requests) {
    auto result = m_device.createQueryPool(*request.info);
    if (!result.has_value()) {
      LOG_CRITICAL("创建 {} query pool 失败: {}", request.name,
                   describeResult(result.result));
      throw std::runtime_error{std::string{"vkCreateQueryPool failed: "} +
                               request.name};
    }
    request.target = std::move(result.value);
  }
}

void VulkanContext::createCommandPool() {
  const vk::CommandPoolCreateInfo createInfo{
      vk::CommandPoolCreateInfo{}
          .setFlags(vk::CommandPoolCreateFlagBits::eResetCommandBuffer)
          .setQueueFamilyIndex(m_familyIndex)};

  auto result = m_device.createCommandPool(createInfo);
  if (!result.has_value()) {
    LOG_CRITICAL("vkCreateCommandPool 失败: {}", describeResult(result.result));
    throw std::runtime_error{"vkCreateCommandPool failed"};
  }
  m_commandPool = std::move(result.value);
}

void VulkanContext::createStaticDescriptorPool(const ContextCreateInfo &info) {
  const vk::DescriptorPoolCreateInfo createInfo{
      vk::DescriptorPoolCreateInfo{}
          .setFlags(vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet)
          .setMaxSets(info.maxStaticDescriptorSets)
          .setPoolSizes(info.staticDescriptorPoolSizes)};

  auto result = m_device.createDescriptorPool(createInfo);
  if (!result.has_value()) {
    LOG_CRITICAL("vkCreateDescriptorPool 失败: {}",
                 describeResult(result.result));
    throw std::runtime_error{"vkCreateDescriptorPool failed"};
  }

  m_staticDescriptorPool = std::move(result.value);
  // 具体的 DescriptorSet 要等上层注册 DescriptorSetLayout
  // 之后再分配，这里只建池。
}

void VulkanContext::createPipelineCache(const ContextCreateInfo &info) {
  m_pipelineCachePath = resolvePipelineCachePath(info);

  std::vector<uint8_t> initialData{};

  if (!m_pipelineCachePath.empty()) {
    std::string readError{};
    std::vector<uint8_t> fileData =
        readFileBytes(fs::path{m_pipelineCachePath}, readError);

    if (!readError.empty()) {
      LOG_WARN("读取管线缓存 '{}' 失败: {}", m_pipelineCachePath, readError);
    } else if (fileData.empty()) {
      LOG_INFO("未找到管线缓存 '{}'，将从空缓存开始", m_pipelineCachePath);
    } else {
      const CacheCompatibility compatibility =
          checkPipelineCacheHeader(fileData, m_properties);

      if (compatibility.valid) {
        initialData = std::move(fileData);
        LOG_INFO("已加载管线缓存 '{}'（{} 字节）", m_pipelineCachePath,
                 initialData.size());
      } else {
        // 不匹配就丢弃重建。硬塞给驱动可能让所有管线编译失败，
        // 而缓存本身只是加速手段，丢了不致命。
        LOG_INFO("管线缓存 '{}' 已失效，将重建（原因：{}）",
                 m_pipelineCachePath, compatibility.reason);
      }
    }
  }

  const vk::PipelineCacheCreateInfo createInfo{
      vk::PipelineCacheCreateInfo{}
          .setInitialDataSize(initialData.size())
          .setPInitialData(initialData.data())};

  auto result = m_device.createPipelineCache(createInfo);

  // 即使自己校验通过，驱动仍可能拒绝（例如驱动内部格式微调）。
  // 这时退回空缓存重试一次，而不是让整个初始化失败 —— 缓存不是必需品。
  if (!result.has_value() && !initialData.empty()) {
    LOG_WARN("带初始数据创建管线缓存失败（{}），改用空缓存重试",
             describeResult(result.result));

    result = m_device.createPipelineCache(vk::PipelineCacheCreateInfo{});
    if (result.has_value()) {
      LOG_WARN("管线缓存 '{}' 已失效并被丢弃", m_pipelineCachePath);
    }
  }

  if (!result.has_value()) {
    LOG_CRITICAL("vkCreatePipelineCache 失败: {}",
                 describeResult(result.result));
    throw std::runtime_error{"vkCreatePipelineCache failed"};
  }

  m_pipelineCache = std::move(result.value);
}

std::string
VulkanContext::resolvePipelineCachePath(const ContextCreateInfo &info) const {
  if (!info.enablePipelineCache) {
    return {};
  }
  if (!info.pipelineCachePath.empty()) {
    return info.pipelineCachePath;
  }

  // 默认放在 SDL 的用户可写目录（Windows: %APPDATA%/<org>/<app>/）
  char *prefPath = SDL_GetPrefPath(nullptr, info.appName);
  if (prefPath == nullptr) {
    LOG_WARN("SDL_GetPrefPath 失败，管线缓存持久化已禁用");
    return {};
  }

  std::string path{prefPath};
  SDL_free(prefPath);
  path += info.appName;
  path += kPipelineCacheFileSuffix;
  return path;
}

std::vector<uint8_t> VulkanContext::fetchPipelineCacheData() const {
  if (static_cast<VkDevice>(*m_device) == VK_NULL_HANDLE ||
      static_cast<VkPipelineCache>(*m_pipelineCache) == VK_NULL_HANDLE) {
    return {};
  }

  // 这里刻意用 volk 的 C API 而不是 vk::raii::PipelineCache::getData()：
  // 后者在 VULKAN_HPP_NO_EXCEPTIONS 下走 resultCheck，失败只会触发 assert，
  // 返回不完整的 blob 且无法感知 —— 写坏了反而会害了下次启动。
  const VkDevice device = static_cast<VkDevice>(*m_device);
  const VkPipelineCache cache = static_cast<VkPipelineCache>(*m_pipelineCache);

  size_t dataSize = 0;
  VkResult vkResult = vkGetPipelineCacheData(device, cache, &dataSize, nullptr);
  if (vkResult != VK_SUCCESS) {
    LOG_ERROR("vkGetPipelineCacheData（查询大小）失败: {}",
              describeResult(static_cast<vk::Result>(vkResult)));
    return {};
  }
  if (dataSize == 0) {
    return {}; // 还没有任何管线被编译进去
  }

  std::vector<uint8_t> data(dataSize);
  vkResult = vkGetPipelineCacheData(device, cache, &dataSize, data.data());
  if (vkResult != VK_SUCCESS) {
    LOG_ERROR("vkGetPipelineCacheData（取数据）失败: {}",
              describeResult(static_cast<vk::Result>(vkResult)));
    return {};
  }

  data.resize(dataSize);
  return data;
}

bool VulkanContext::writePipelineCacheFile(std::string_view path,
                                           const std::vector<uint8_t> &data,
                                           std::string &error) const {
  if (path.empty()) {
    error = "路径为空";
    return false;
  }
  return writeFileBytesAtomic(fs::path{path}, data, error);
}

bool VulkanContext::savePipelineCache(std::string_view path) {
  if (static_cast<VkDevice>(*m_device) == VK_NULL_HANDLE ||
      static_cast<VkPipelineCache>(*m_pipelineCache) == VK_NULL_HANDLE) {
    return false;
  }

  const std::string targetPath = path.empty() ? m_pipelineCachePath
                                             : std::string{path};
  if (targetPath.empty()) {
    return false; // 未启用持久化
  }

  const std::vector<uint8_t> data = fetchPipelineCacheData();
  if (data.empty()) {
    LOG_DEBUG("管线缓存为空，跳过写入 '{}'", targetPath);
    return false;
  }

  std::string error{};
  if (!writePipelineCacheFile(targetPath, data, error)) {
    LOG_ERROR("写入管线缓存 '{}' 失败: {}", targetPath, error);
    return false;
  }

  LOG_INFO("管线缓存已写入 '{}'（{} 字节）", targetPath, data.size());
  return true;
}

VulkanContext::~VulkanContext() noexcept {
  // 先排空在飞行帧：不能在还有 command buffer 引用 fence / command pool
  // 的情况下销毁它们。此时各 Vulkan 对象都还有效。
  try {
    flushInFlightFrames();
  } catch (const std::exception &e) {
    LOG_ERROR("析构时排空在飞行帧异常: {}", e.what());
  } catch (...) {
  }

  // 此时 m_device / m_pipelineCache 都仍有效：m_pipelineCache 声明在
  // m_device 之后，成员按声明逆序析构，所以缓存先销毁、设备后销毁。
  // 反过来就不成立了 —— 如果哪天调整了成员声明顺序，这里会静默失效。
  try {
    savePipelineCache();
  } catch (const std::exception &e) {
    LOG_ERROR("析构时保存管线缓存异常: {}", e.what());
  } catch (...) {
    LOG_ERROR("析构时保存管线缓存发生未知异常");
  }
}

// -----------------------------------------------------------------------
// 帧环缓冲：每帧一套 command buffer / 描述符池 / fence / present 信号量
// -----------------------------------------------------------------------
void VulkanContext::allocateRingBuffer(const ContextCreateInfo &info) {
  // 按【容量】分配，运行期不再重建 —— 这是「超配 + 软上限」策略的核心。
  const uint32_t frames = std::max(1u, m_frameCapacity);
  m_frameCapacity = frames;

  // 并行帧数在此刻做最后校正（headless 时 createSwapchain 已 clamp 过一次，
  // 这里再兜一次，防止 frameCapacity 被上调后 active 反而越界）。
  m_activeFramesInFlight = std::clamp(m_activeFramesInFlight, 1u, frames);

  // 一次性把 command buffer 全部分配出来，再逐个转移给各帧槽。
  const vk::CommandBufferAllocateInfo commandBufferInfo{
      vk::CommandBufferAllocateInfo{}
          .setCommandPool(*m_commandPool)
          .setLevel(vk::CommandBufferLevel::ePrimary)
          .setCommandBufferCount(frames)};

  auto commandBuffers = m_device.allocateCommandBuffers(commandBufferInfo);
  if (!commandBuffers.has_value()) {
    LOG_CRITICAL("vkAllocateCommandBuffers 失败: {}",
                 describeResult(commandBuffers.result));
    throw std::runtime_error{"vkAllocateCommandBuffers failed"};
  }

  m_ringBuffer.clear();
  m_ringBuffer.resize(frames);

  for (uint32_t index = 0; index < frames; ++index) {
    FrameSlot &slot = m_ringBuffer[index];

    slot.commandBuffer = std::move(commandBuffers.value[index]);

    // 每帧独立的描述符池：池子随帧回收，避免帧间分配互相挤占。
    const vk::DescriptorPoolCreateInfo poolInfo{
        vk::DescriptorPoolCreateInfo{}
            .setMaxSets(info.maxStaticDescriptorSets)
            .setPoolSizes(info.staticDescriptorPoolSizes)};

    auto poolResult = m_device.createDescriptorPool(poolInfo);
    if (!poolResult.has_value()) {
      LOG_CRITICAL("创建第 {} 帧描述符池失败: {}", index,
                   describeResult(poolResult.result));
      throw std::runtime_error{"vkCreateDescriptorPool failed for frame slot"};
    }
    slot.descriptorPool = std::move(poolResult.value);

    // 初始置为已触发，保证第一帧的 waitFences 立即返回。
    auto fenceResult = m_device.createFence(
        vk::FenceCreateInfo{}.setFlags(vk::FenceCreateFlagBits::eSignaled));
    if (!fenceResult.has_value()) {
      LOG_CRITICAL("创建第 {} 帧 fence 失败: {}", index,
                   describeResult(fenceResult.result));
      throw std::runtime_error{"vkCreateFence failed for frame slot"};
    }
    slot.frameFence = std::move(fenceResult.value);

    // headless 没有 present，renderFinishedSemaphore 保持 nullptr。
    if (!m_headless) {
      auto semaphoreResult =
          m_device.createSemaphore(vk::SemaphoreCreateInfo{});
      if (!semaphoreResult.has_value()) {
        LOG_CRITICAL("创建第 {} 帧信号量失败: {}", index,
                     describeResult(semaphoreResult.result));
        throw std::runtime_error{"vkCreateSemaphore failed for frame slot"};
      }
      slot.renderFinishedSemaphore = std::move(semaphoreResult.value);
    }

    slot.timestampQueries.assign(m_maxQueryItemCount, 0u);
    slot.pipelineStatisticQueries.assign(m_maxQueryItemCount, 0u);
    slot.occlusionQueries.assign(m_maxQueryItemCount, 0u);

    slot.inFlight = false;
    slot.frameId = 0;
  }

  LOG_INFO("帧环缓冲已分配 | 容量={} | 并行帧数={}", frames,
           m_activeFramesInFlight);
}

// -----------------------------------------------------------------------
// 帧环缓冲：运行期可调接口
// -----------------------------------------------------------------------

vk::Image VulkanContext::swapchainImage(uint32_t index) const noexcept {
  return index < m_swapchainImages.size() ? m_swapchainImages[index].image
                                          : vk::Image{};
}

const vk::raii::ImageView &
VulkanContext::swapchainImageView(uint32_t index) const {
  static const vk::raii::ImageView kEmpty{nullptr};
  if (index >= m_swapchainImages.size()) {
    LOG_ERROR("交换链图像索引 {} 越界（共 {}）", index,
              m_swapchainImages.size());
    return kEmpty;
  }
  return m_swapchainImages[index].imageView;
}

const vk::raii::Semaphore &
VulkanContext::swapchainAvailableSemaphore(uint32_t index) const {
  static const vk::raii::Semaphore kEmpty{nullptr};
  if (index >= m_swapchainImages.size()) {
    LOG_ERROR("交换链图像索引 {} 越界（共 {}）", index,
              m_swapchainImages.size());
    return kEmpty;
  }
  return m_swapchainImages[index].availableSemaphore;
}

VulkanContext::FrameSlot *
VulkanContext::frameSlot(uint32_t index, const char *what) {
  if (index >= m_ringBuffer.size()) {
    LOG_ERROR("帧槽索引 {} 越界（容量 {}），访问 {} 失败", index,
              m_ringBuffer.size(), what);
    return nullptr;
  }
  return &m_ringBuffer[index];
}

VulkanContext::FrameSlot const *
VulkanContext::frameSlot(uint32_t index, const char *what) const {
  if (index >= m_ringBuffer.size()) {
    LOG_ERROR("帧槽索引 {} 越界（容量 {}），访问 {} 失败", index,
              m_ringBuffer.size(), what);
    return nullptr;
  }
  return &m_ringBuffer[index];
}

bool VulkanContext::setFramesInFlight(uint32_t n) {
  const uint32_t capacity = m_frameCapacity;

  // 有窗口时并行帧数不应超过交换链图像数：
  // 再多也没有额外的后备缓冲可用，只会让 acquire 空等。
  const uint32_t imageCount = static_cast<uint32_t>(m_swapchainImages.size());
  const uint32_t upper = m_headless ? capacity : std::min(capacity, imageCount);

  uint32_t target = n;
  if (target == 0u) {
    LOG_WARN("并行帧数不能为 0，已调整为 1");
    target = 1u;
  }
  if (target > upper) {
    LOG_WARN("请求的并行帧数 {} 超过上限 {}，已调整", target, upper);
    target = upper;
  }

  if (target == m_activeFramesInFlight) {
    return true;
  }

  // 关键：取模映射随帧数变化（frameIndex % N），
  // 新映射到的槽位可能仍在飞行中，因此切换前必须把时间线排空。
  flushInFlightFrames();

  LOG_INFO("并行帧数: {} -> {}", m_activeFramesInFlight, target);
  m_activeFramesInFlight = target;
  return true;
}

void VulkanContext::flushInFlightFrames() {
  for (uint32_t index = 0; index < static_cast<uint32_t>(m_ringBuffer.size());
       ++index) {
    FrameSlot &slot = m_ringBuffer[index];
    if (!slot.inFlight) {
      continue;
    }

    const vk::Result waitResult =
        m_device.waitForFences(*slot.frameFence, VK_TRUE, UINT64_MAX);
    if (waitResult != vk::Result::eSuccess) {
      LOG_ERROR("等待第 {} 帧 fence 失败: {}", index, describeResult(waitResult));
      continue;
    }

    m_device.resetFences(*slot.frameFence);
    slot.inFlight = false;
  }
}

uint32_t VulkanContext::beginFrame() {
  // 用【并行帧数】而不是容量取模：
  // 这样等待的 fence 恰好是 N 帧之前的提交，流水线深度就等于 N。
  // 索引 >= N 的槽位在这次配置下不会被用到。
  const uint32_t slotIndex =
      static_cast<uint32_t>(m_frameIndex % m_activeFramesInFlight);
  FrameSlot &slot = m_ringBuffer[slotIndex];

  if (slot.inFlight) {
    const vk::Result waitResult =
        m_device.waitForFences(*slot.frameFence, VK_TRUE, UINT64_MAX);
    if (waitResult != vk::Result::eSuccess) {
      LOG_ERROR("等待第 {} 帧 fence 失败: {}", slotIndex,
                describeResult(waitResult));
    }
    m_device.resetFences(*slot.frameFence);
    slot.inFlight = false;
  }

  // 每帧独立的描述符池随帧回收，避免帧间分配互相挤占。
  slot.descriptorPool.reset();
  slot.commandBuffer.reset();

  slot.frameId = m_frameIndex;
  // 一旦 begin，就假定调用方会提交并把 fence 打上信号；
  // 若调用方忘了提交，下一圈会阻塞 —— 这比静默复用在飞行中的资源安全。
  slot.inFlight = true;

  ++m_frameIndex;
  return slotIndex;
}

const vk::raii::CommandBuffer &
VulkanContext::frameCommandBuffer(uint32_t slotIndex) const {
  static const vk::raii::CommandBuffer kEmpty{nullptr};
  const FrameSlot *slot = frameSlot(slotIndex, "commandBuffer");
  return slot ? slot->commandBuffer : kEmpty;
}

const vk::raii::Fence &VulkanContext::frameFence(uint32_t slotIndex) const {
  static const vk::raii::Fence kEmpty{nullptr};
  const FrameSlot *slot = frameSlot(slotIndex, "frameFence");
  return slot ? slot->frameFence : kEmpty;
}

const vk::raii::Semaphore &
VulkanContext::frameRenderFinishedSemaphore(uint32_t slotIndex) const {
  static const vk::raii::Semaphore kEmpty{nullptr};
  const FrameSlot *slot = frameSlot(slotIndex, "renderFinishedSemaphore");
  return slot ? slot->renderFinishedSemaphore : kEmpty;
}

const vk::raii::DescriptorPool &
VulkanContext::frameDescriptorPool(uint32_t slotIndex) const {
  static const vk::raii::DescriptorPool kEmpty{nullptr};
  const FrameSlot *slot = frameSlot(slotIndex, "descriptorPool");
  return slot ? slot->descriptorPool : kEmpty;
}

std::vector<uint64_t> &
VulkanContext::frameTimestampResults(uint32_t slotIndex) {
  static std::vector<uint64_t> kEmpty{};
  FrameSlot *slot = frameSlot(slotIndex, "timestampQueries");
  return slot ? slot->timestampQueries : kEmpty;
}

std::vector<uint64_t> &
VulkanContext::frameStatisticResults(uint32_t slotIndex) {
  static std::vector<uint64_t> kEmpty{};
  FrameSlot *slot = frameSlot(slotIndex, "pipelineStatisticQueries");
  return slot ? slot->pipelineStatisticQueries : kEmpty;
}

std::vector<uint64_t> &
VulkanContext::frameOcclusionResults(uint32_t slotIndex) {
  static std::vector<uint64_t> kEmpty{};
  FrameSlot *slot = frameSlot(slotIndex, "occlusionQueries");
  return slot ? slot->occlusionQueries : kEmpty;
}

bool VulkanContext::isDeviceExtensionEnabled(
    std::string_view name) const noexcept {
  return std::ranges::any_of(m_enabledDeviceExtensions,
                             [name](const std::string &entry) {
                               return std::string_view{entry} == name;
                             });
}

bool VulkanContext::isInstanceExtensionEnabled(
    std::string_view name) const noexcept {
  return std::ranges::any_of(m_enabledInstanceExtensions,
                             [name](const std::string &entry) {
                               return std::string_view{entry} == name;
                             });
}

} // namespace vk1_1
