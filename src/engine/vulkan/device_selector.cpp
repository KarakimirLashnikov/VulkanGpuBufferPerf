#include "device_selector.hpp"

// Vulkan Profiles（header-only）。
// 必须放在 volk 之后 —— volk 已定义 VK_NO_PROTOTYPES，
// 而本头文件会 #include <vulkan/vulkan.h>，顺序反了会触发 volk 的 #error。
//
// 这份头文件由 KhronosGroup/Vulkan-Profiles 的官方脚本
// (scripts/gen_profiles_solution.py) 基于 VP_ANDROID_baseline_2021.json 与
// VP_LUNARG_minimum_requirements.json 生成，故为 vendored 产物。
#include "profiles/vulkan_profiles.hpp"

#include "core/log.hpp"

#include <algorithm>
#include <limits>

namespace {
// -----------------------------------------------------------------------
// 软件光栅化实现特征库
//
// 低端安卓的真机调试经常被迫跑在 SwiftShader 上（尤其是没有 GPU 的模拟器），
// 这时所有 timings 都是 CPU 耗时，必须显式识别出来。
// -----------------------------------------------------------------------
struct SoftwareSignature {
  std::string_view nameToken; ///< deviceName 中的关键词（不区分大小写）
  std::string_view label;     ///< 供日志展示的名字
};

// ---- 1) 按设备名关键词匹配：最可靠，能区分同一 vendor 下的软件/硬件驱动 ----
// 顺序：越具体的放前面，避免被泛化条目抢先命中。
constexpr SoftwareSignature kSoftwareSignatures[]{
    {"swiftshader", "SwiftShader (Google)"},
    {"llvmpipe", "llvmpipe (Mesa)"},
    {"lavapipe", "lavapipe (Mesa)"},
    {"softpipe", "softpipe (Mesa)"},
    {"microsoft basic render", "Microsoft Basic Render Driver"},
    {"microsoft basic display", "Microsoft Basic Display Adapter"},
    {"vmware svga", "VMware SVGA 3D"},
    {"virtualbox graphics", "VirtualBox Graphics Adapter"},
    {"virgl", "virgl (QEMU/KVM)"},
    {"virtio", "virtio-gpu"},
    {"pocl", "PoCL (Portable Computing Language)"},
    {"software rasterizer", "Generic software rasterizer"},
};

// ---- 2) 纯软件 vendor 黑名单兜底 ----
//
// 关键：这里刻意【不包含】Mesa 的 0x10005。
// Mesa 同时提供 llvmpipe/lavapipe（纯软件）与 RADV/ANV/iris（真实硬件驱动），
// 按 vendorId 一刀切会把 AMD/Intel 的 Mesa 硬件驱动误判成软件实现 —— 实测中
// "AMD Radeon Graphics (RADV RENOIR)" 就因此被误报过。
// 软件 Mesa 驱动一律走上面的设备名匹配。
struct SoftwareVendor {
  uint32_t vendorId;
  std::string_view label;
};

constexpr SoftwareVendor kSoftwareVendors[]{
    {0x1AE0u, "SwiftShader (Google)"},
    {0x1414u, "Microsoft Basic Render Driver"},
    {0x10006u, "PoCL (Portable Computing Language)"},
    {0x15ADu, "VMware SVGA 3D"},
    {0x80EEu, "VirtualBox Graphics Adapter"},
    {0x1AF4u, "virtio-gpu / virgl"},
};

[[nodiscard]] bool containsCaseInsensitive(std::string_view haystack,
                                           std::string_view needle) noexcept {
  if (needle.empty() || haystack.size() < needle.size()) {
    return false;
  }

  const auto toLower = [](char c) constexpr noexcept -> char {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  };

  const size_t lastStart = haystack.size() - needle.size();
  for (size_t offset = 0; offset <= lastStart; ++offset) {
    bool matched = true;
    for (size_t i = 0; i < needle.size(); ++i) {
      if (toLower(haystack[offset + i]) != toLower(needle[i])) {
        matched = false;
        break;
      }
    }
    if (matched) {
      return true;
    }
  }
  return false;
}

// -----------------------------------------------------------------------
// 评分权重
//
// 针对低端安卓 + GPU buffer 性能测量调优：
//  - 类别分是主项，但集显不重罚（移动端没有独显这一档）
//  - 显存只做温和加分：低端机普遍 1~2GB 共享内存，权重给高会导致
//    同型号不同 SKU 之间抖动，反而选不稳
//  - profile 与 timestamp/compute 是硬门槛而非加分项
// -----------------------------------------------------------------------
constexpr int64_t kScoreSoftware = 0; // 软件实现垫底
constexpr int64_t kScoreUnknown = 300;
constexpr int64_t kScoreVirtualGpu = 200; // 穿透可能很慢，低于 Unknown
constexpr int64_t kScoreIntegrated = 700; // 移动平台主力
constexpr int64_t kScoreDiscrete = 1000;

constexpr int64_t kScoreProfileSupported = 500;
constexpr int64_t kScorePreferenceBonus = 400;

constexpr int64_t kScoreMemoryPerMiB = 1; // 每 64 MiB +1
constexpr int64_t kScoreMemoryUnitBytes = 64 * 1024 * 1024;
constexpr int64_t kScoreMemoryCap = 300; // 显存加分封顶，避免压过类别分

constexpr int64_t kScoreNoDeviceLocalMemory = -400;
constexpr int64_t kScoreSoftwarePenalty = -1500;
constexpr int64_t kScoreApiVersionBelow11 = -150;
} // namespace

