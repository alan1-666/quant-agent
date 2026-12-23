# risk：事前风控的纯函数（实盘和回测都在下单前调用）、实时规则、熔断状态、链上钱包规则。
add_library(quant_risk src/risk.cpp src/circuit.cpp src/realtime.cpp src/wallet.cpp)
target_include_directories(quant_risk PUBLIC include)
target_link_libraries(quant_risk PUBLIC quant_core PRIVATE quant_options)

quant_test(risk_test test/risk_test.cpp test/circuit_test.cpp test/realtime_test.cpp test/wallet_test.cpp LIBS quant_risk)
