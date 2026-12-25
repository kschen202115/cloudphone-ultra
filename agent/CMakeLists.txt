cmake_minimum_required(VERSION 3.16)
project(cloudphone_agent CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(X264 QUIET IMPORTED_TARGET x264)
    pkg_check_modules(OPUS QUIET IMPORTED_TARGET opus)
endif()
if(NOT X264_FOUND)
    find_path(X264_INCLUDE_DIRS NAMES x264.h REQUIRED)
    find_library(X264_LIBRARIES NAMES x264 REQUIRED)
endif()

find_package(LibDataChannel REQUIRED)
find_package(Threads REQUIRED)

add_executable(cloudphone_agent cloudphone_agent.cpp)
# Shared protocol headers live in sibling directories (audio_patch, hwc_patch, gles_offload).
target_include_directories(cloudphone_agent PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../audio_patch
    ${CMAKE_CURRENT_SOURCE_DIR}/../hwc_patch
    ${CMAKE_CURRENT_SOURCE_DIR}/../gles_offload
)
if(TARGET PkgConfig::X264)
    target_link_libraries(cloudphone_agent PRIVATE
        PkgConfig::X264
        LibDataChannel::LibDataChannel
        Threads::Threads
    )
else()
    target_include_directories(cloudphone_agent PRIVATE ${X264_INCLUDE_DIRS})
    target_link_libraries(cloudphone_agent PRIVATE
        ${X264_LIBRARIES}
        LibDataChannel::LibDataChannel
        Threads::Threads
    )
endif()
if(TARGET PkgConfig::OPUS)
    target_compile_definitions(cloudphone_agent PRIVATE HAVE_OPUS=1)
    target_link_libraries(cloudphone_agent PRIVATE PkgConfig::OPUS)
endif()
target_compile_options(cloudphone_agent PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
