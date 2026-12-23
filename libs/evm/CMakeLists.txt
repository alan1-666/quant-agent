# evm：以太坊的编码和签名（架构文档 §16.5），Hyperliquid 和 Uniswap 两个网关共用。
# 椭圆曲线用 libsecp256k1；OpenSSL 只用来取随机数和清零内存。
add_library(quant_evm src/types.cpp src/keccak.cpp src/sign.cpp src/rlp.cpp src/tx.cpp src/abi.cpp
    src/eip712.cpp)
target_include_directories(quant_evm PUBLIC include)
target_link_libraries(quant_evm PRIVATE quant_options secp256k1 OpenSSL::Crypto)

quant_test(evm_test test/evm_test.cpp test/diff_test.cpp LIBS quant_evm)
target_compile_definitions(evm_test PRIVATE
    QUANT_EVM_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/test/eth_account.txt")
