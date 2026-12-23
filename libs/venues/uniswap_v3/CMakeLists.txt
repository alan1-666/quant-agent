# uniswap_v3：Arbitrum 上 Uniswap v3 现货的网关（架构文档 §16.4）。讲解在 docs/notes/uniswap-gateway.md。
add_library(quant_uniswap_v3 src/eth.cpp src/feed.cpp src/rpc.cpp src/journal.cpp src/client.cpp
    src/gateway.cpp)
target_include_directories(quant_uniswap_v3 PUBLIC include)
target_link_libraries(quant_uniswap_v3 PUBLIC quant_gateway quant_net
    PRIVATE quant_options quant_md quant_evm quant_risk quant_sim bigint simdjson::simdjson
        nlohmann_json::nlohmann_json)

quant_test(uniswap_v3_test
    test/client_test.cpp test/core_test.cpp test/eth_test.cpp test/feed_test.cpp test/gateway_test.cpp
    test/journal_test.cpp
    LIBS quant_uniswap_v3 quant_evm quant_sim quant_oms bigint simdjson::simdjson nlohmann_json::nlohmann_json
         Boost::beast)
# 编码、流水文件是内部的，测试直接用；假服务器借 net 的。
target_include_directories(uniswap_v3_test PRIVATE src ${CMAKE_SOURCE_DIR}/libs/net/src
    ${CMAKE_SOURCE_DIR}/libs/net/test)
target_compile_definitions(uniswap_v3_test PRIVATE
    UNISWAP_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test")
