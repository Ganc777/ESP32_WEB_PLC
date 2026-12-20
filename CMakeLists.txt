cmake_minimum_required(VERSION 3.16)

# Shared components of D:\esp32-diy\components.
# The ESP32_DIY_COMPONENTS variable is set by tools\idf.ps1.
if(DEFINED ENV{ESP32_DIY_COMPONENTS})
    list(APPEND EXTRA_COMPONENT_DIRS "$ENV{ESP32_DIY_COMPONENTS}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ESP32_WEB_PLC)
