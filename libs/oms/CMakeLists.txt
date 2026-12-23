# oms：订单状态机、目标仓位转订单、执行算法、持仓；实盘的对账、重启恢复、实时风控（runtime）。
add_library(quant_oms src/oms.cpp src/runtime.cpp)
target_include_directories(quant_oms PUBLIC include)
target_link_libraries(quant_oms PUBLIC quant_core quant_risk PRIVATE quant_options)

quant_test(oms_test test/order_state_test.cpp test/oms_test.cpp test/runtime_test.cpp LIBS quant_oms quant_sim)
