# net：HTTP 和 WebSocket 客户端、限频。各交易场所的网关都建在它上面。
# 头文件里只出现 Asio，不出现 Beast：Beast 的模板很重，不让每个用到的地方都编一遍。
add_library(quant_net src/stream.cpp src/http_client.cpp src/ws_client.cpp src/rate_limiter.cpp)
target_include_directories(quant_net PUBLIC include)
target_link_libraries(quant_net PUBLIC Boost::asio OpenSSL::SSL OpenSSL::Crypto
    PRIVATE quant_options Boost::beast)

quant_test(net_test test/http_client_test.cpp test/ws_client_test.cpp test/rate_limiter_test.cpp
    LIBS quant_net Boost::beast)
# 退避时长的计算和流的封装是内部的，测试直接用。
target_include_directories(net_test PRIVATE src)
