# wasm：加载并运行策略模块的宿主。对外不暴露 wasmtime 的头文件。
add_library(quant_wasm src/strategy_module.cpp)
target_include_directories(quant_wasm PUBLIC include)
target_link_libraries(quant_wasm PRIVATE quant_options wasmtime)

# 测试要用真实的种子策略模块：由同一个脚本编出来。
set(_seed ${CMAKE_SOURCE_DIR}/target/wasm32-unknown-unknown/release/strategy_module.wasm)
add_custom_target(seed_wasm
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/build_strategy.sh
    BYPRODUCTS ${_seed}
    USES_TERMINAL)

quant_test(wasm_test test/strategy_module_test.cpp LIBS quant_wasm wasmtime)
target_compile_definitions(wasm_test PRIVATE QUANT_SEED_WASM="${_seed}")
add_dependencies(wasm_test seed_wasm)
