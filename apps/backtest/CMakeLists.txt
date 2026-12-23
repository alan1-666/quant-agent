# backtest：回测程序。引擎和指标做成库，方便测试；main.cpp 只管命令行。
add_library(quant_backtest engine.cpp metrics.cpp replay.cpp)
target_include_directories(quant_backtest PUBLIC .)
target_link_libraries(quant_backtest PUBLIC quant_core quant_oms quant_sim quant_wasm
    PRIVATE quant_options nlohmann_json::nlohmann_json)

add_executable(backtest main.cpp)
target_link_libraries(backtest PRIVATE quant_options quant_backtest)

quant_test(backtest_test test/metrics_test.cpp test/engine_test.cpp test/determinism_test.cpp
    test/replay_test.cpp LIBS quant_backtest wasmtime
    ENV TSAN_OPTIONS=report_signal_unsafe=0)
target_compile_definitions(backtest_test PRIVATE
    QUANT_SEED_WASM="${CMAKE_SOURCE_DIR}/target/wasm32-unknown-unknown/release/strategy_module.wasm")
add_dependencies(backtest_test seed_wasm)
