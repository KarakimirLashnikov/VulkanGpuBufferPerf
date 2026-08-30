// 本文件只负责一件事：为 Vulkan-Hpp 的默认 dispatcher 提供唯一的存储定义。
//
// VULKAN_HPP_DEFAULT_DISPATCHER 展开后是
//   extern VULKAN_HPP_STORAGE_API DispatchLoaderDynamic defaultDispatchLoaderDynamic;
// 只有声明没有定义，静态库里不定义就会在最终链接时报 LNK2001。
// 全工程只能出现一次，放在这里而不是头文件里。
#include "vulkan_context.hpp"

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE
