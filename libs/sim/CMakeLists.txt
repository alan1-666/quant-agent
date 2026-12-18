# sim：成交模型和账本。回测和模拟盘共用，全部整数运算。
add_library(quant_sim src/sim.cpp)
target_include_directories(quant_sim PUBLIC include)
target_link_libraries(quant_sim PUBLIC quant_core PRIVATE quant_options)

quant_test(sim_test test/sim_test.cpp LIBS quant_sim)
