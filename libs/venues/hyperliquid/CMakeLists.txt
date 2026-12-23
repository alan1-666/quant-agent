# Hyperliquid 永续（架构文档 §16.3）。讲解见 docs/notes/hyperliquid-gateway.md。
add_library(quant_hyperliquid src/parse.cpp src/sign.cpp src/client.cpp src/account.cpp
    src/market.cpp src/gateway.cpp)
target_include_directories(quant_hyperliquid PUBLIC include)
target_link_libraries(quant_hyperliquid PUBLIC quant_gateway quant_core quant_net quant_evm
    PRIVATE quant_options quant_md simdjson::simdjson nlohmann_json::nlohmann_json)

quant_test(hyperliquid_test test/sign_test.cpp test/gateway_test.cpp test/parse_test.cpp
    test/client_test.cpp
    LIBS quant_hyperliquid quant_md quant_net Boost::beast nlohmann_json::nlohmann_json)
# 签名是内部的；假交易所借用 net 的测试工具
target_include_directories(hyperliquid_test PRIVATE src ${PROJECT_SOURCE_DIR}/libs/net/src
    ${PROJECT_SOURCE_DIR}/libs/net/test)
target_compile_definitions(hyperliquid_test PRIVATE
    QUANT_HL_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/test/sdk_vectors.txt")
