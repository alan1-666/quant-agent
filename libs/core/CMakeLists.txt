# core：定点数、列文件，以及后面的消息结构体和队列。不依赖线程和网络（架构文档 D4）。
add_library(quant_core src/fixed.cpp src/colfile.cpp src/refdata.cpp)
target_include_directories(quant_core PUBLIC include)
target_link_libraries(quant_core PRIVATE quant_options nlohmann_json::nlohmann_json)

quant_test(core_test test/build_test.cpp test/msg_test.cpp test/fixed_test.cpp test/colfile_test.cpp LIBS quant_core)
target_compile_definitions(core_test PRIVATE QUANT_CORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
