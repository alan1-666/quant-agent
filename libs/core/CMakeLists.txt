# core：时钟接口、定点数、消息结构体、队列、文件格式。只有头文件，不依赖线程和网络（架构文档 D4）。
add_library(quant_core INTERFACE)
target_include_directories(quant_core INTERFACE include)
target_compile_features(quant_core INTERFACE cxx_std_20)

quant_test(core_test test/build_test.cpp LIBS quant_core)
