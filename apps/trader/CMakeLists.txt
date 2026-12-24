# trader：交易进程。全部做成库，方便测试；main.cpp 只管命令行和信号。
# 接一家新场所：apps/common/venue_config 里加配置解析，gateway_factory.cpp 里加一个分支。
add_library(quant_trader common.cpp config.cpp state.cpp core_engine.cpp strategies.cpp
    paper_gateway.cpp fake_gateway.cpp gateway_factory.cpp recorder.cpp results.cpp admin.cpp check.cpp
    trial_compile.cpp trader.cpp)
target_include_directories(quant_trader PUBLIC .)
target_link_libraries(quant_trader
    PUBLIC quant_core quant_risk quant_oms quant_sim quant_wasm quant_strategy_host quant_approval
        quant_app quant_gateway nlohmann_json::nlohmann_json Boost::asio
    PRIVATE quant_options)

# 试编模块的子进程要限内存，而检查工具要预留几 TB 地址，那两种构建里不限
target_compile_definitions(quant_trader PRIVATE $<$<BOOL:${QUANT_SANITIZE}>:QUANT_SANITIZED>)

add_executable(trader main.cpp)
target_link_libraries(trader PRIVATE quant_options quant_trader)

quant_test(trader_test test/e2e_test.cpp test/parts_test.cpp
    LIBS quant_trader quant_backtest wasmtime Boost::beast OpenSSL::Crypto
    ENV TSAN_OPTIONS=report_signal_unsafe=0)
target_compile_definitions(trader_test PRIVATE
    QUANT_SEED_WASM="${CMAKE_SOURCE_DIR}/target/wasm32-unknown-unknown/release/strategy_module.wasm"
    QUANT_REPO="${CMAKE_SOURCE_DIR}")
add_dependencies(trader_test seed_wasm)

# 真网关接各家测试用的假交易所。假交易所是各家网关自己的，这里按仓库里的路径引用。
quant_test(trader_live_test test/live_binance_test.cpp test/live_hyperliquid_test.cpp
    test/live_uniswap_test.cpp
    LIBS quant_trader quant_sim bigint wasmtime Boost::beast OpenSSL::Crypto
    ENV TSAN_OPTIONS=report_signal_unsafe=0)
target_include_directories(trader_live_test PRIVATE ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/libs/net/test ${CMAKE_SOURCE_DIR}/libs/net/src
    ${CMAKE_SOURCE_DIR}/libs/venues/hyperliquid/src)
target_compile_definitions(trader_live_test PRIVATE
    UNISWAP_FIXTURES="${CMAKE_SOURCE_DIR}/libs/venues/uniswap_v3/test"
    QUANT_SEED_WASM="${CMAKE_SOURCE_DIR}/target/wasm32-unknown-unknown/release/strategy_module.wasm")
add_dependencies(trader_live_test seed_wasm)

set(_tests trader_test trader_live_test)
# 换掉了全局 operator new 来数分配次数，所以单独一个程序。只在不带检查工具时编：asan 和 tsan 的
# 运行库自己也换 operator new（Linux 上的 tsan 是强符号，两份会链接失败），而且这时数出来的次数
# 说明不了 release 里有没有分配。
if(NOT QUANT_SANITIZE)
    quant_test(trader_alloc_test test/alloc_test.cpp
        LIBS quant_trader wasmtime Boost::beast OpenSSL::Crypto)
    list(APPEND _tests trader_alloc_test)
endif()

# 测试程序自己不是 trader，试编模块时要拉起真的那一个
foreach(_test IN LISTS _tests)
    target_compile_definitions(${_test} PRIVATE QUANT_TRADER="$<TARGET_FILE:trader>")
    add_dependencies(${_test} trader)
endforeach()
