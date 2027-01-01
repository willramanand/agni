cmake_minimum_required(VERSION 3.22.1)
project(agni_ref_native LANGUAGES C)

add_library(agni_ref_native SHARED
    ref_native.c
)

target_compile_options(agni_ref_native PRIVATE
    -std=c11
    -O2
    -Wall
    -Wextra
    -Werror
    -fvisibility=hidden
)

if(ANDROID_ABI STREQUAL "arm64-v8a")
    target_compile_options(agni_ref_native PRIVATE -ffixed-x18)
endif()

target_link_options(agni_ref_native PRIVATE
    -Wl,-z,max-page-size=16384
    -Wl,--build-id=sha1
    -Wl,-z,defs
)

target_link_libraries(agni_ref_native PRIVATE
    log
)
