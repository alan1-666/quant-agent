# wasm：加载并运行策略模块的宿主。对外不暴露 wasmtime 的头文件。
add_library(quant_wasm src/strategy_module.cpp src/input_log.cpp)
target_include_directories(quant_wasm PUBLIC include)
target_link_libraries(quant_wasm PRIVATE quant_options wasmtime OpenSSL::Crypto)

# 测试要用真实的种子策略模块：由同一个脚本编出来。
set(_seed ${CMAKE_SOURCE_DIR}/target/wasm32-unknown-unknown/release/strategy_module.wasm)
add_custom_target(seed_wasm
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/build_strategy.sh
    BYPRODUCTS ${_seed}
    USES_TERMINAL)

# 模块 trap 时 wasmtime 从信号处理函数里直接跳回来，Linux 的 tsan 会把之后的内存分配
# 报成「信号处理函数里调用了不安全的函数」。只对这个测试关掉这一项报告，数据竞争照查。
quant_test(wasm_test test/strategy_module_test.cpp test/input_log_test.cpp LIBS quant_wasm wasmtime
    ENV TSAN_OPTIONS=report_signal_unsafe=0)
target_compile_definitions(wasm_test PRIVATE QUANT_SEED_WASM="${_seed}")
add_dependencies(wasm_test seed_wasm)
