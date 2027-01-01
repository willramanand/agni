cmake_minimum_required(VERSION 3.22)
project(agni_jni_bridge LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_library(agni_jni_bridge STATIC
    agni_jni_bridge.c
)
target_include_directories(agni_jni_bridge PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(NOT MSVC)
    target_compile_options(agni_jni_bridge PRIVATE -Wall -Wextra -Werror -fvisibility=hidden -fPIC)
endif()
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(agni_jni_bridge PUBLIC Threads::Threads)
endif()
if(DEFINED JNI_INCLUDE_DIRS)
    target_include_directories(agni_jni_bridge PUBLIC ${JNI_INCLUDE_DIRS})
endif()
