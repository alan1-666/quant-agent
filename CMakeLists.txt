cmake_minimum_required(VERSION 3.25)
project(web3_quant LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 所有目标共用的编译选项。
# -ffp-contract=off：不许把乘加合并成 FMA。arm64 的 clang 默认会合并、x86-64 不会，
# 不关掉的话同一段代码在 Mac 和 Linux 上的浮点结果可能差最后一位（架构文档 §2.2）。
# -Wno-missing-field-initializers：按名字初始化（{.a = 1}）时故意省掉的字段，标准规定是默认值或 0。
# LLVM 的 clang 从 18 起把它也算「漏写」，苹果的不算，不关掉的话 Mac 上编得过、Linux 上编不过。
# 按位置写漏了字段的，在 Mac 上照样报错。
add_library(quant_options INTERFACE)
target_compile_options(quant_options INTERFACE -Wall -Wextra -Werror -ffp-contract=off
    $<$<CXX_COMPILER_ID:Clang>:-Wno-missing-field-initializers>)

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
# 可选：环境变量 QUANT_DEPS 指向一个放着 <依赖>-src 的目录，几个工作区和构建共用一份源码，不各下一遍。
# 用它的时候不核对校验值，所以只在本机开发用，CI 不设。
if(DEFINED ENV{QUANT_DEPS})
    foreach(_dep googletest json multiprecision wasmtime simdjson boost secp256k1 benchmark)
        if(EXISTS $ENV{QUANT_DEPS}/${_dep}-src)
            string(TOUPPER ${_dep} _up)
            set(FETCHCONTENT_SOURCE_DIR_${_up} $ENV{QUANT_DEPS}/${_dep}-src)
        endif()
    endforeach()
endif()
FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG 52eb8108c5bdec04579160ae17225d66034bd723) # v1.17.0。标签能被改指别处，提交号不能
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

# JSON：只用在冷路径上（数据集的 meta.json、配置）。行情解析这类热路径用 simdjson。
FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa)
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

# 行情帧的 JSON 解析（热路径）。用官方发布的单文件版，源码包里带着几百 MB 的测试数据。
# SOURCE_SUBDIR 指向不存在的目录：只下载，自己编那一个 cpp。
FetchContent_Declare(simdjson
    URL https://github.com/simdjson/simdjson/releases/download/v5.5.0/singleheader.zip
    URL_HASH SHA256=ca68ce97b170826711de2731f4f840d83b9c01ab13032d7cc4bc43a547592741
    SOURCE_SUBDIR none)
FetchContent_MakeAvailable(simdjson)
file(GLOB_RECURSE _simdjson_cpp ${simdjson_SOURCE_DIR}/simdjson.cpp)
get_filename_component(_simdjson_dir ${_simdjson_cpp} DIRECTORY)
add_library(simdjson STATIC EXCLUDE_FROM_ALL ${_simdjson_cpp})
target_include_directories(simdjson SYSTEM PUBLIC ${_simdjson_dir})
add_library(simdjson::simdjson ALIAS simdjson)

# 网络：Asio 和 Beast。lockfree 只给基准当对照。版本和上面的大整数库一致。
set(BOOST_INCLUDE_LIBRARIES asio beast lockfree)
set(BOOST_ENABLE_CMAKE ON)
FetchContent_Declare(Boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-cmake.tar.xz
    URL_HASH SHA256=9bed76128d4e46755dbe818487788c6fceb6f72b378f4daa49b7e1e600d9088d
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(Boost)

# TLS、HMAC、Ed25519。Mac 用 Homebrew 装的，Linux 用系统包（libssl-dev）。
if(APPLE AND NOT OPENSSL_ROOT_DIR)
    set(OPENSSL_ROOT_DIR /opt/homebrew/opt/openssl@3)
endif()
find_package(OpenSSL 3 REQUIRED)

# 以太坊和 Hyperliquid 的签名用的椭圆曲线。不自己实现。
set(SECP256K1_BUILD_BENCHMARK OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_EXHAUSTIVE_TESTS OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_CTIME_TESTS OFF CACHE BOOL "" FORCE)
set(SECP256K1_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SECP256K1_DISABLE_SHARED ON CACHE BOOL "" FORCE)
set(SECP256K1_ENABLE_MODULE_RECOVERY ON CACHE BOOL "" FORCE)
set(SECP256K1_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(secp256k1
    URL https://github.com/bitcoin-core/secp256k1/archive/refs/tags/v0.8.0.tar.gz
    URL_HASH SHA256=eb52b0e9239dff7dc26be5f9623567141b8720ec47da29eb3c1e0a660d17c8bb
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(secp256k1)

enable_testing()

# 加一个测试：quant_test(名字 源文件... LIBS 依赖的库... [ENV 环境变量])
function(quant_test name)
    cmake_parse_arguments(ARG "" "ENV" "LIBS" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_link_libraries(${name} PRIVATE quant_options GTest::gtest_main ${ARG_LIBS})
    # 编译时要启动一次测试程序来列清单，默认 5 秒没列完就算失败。机器很忙时偶发过两次构建失败，
    # 推测是这个原因（没能重现），所以放宽到 60 秒
    gtest_discover_tests(${name} DISCOVERY_TIMEOUT 60 PROPERTIES ENVIRONMENT "${ARG_ENV}"
        FAIL_REGULAR_EXPRESSION "Running 0 tests") # 名字里有中文时一条都匹配不上，却会显示通过
endfunction()

add_subdirectory(libs/core)
add_subdirectory(libs/wasm)
add_subdirectory(libs/sim)
add_subdirectory(libs/risk)
add_subdirectory(libs/oms)
add_subdirectory(apps/backtest)
add_subdirectory(libs/net)
add_subdirectory(libs/evm)
add_subdirectory(libs/md)
add_subdirectory(libs/approval)
add_subdirectory(libs/venues)
add_subdirectory(apps/common)
add_subdirectory(apps/trader)
add_subdirectory(apps/risk_guard)
add_subdirectory(apps/mdbench)
add_subdirectory(fuzz)

# 微基准只在 release 里编。
option(QUANT_BENCH "编微基准" OFF)
if(QUANT_BENCH)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(benchmark
        URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.tar.gz
        URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af
        EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(benchmark)
    add_subdirectory(bench)
endif()
