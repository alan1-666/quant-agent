# approval：交易机加载策略前验签、核对哈希和账户，以及本机的降级记录。
add_library(quant_approval src/approval.cpp)
target_include_directories(quant_approval PUBLIC include)
target_link_libraries(quant_approval PUBLIC quant_core
    PRIVATE quant_options nlohmann_json::nlohmann_json OpenSSL::Crypto)

quant_test(approval_test test/approval_test.cpp LIBS quant_approval nlohmann_json::nlohmann_json OpenSSL::Crypto)
target_compile_definitions(approval_test PRIVATE QUANT_APPROVAL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
