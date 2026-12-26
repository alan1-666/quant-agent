# core：定点数、消息结构体、线程间的队列和等待、延迟直方图、列文件和记录文件。自己不起线程，不碰网络（架构文档 D4）。
add_library(quant_core src/fixed.cpp src/colfile.cpp src/recfile.cpp src/refdata.cpp)
target_include_directories(quant_core PUBLIC include)
target_link_libraries(quant_core PRIVATE quant_options nlohmann_json::nlohmann_json)

quant_test(core_test test/build_test.cpp test/msg_test.cpp test/fixed_test.cpp test/colfile_test.cpp
           test/refdata_test.cpp LIBS quant_core)
target_compile_definitions(core_test PRIVATE QUANT_CORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")

# 线程间的基础件：自己起线程的测试只在这里
quant_test(core_rt_test test/ring_test.cpp test/idle_test.cpp test/histogram_test.cpp test/recfile_test.cpp LIBS quant_core)
target_compile_definitions(core_rt_test PRIVATE QUANT_CORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
