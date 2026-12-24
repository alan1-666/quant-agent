# venues：各个交易场所的接入。这里只有公共接口，每家一个子目录。
add_library(quant_gateway INTERFACE)
target_include_directories(quant_gateway INTERFACE include)
target_link_libraries(quant_gateway INTERFACE quant_core)
add_subdirectory(binance)
add_subdirectory(hyperliquid)
add_subdirectory(uniswap_v3)
