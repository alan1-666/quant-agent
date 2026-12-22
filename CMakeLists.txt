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

# 大整数：只用来算 Uniswap 的兑换公式（要 400 多位）。用 Boost 的单独发布版，只有头文件。
# SOURCE_SUBDIR 指向一个没有 CMakeLists 的目录：只下载，不编它自己的工程。
FetchContent_Declare(multiprecision
    URL https://github.com/boostorg/multiprecision/archive/refs/tags/Boost_1_92_0.tar.gz
    URL_HASH SHA256=d53a907779b1ba88c80c15953c24106bf92b1b4731678441a8655e527c9d3df1
    SOURCE_SUBDIR include)
FetchContent_MakeAvailable(multiprecision)
add_library(bigint INTERFACE)
target_include_directories(bigint SYSTEM INTERFACE ${multiprecision_SOURCE_DIR}/include)

# wasmtime：运行策略模块的沙箱。用官方发布的预编译 C 接口库，版本和校验值都写死。
set(_wt_ver v51.0.2)
if(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
    set(_wt_arch aarch64-macos)
    set(_wt_sha 74f4af5c75168c6ddd10003459519e2bbb5dcb783fc51c25faa400d0a83e899c)
elseif(UNIX AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    set(_wt_arch x86_64-linux)
    set(_wt_sha f3ba9833ebf8de262d21e1fa0c3ad584911d4525719d17c4ad912edf3efdfd72)
elseif(UNIX AND CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set(_wt_arch aarch64-linux)
    set(_wt_sha 8862c10642ebab729ee64531c776f2002839d8851e6ff7079654ec4396562028)
else()
    message(FATAL_ERROR "没有为 ${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR} 配置 wasmtime")
endif()
FetchContent_Declare(wasmtime
    URL https://github.com/bytecodealliance/wasmtime/releases/download/${_wt_ver}/wasmtime-${_wt_ver}-${_wt_arch}-c-api.tar.xz
    URL_HASH SHA256=${_wt_sha})
FetchContent_MakeAvailable(wasmtime)
add_library(wasmtime STATIC IMPORTED)
set_target_properties(wasmtime PROPERTIES IMPORTED_LOCATION ${wasmtime_SOURCE_DIR}/lib/libwasmtime.a)
# SYSTEM：第三方头文件里的警告不算我们的错。
target_include_directories(wasmtime SYSTEM INTERFACE ${wasmtime_SOURCE_DIR}/include)
if(NOT APPLE)
    target_link_libraries(wasmtime INTERFACE pthread dl m)
endif()

enable_testing()

# 加一个测试：quant_test(名字 源文件... LIBS 依赖的库... [ENV 环境变量])
function(quant_test name)
    cmake_parse_arguments(ARG "" "ENV" "LIBS" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE quant_options GTest::gtest_main ${ARG_LIBS})
    # 编译时要启动一次测试程序来列清单，默认 5 秒没列完就算失败。机器很忙时偶发过两次构建失败，
    # 推测是这个原因（没能重现），所以放宽到 60 秒
    gtest_discover_tests(${name} DISCOVERY_TIMEOUT 60 PROPERTIES ENVIRONMENT "${ARG_ENV}")
endfunction()

add_subdirectory(libs/core)
add_subdirectory(libs/wasm)
add_subdirectory(libs/sim)
add_subdirectory(libs/risk)
add_subdirectory(libs/oms)
add_subdirectory(apps/backtest)