namespace vk1_1 {
std::string_view deviceClassName(DeviceClass deviceClass) noexcept {
  switch (deviceClass) {
  case DeviceClass::Discrete:
    return "Discrete";
  case DeviceClass::Integrated:
    return "Integrated";
  case DeviceClass::VirtualGpu:
    return "VirtualGpu";
  case DeviceClass::SoftwareCpu:
    return "SoftwareCpu";
  case DeviceClass::Unknown:
    break;
  }
  return "Unknown";
}

std::string_view
detectSoftwareRasterizer(uint32_t vendorId, vk::PhysicalDeviceType type,
                         std::string_view deviceName) noexcept {
  // 1) 设备名关键词优先 —— 最可靠，能区分同一 vendor 下的软件/硬件驱动
  for (const SoftwareSignature &signature : kSoftwareSignatures) {
    if (containsCaseInsensitive(deviceName, signature.nameToken)) {
      return signature.label;
    }
  }

  // 2) 驱动自报 eCpu
  if (type == vk::PhysicalDeviceType::eCpu) {
    return "CPU implementation";
  }

  // 3) 纯软件 vendor 兜底（不含 Mesa，理由见 kSoftwareVendors 注释）
  for (const SoftwareVendor &vendor : kSoftwareVendors) {
    if (vendor.vendorId == vendorId) {
      return vendor.label;
    }
  }

  return {};
}

DeviceClass classifyDevice(vk::PhysicalDeviceType type,
                           bool software) noexcept {
  if (software) {
    return DeviceClass::SoftwareCpu;
  }

  switch (type) {
  case vk::PhysicalDeviceType::eDiscreteGpu:
    return DeviceClass::Discrete;
  case vk::PhysicalDeviceType::eIntegratedGpu:
    return DeviceClass::Integrated;
  case vk::PhysicalDeviceType::eVirtualGpu:
    return DeviceClass::VirtualGpu;
  case vk::PhysicalDeviceType::eCpu:
    return DeviceClass::SoftwareCpu;
  default:
    return DeviceClass::Unknown;
  }
}

std::string_view resolveDefaultProfileName() noexcept {
#if defined(__ANDROID__)
  return VP_ANDROID_BASELINE_2021_NAME;
#else
  return VP_LUNARG_MINIMUM_REQUIREMENTS_1_1_NAME;
#endif
}

std::vector<std::string> enumerateAvailableProfiles() {
  uint32_t count = 0;
  vpGetProfiles(&count, nullptr);

  std::vector<VpProfileProperties> properties(count);
  if (count > 0) {
    vpGetProfiles(&count, properties.data());
  }

  std::vector<std::string> names{};
  names.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    names.emplace_back(properties[i].profileName);
  }
  return names;
}

