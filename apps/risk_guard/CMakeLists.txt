# risk_guard：独立的风控守护进程（架构文档 §6 第 3 层）。讲解在 docs/notes/risk-guard.md。
# 故意不链接 quant_trader 和 quant_oms：它防的就是那两个里面的错。
add_library(quant_guard config.cpp guard.cpp binance.cpp hyperliquid.cpp uniswap.cpp)
target_include_directories(quant_guard PUBLIC .)
target_link_libraries(quant_guard PUBLIC quant_app quant_net PRIVATE quant_options quant_evm)

add_executable(risk_guard main.cpp)
target_link_libraries(risk_guard PRIVATE quant_options quant_guard)

quant_test(risk_guard_test test/guard_test.cpp test/process_test.cpp
    test/venues_test.cpp
    LIBS quant_guard quant_evm quant_sim bigint simdjson::simdjson nlohmann_json::nlohmann_json
         Boost::beast)
# 假交易所和假链借各家自己的
target_include_directories(risk_guard_test PRIVATE ${CMAKE_SOURCE_DIR}/libs/net/src
    ${CMAKE_SOURCE_DIR}/libs/net/test ${CMAKE_SOURCE_DIR}/libs/venues/binance/src
    ${CMAKE_SOURCE_DIR}/libs/venues/hyperliquid/src ${CMAKE_SOURCE_DIR}/libs/venues/uniswap_v3/src)
target_compile_definitions(risk_guard_test PRIVATE
    UNISWAP_FIXTURES="${CMAKE_SOURCE_DIR}/libs/venues/uniswap_v3/test"
    QUANT_REPO="${CMAKE_SOURCE_DIR}"
    RISK_GUARD_BIN="$<TARGET_FILE:risk_guard>")
add_dependencies(risk_guard_test risk_guard)
