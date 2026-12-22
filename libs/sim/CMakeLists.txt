# sim：成交模型和账本。回测和模拟盘共用，全部整数运算。
add_library(quant_sim src/sim.cpp src/univ3.cpp)
target_include_directories(quant_sim PUBLIC include)
target_link_libraries(quant_sim PUBLIC quant_core PRIVATE quant_options bigint)

quant_test(sim_test test/sim_test.cpp LIBS quant_sim)
quant_test(univ3_test test/univ3_test.cpp LIBS quant_sim bigint)
target_compile_definitions(univ3_test PRIVATE
    QUANT_SWAPS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/test/univ3_swaps.txt")