std::vector<DeviceCandidate>
inspectPhysicalDevices(const vk::raii::Instance &instance,
                       const vk::raii::SurfaceKHR *surface,
                       const DeviceSelectionConfig &config) {
  const auto enumeration = instance.enumeratePhysicalDevices();
  if (!enumeration.has_value() || enumeration.value.empty()) {
    return {};
  }

  const auto &devices = enumeration.value;

  // ---- 解析最终要用的 profile ----
  const std::string profileName = config.profileName.empty()
                                      ? std::string{resolveDefaultProfileName()}
                                      : config.profileName;

  uint32_t profileSpec = config.profileSpecVersion;
  if (profileSpec == 0u) {
    // 未显式指定时，从运行时可用列表里取该 profile 自带的 spec 版本。
    uint32_t availableCount = 0;
    vpGetProfiles(&availableCount, nullptr);
    std::vector<VpProfileProperties> available(availableCount);
    if (availableCount > 0) {
      vpGetProfiles(&availableCount, available.data());
    }

    for (const VpProfileProperties &candidate : available) {
      if (profileName == candidate.profileName) {
        profileSpec = candidate.specVersion;
        break;
      }
    }
  }

  const bool profileKnown = (profileSpec != 0u);
  if (!profileKnown) {
    LOG_WARN("profile [{}] 不在运行时可用列表中，跳过 profile 校验",
             profileName);
  }

  std::vector<DeviceCandidate> candidates{};
  candidates.reserve(devices.size());

  for (uint32_t index = 0; index < static_cast<uint32_t>(devices.size());
       ++index) {
    const vk::raii::PhysicalDevice &device = devices[index];

    DeviceCandidate candidate{};
    candidate.index = index;

    const vk::PhysicalDeviceProperties properties = device.getProperties();
    candidate.name = properties.deviceName.data();
    // 注意：Vulkan-Hpp 用的是 vendorID / deviceID（ID 大写），
    // 与 C API 的 VkPhysicalDeviceProperties::vendorID 保持一致。
    candidate.vendorId = properties.vendorID;
    candidate.deviceId = properties.deviceID;
    candidate.driverVersion = properties.driverVersion;
    candidate.apiVersion = properties.apiVersion;
    candidate.type = properties.deviceType;
    candidate.timestampPeriod = properties.limits.timestampPeriod;
    candidate.maxImageDimension2D = properties.limits.maxImageDimension2D;

    // ---- 软件实现检测 ----
    const std::string_view softwareLabel = detectSoftwareRasterizer(
        candidate.vendorId, candidate.type, candidate.name);
    candidate.softwareRasterizer = !softwareLabel.empty();
    candidate.softwareVendor = std::string{softwareLabel};
    candidate.deviceClass =
        classifyDevice(candidate.type, candidate.softwareRasterizer);

    // ---- 显存：统计所有 DEVICE_LOCAL 堆 ----
    const vk::PhysicalDeviceMemoryProperties memoryProperties =
        device.getMemoryProperties();
    VkDeviceSize localMemory = 0;
    for (uint32_t heapIndex = 0; heapIndex < memoryProperties.memoryHeapCount;
         ++heapIndex) {
      if (static_cast<bool>(memoryProperties.memoryHeaps[heapIndex].flags &
                            vk::MemoryHeapFlagBits::eDeviceLocal)) {
        localMemory += memoryProperties.memoryHeaps[heapIndex].size;
      }
    }
    candidate.deviceLocalMemory = localMemory;

    // ---- 队列族：需要同时满足 图形 / 计算 / 传输，且（非 headless 时）支持
    // present ----
    constexpr vk::QueueFlags kRequiredFlags = vk::QueueFlagBits::eGraphics |
                                              vk::QueueFlagBits::eCompute |
                                              vk::QueueFlagBits::eTransfer;

    const std::vector<vk::QueueFamilyProperties> families =
        device.getQueueFamilyProperties();
    candidate.queueFamilyIndex = std::numeric_limits<uint32_t>::max();

    for (uint32_t familyIndex = 0;
         familyIndex < static_cast<uint32_t>(families.size()); ++familyIndex) {
      const vk::QueueFlags flags = families[familyIndex].queueFlags;
      if (families[familyIndex].queueCount == 0) {
        continue;
      }
      if (config.requireGraphics &&
          !static_cast<bool>(flags & vk::QueueFlagBits::eGraphics)) {
        continue;
      }
      if (config.requireCompute &&
          !static_cast<bool>(flags & vk::QueueFlagBits::eCompute)) {
        continue;
      }
      if (!static_cast<bool>(flags & vk::QueueFlagBits::eTransfer)) {
        continue;
      }

      // surface 是指针：第一次 * 解引用指针得 raii::SurfaceKHR，
      // 第二次 * 调用它的 operator*() 得 vk::SurfaceKHR（C++ 句柄）。
      if (config.requirePresent && surface != nullptr &&
          static_cast<VkSurfaceKHR>(**surface) != VK_NULL_HANDLE) {
        const auto support =
            device.getSurfaceSupportKHR(familyIndex, **surface);
        if (!support.has_value() || support.value == 0u) {
          continue;
        }
      }

      candidate.queueFamilyIndex = familyIndex;
      candidate.graphics =
          static_cast<bool>(flags & vk::QueueFlagBits::eGraphics);
      candidate.compute =
          static_cast<bool>(flags & vk::QueueFlagBits::eCompute);
      candidate.queueRequirementsMet = true;
      break;
    }

    // ---- timestamp query 支持 ----
    // timestampPeriod == 0 意味着该设备根本不支持 timestamp 查询，
    // 本项目测的就是 GPU 时间，属于硬需求。
    candidate.timestampQuery = (properties.limits.timestampPeriod > 0.0f);

    // ---- profile 校验 ----
    candidate.profileChecked = profileName;
    if (!profileKnown) {
      // 无法校验时视为通过，避免把设备全否掉
      candidate.profileSupported = true;
      candidate.notes.emplace_back("profile 不可用，未校验");
    } else {
      VpProfileProperties target{};
      // VpProfileProperties::profileName 是定长数组，逐字节拷入并保证结尾 '\0'
      const size_t copyLength =
          std::min(profileName.size(),
                   static_cast<size_t>(VP_MAX_PROFILE_NAME_SIZE - 1u));
      std::copy_n(profileName.begin(), copyLength, target.profileName);
      target.profileName[copyLength] = '\0';
      target.specVersion = profileSpec;

      VkBool32 supported = VK_FALSE;
      // raii 句柄的 operator*() 返回的是 C++ 句柄（vk::Instance 等），
      // 需要再显式转成 C 句柄才能喂给 profile 库。
      const VkResult result = vpGetPhysicalDeviceProfileSupport(
          static_cast<VkInstance>(*instance),
          static_cast<VkPhysicalDevice>(*device), &target, &supported);

      if (result != VK_SUCCESS) {
        candidate.profileSupported = false;
        candidate.notes.emplace_back("vpGetPhysicalDeviceProfileSupport 失败");
      } else {
        candidate.profileSupported = (supported == VK_TRUE);
        if (!candidate.profileSupported) {
          candidate.notes.emplace_back("不满足 profile " + profileName);
        }
      }
    }

    // ===================== 硬门槛 =====================
    bool eligible = true;

    if (config.requireGraphics && !candidate.graphics) {
      eligible = false;
      candidate.notes.emplace_back("缺少图形队列");
    }
    if (config.requireCompute && !candidate.compute) {
      eligible = false;
      candidate.notes.emplace_back("缺少计算队列");
    }
    if (!candidate.queueRequirementsMet) {
      eligible = false;
      candidate.notes.emplace_back("无满足要求的队列族");
    }
    if (config.requireTimestampQuery && !candidate.timestampQuery) {
      eligible = false;
      candidate.notes.emplace_back("不支持 timestamp query");
    }
    if (config.requireProfile && profileKnown && !candidate.profileSupported) {
      eligible = false;
    }
    if (candidate.softwareRasterizer && !config.allowSoftwareRasterizer) {
      eligible = false;
      candidate.notes.emplace_back("软件光栅化实现被禁止");
    }

    candidate.eligible = eligible;

    // ===================== 评分 =====================
    int64_t score = 0;

    switch (candidate.deviceClass) {
    case DeviceClass::Discrete:
      score += kScoreDiscrete;
      break;
    case DeviceClass::Integrated:
      score += kScoreIntegrated;
      break;
    case DeviceClass::Unknown:
      score += kScoreUnknown;
      break;
    case DeviceClass::VirtualGpu:
      score += kScoreVirtualGpu;
      break;
    case DeviceClass::SoftwareCpu:
      score += kScoreSoftware;
      break;
    }

    if (candidate.softwareRasterizer) {
      score += kScoreSoftwarePenalty;
    }

    if (config.preference == DevicePreference::HighPerformance &&
        candidate.deviceClass == DeviceClass::Discrete) {
      score += kScorePreferenceBonus;
    } else if (config.preference == DevicePreference::LowPower &&
               candidate.deviceClass == DeviceClass::Integrated) {
      score += kScorePreferenceBonus;
    }

    if (candidate.profileSupported) {
      score += kScoreProfileSupported;
    } else {
      score -= kScoreProfileSupported;
    }

    if (candidate.deviceLocalMemory == 0) {
      score += kScoreNoDeviceLocalMemory;
    } else {
      const int64_t memoryScore =
          static_cast<int64_t>(candidate.deviceLocalMemory /
                               kScoreMemoryUnitBytes) *
          kScoreMemoryPerMiB;
      score += std::min(memoryScore, kScoreMemoryCap);
    }

    // 项目锁定 Vulkan 1.1，低于此版本的设备扣权但不直接淘汰
    if (candidate.apiVersion < VK_API_VERSION_1_1) {
      score += kScoreApiVersionBelow11;
      candidate.notes.emplace_back("API 版本低于 1.1");
    }

    candidate.score = score;
    candidates.push_back(std::move(candidate));
  }

  return candidates;
}

int32_t pickBestDevice(const std::vector<DeviceCandidate> &candidates) {
  int32_t best = -1;
  int64_t bestScore = std::numeric_limits<int64_t>::min();

  for (const DeviceCandidate &candidate : candidates) {
    if (!candidate.eligible) {
      continue;
    }
    if (candidate.score > bestScore) {
      bestScore = candidate.score;
      best = static_cast<int32_t>(candidate.index);
    }
  }

  return best;
}
} // namespace vk1_1
