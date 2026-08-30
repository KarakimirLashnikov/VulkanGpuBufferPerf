#include <iostream>

#include "engine/core/log.hpp"
#include "engine/vulkan/vulkan_context.hpp"

int main(int argc, char* argv[]) {
    initializeLogging();

    LOG_TRACE("Hello world {}", 1);
    LOG_DEBUG("Hello world {}", 2.0);
    LOG_INFO("Hello world {}", "!!!");
    LOG_WARN("Hello world");
    LOG_ERROR("Hello world {}", 'a');
    LOG_CRITICAL("Hello world {} {} {}", 1, 2.0, "3");

    shutdownLogging();
    return 0;
}