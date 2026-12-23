# binance：币安 U 本位永续的行情、下单、用户数据流（架构文档 §3、§5.2）。
# parser 只做解析和签名，不碰网络；client 发请求，risk-guard 直接用它；gateway 在上面加状态。
add_library(quant_binance src/parser.cpp src/client.cpp src/gateway.cpp)
target_include_directories(quant_binance PUBLIC include)
target_link_libraries(quant_binance PUBLIC quant_gateway quant_core quant_net
    PRIVATE quant_options quant_md simdjson::simdjson nlohmann_json::nlohmann_json OpenSSL::Crypto)

quant_test(binance_test test/parser_test.cpp test/client_test.cpp test/gateway_test.cpp
    LIBS quant_binance quant_oms nlohmann_json::nlohmann_json Boost::beast)
# 假服务和它用的流封装在 libs/net 里，是测试专用的。
target_include_directories(binance_test PRIVATE ${CMAKE_SOURCE_DIR}/libs/net/test
    ${CMAKE_SOURCE_DIR}/libs/net/src)
