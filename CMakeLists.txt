# Root CMakeLists for ESP32-C6 Smart Lock
# ESP-IDF only scans one level under each EXTRA_COMPONENT_DIRS entry,
# so layered subdirectories are listed explicitly in dependency order.
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS
    ./components/hal
    ./components/services
    ./components/drivers
    ./components/app
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(ESP32-SI523-SI14TP)

# Package web frontend assets into the SPIFFS partition
spiffs_create_partition_image(spiffs data FLASH_IN_PROJECT)
