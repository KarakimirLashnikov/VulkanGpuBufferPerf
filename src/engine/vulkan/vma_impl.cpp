// VMA 是 header-only 库：所有使用方都只 include 声明部分，
// 实现必须且只能在唯一一个翻译单元里通过 VMA_IMPLEMENTATION 展开。
//
// 缺了这个 TU，任何真正实例化 VulkanContext 的可执行文件都会报
// LNK2019: 无法解析的外部符号 vmaCreateAllocator / vmaDestroyAllocator。
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
