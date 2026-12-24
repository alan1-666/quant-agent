# 解析器的 fuzz：每个 <名字>_fuzz.cpp 编成一个程序，语料在 corpus/<名字>/。
# 平时用自带的随机改动驱动跑 2 秒，当作普通测试（配合 asan 构建）；
# 长时间的 fuzz：Linux 上用 clang 配置 -DQUANT_LIBFUZZER=ON。
option(QUANT_LIBFUZZER "用 libFuzzer 驱动（要 LLVM 的 clang）" OFF)
file(GLOB _files CONFIGURE_DEPENDS *_fuzz.cpp)
foreach(_file ${_files})
    get_filename_component(_name ${_file} NAME_WE)
    string(REGEX REPLACE "_fuzz$" "" _corpus ${_name})
    add_executable(${_name} ${_file})
    target_link_libraries(${_name} PRIVATE quant_options quant_core quant_md quant_net quant_evm
        quant_binance quant_hyperliquid quant_uniswap_v3)
    if(QUANT_LIBFUZZER)
        target_compile_options(${_name} PRIVATE -fsanitize=fuzzer)
        target_link_options(${_name} PRIVATE -fsanitize=fuzzer)
    else()
        target_sources(${_name} PRIVATE driver.cpp)
        add_test(NAME ${_name} COMMAND ${_name} ${CMAKE_CURRENT_SOURCE_DIR}/corpus/${_corpus} 2)
    endif()
endforeach()
