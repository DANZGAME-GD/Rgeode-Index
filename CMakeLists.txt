cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
if ("${CMAKE_SYSTEM_NAME}" STREQUAL "iOS" OR IOS)
    set(CMAKE_OSX_ARCHITECTURES "arm64")
else()
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64")
endif()

project(UnverifiedMods LANGUAGES CXX)

# Minimize binary size
if (NOT MSVC)
    add_compile_options(-Os -ffunction-sections -fdata-sections -fvisibility=hidden)
    add_link_options(-Os -Wl,--gc-sections -s)
endif()

include_directories(src)
add_library(${PROJECT_NAME} SHARED
    src/updater.cpp
    src/main.cpp
    src/music.cpp
    # Add any extra C++ source files here
)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Unable to find Geode SDK! Please define GEODE_SDK environment variable to point to Geode")
else()
    message(STATUS "Found Geode: $ENV{GEODE_SDK}")
endif()

add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

setup_geode_mod(${PROJECT_NAME})
