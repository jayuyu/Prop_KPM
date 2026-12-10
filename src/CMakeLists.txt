cmake_minimum_required(VERSION 3.18)
project(gaiji_module CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(gaiji SHARED
        module.cpp
        profile.cpp
        prop_overlay.cpp
        java_patch.cpp
        shell_spoof.cpp
        hook_fallback.cpp)

target_compile_options(gaiji PRIVATE
        -Os
        -fvisibility=hidden
        -fno-exceptions
        -Wall
        -Wextra
        -Wno-unused-parameter)

target_link_libraries(gaiji PRIVATE log)

# 16KB page size（Android 15 要求）+ 去符号表 + 只导出 zygisk 入口
target_link_options(gaiji PRIVATE
        -Wl,--strip-all
        -Wl,-z,max-page-size=16384
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/gaiji.map)

# 产物名必须是 <abi>.so，Magisk 模块里放到 zygisk/arm64-v8a.so
set_target_properties(gaiji PROPERTIES
        PREFIX ""
        OUTPUT_NAME "arm64-v8a")

# 需要 Dobby 兜底时：-DGAJI_USE_DOBBY=ON -DGAJI_DOBBY_DIR=<dobby 根目录>
option(GAJI_USE_DOBBY "enable Dobby inline-hook fallback" OFF)
if (GAJI_USE_DOBBY)
    target_compile_definitions(gaiji PRIVATE GAJI_USE_DOBBY=1)
    if (DEFINED GAJI_DOBBY_DIR)
        target_include_directories(gaiji PRIVATE "${GAJI_DOBBY_DIR}/include")
    endif ()
endif ()
