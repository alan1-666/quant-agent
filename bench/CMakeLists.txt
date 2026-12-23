# 微基准：每个 <名字>_bench.cpp 编成一个程序。只在 release 里编，不当测试跑。
# 一次全跑并出表格：bench/run.sh。
file(GLOB _files CONFIGURE_DEPENDS *_bench.cpp)
foreach(_file ${_files})
    get_filename_component(_name ${_file} NAME_WE)
    add_executable(${_name} ${_file})
    target_link_libraries(${_name} PRIVATE quant_options quant_core benchmark::benchmark_main)
    foreach(_lib quant_md quant_net quant_evm quant_binance quant_mdbench simdjson::simdjson Boost::lockfree nlohmann_json::nlohmann_json)
        if(TARGET ${_lib})
            target_link_libraries(${_name} PRIVATE ${_lib})
        endif()
    endforeach()
    target_compile_definitions(${_name} PRIVATE
        QUANT_MDBENCH_FIXTURES="${PROJECT_SOURCE_DIR}/apps/mdbench/test/fixtures")
endforeach()
# 一键脚本自己的测试：程序都换成假的，几秒钟跑完。
add_test(NAME bench_run_script COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_test.sh)
