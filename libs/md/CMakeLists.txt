# md：行情整理。补数去重、陈旧检测、L2 盘口。纯逻辑，不起线程、不取时间（架构文档 D4）。
add_library(quant_md src/bar_sequence.cpp src/staleness.cpp src/book.cpp)
target_include_directories(quant_md PUBLIC include)
target_link_libraries(quant_md PUBLIC quant_core PRIVATE quant_options)

quant_test(md_test test/bar_sequence_test.cpp test/staleness_test.cpp test/book_test.cpp LIBS quant_md)
