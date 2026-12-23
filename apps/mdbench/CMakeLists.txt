# mdbench：行情解析的回放压测（架构文档 §10.1）和几个练习项的工具（§10.2）。都不进交易决策。
# 讲解见 docs/notes/mdbench.md，数字见 docs/perf/ 下的 x3、x4、x6。
add_library(quant_mdbench replay.cpp json_parsers.cpp depth_books.cpp depth_recorder.cpp
    order_rtt.cpp)
target_include_directories(quant_mdbench PUBLIC .)
target_link_libraries(quant_mdbench
    PUBLIC quant_core quant_md quant_net quant_binance quant_hyperliquid quant_uniswap_v3
    PRIVATE quant_options simdjson::simdjson nlohmann_json::nlohmann_json OpenSSL::Crypto)

add_executable(mdbench mdbench.cpp)
target_link_libraries(mdbench PRIVATE quant_options quant_mdbench nlohmann_json::nlohmann_json)
add_executable(depth_record depth_record.cpp)
target_link_libraries(depth_record PRIVATE quant_options quant_mdbench)
add_executable(order_rtt order_rtt_main.cpp)
target_link_libraries(order_rtt PRIVATE quant_options quant_mdbench quant_app)

quant_test(mdbench_test test/replay_test.cpp test/depth_test.cpp test/order_rtt_test.cpp
    LIBS quant_mdbench Boost::beast nlohmann_json::nlohmann_json)
# 假服务和假交易所是 net、binance 的测试用的，这里借来。
target_include_directories(mdbench_test PRIVATE ${PROJECT_SOURCE_DIR}/libs/net/src
    ${PROJECT_SOURCE_DIR}/libs/net/test ${PROJECT_SOURCE_DIR}/libs/venues/binance/test)
target_compile_definitions(mdbench_test PRIVATE
    QUANT_MDBENCH_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
# 命令行走一遍：和 replay_test.cpp 里写死的摘要一样。
add_test(NAME mdbench_cli COMMAND mdbench market --venue binance_um --rounds 1 --json
    --refdata ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/refdata.json
    ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/binance_um.rec)
set_tests_properties(mdbench_cli PROPERTIES PASS_REGULAR_EXPRESSION
    "b2a5edc7e4dd3d2013d437884b747c0860fe5522b2da8682168baf8846eb1190")
