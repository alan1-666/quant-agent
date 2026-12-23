# common：trader 和 risk_guard 共用的：日志、原子写文件、systemd 通知、本机 HTTP、配置和凭证的读取。
add_library(quant_app process.cpp local_http.cpp venue_config.cpp)
target_include_directories(quant_app PUBLIC .)
target_link_libraries(quant_app
    PUBLIC quant_core quant_gateway quant_binance quant_hyperliquid quant_uniswap_v3
        nlohmann_json::nlohmann_json Boost::asio
    PRIVATE quant_options Boost::beast)

quant_test(app_common_test test/venue_config_test.cpp LIBS quant_app)
