# trader：交易进程。全部做成库，方便测试；main.cpp 只管命令行和信号。
# 接一家新场所：apps/common/venue_config 里加配置解析，gateway_factory.cpp 里加一个分支。
add_library(quant_trader common.cpp config.cpp state.cpp core_engine.cpp strategies.cpp
    paper_gateway.cpp fake_gateway.cpp gateway_factory.cpp recorder.cpp results.cpp admin.cpp trader.cpp)
target_include_directories(quant_trader PUBLIC .)
target_link_libraries(quant_trader
    PUBLIC quant_core quant_risk quant_oms quant_sim quant_wasm quant_strategy_host quant_approval
        quant_app quant_gateway nlohmann_json::nlohmann_json Boost::asio
    PRIVATE quant_options)

add_executable(trader main.cpp)
target_link_libraries(trader PRIVATE quant_options quant_trader)

quant_test(trader_test test/e2e_test.cpp test/parts_test.cpp
    LIBS quant_trader quant_backtest wasmtime Boost::beast OpenSSL::Crypto
    ENV TSAN_OPTIONS=report_signal_unsafe=0)
target_compile_definitions(trader_test PRIVATE
    QUANT_SEED_WASM="${CMAKE_SOURCE_DIR}/target/wasm32-unknown-unknown/release/strategy_module.wasm"
    QUANT_REPO="${CMAKE_SOURCE_DIR}")
add_dependencies(trader_test seed_wasm)
