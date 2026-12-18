cmake_minimum_required(VERSION 3.25)
project(web3_quant LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 所有目标共用的编译选项。
# -ffp-contract=off：不许把乘加合并成 FMA。arm64 的 clang 默认会合并、x86-64 不会，
# 不关掉的话同一段代码在 Mac 和 Linux 上的浮点结果可能差最后一位（架构文档 §2.2）。
add_library(quant_options INTERFACE)
target_compile_options(quant_options INTERFACE -Wall -Wextra -Werror -ffp-contract=off)

# 检测内存和并发错误的构建：QUANT_SANITIZE=asan（地址 + 未定义行为）或 tsan（数据竞争）。
set(QUANT_SANITIZE "" CACHE STRING "asan | tsan | 空")
if(QUANT_SANITIZE STREQUAL "asan")
    set(_san -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
elseif(QUANT_SANITIZE STREQUAL "tsan")
    set(_san -fsanitize=thread -fno-omit-frame-pointer)
elseif(NOT QUANT_SANITIZE STREQUAL "")
    message(FATAL_ERROR "QUANT_SANITIZE 只能是 asan 或 tsan")
endif()
if(_san)
    target_compile_options(quant_options INTERFACE ${_san})
    target_link_options(quant_options INTERFACE ${_san})
endif()

include(FetchContent)
FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.17.0
    GIT_SHALLOW ON)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

# JSON：只用在冷路径上（数据集的 meta.json、配置）。行情解析这类热路径以后用 simdjson。
FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz)
FetchContent_MakeAvailable(json)
enable_testing()

# 加一个测试：quant_test(名字 源文件... LIBS 依赖的库...)
function(quant_test name)
    cmake_parse_arguments(ARG "" "" "LIBS" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE quant_options GTest::gtest_main ${ARG_LIBS})
    gtest_discover_tests(${name})
endfunction()

add_subdirectory(libs/core)
