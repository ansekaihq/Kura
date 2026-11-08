find_package(Threads REQUIRED)

# Every file is one executable and one test
function(kakuhou_add_test name source)
    add_executable(${name} ${source} support.cpp)
    target_link_libraries(${name} PRIVATE kakuhou Threads::Threads)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    target_compile_options(${name} PRIVATE -Wall -Wextra)

    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

kakuhou_add_test(checksum_test checksum_test.cpp)
kakuhou_add_test(store_test store_test.cpp)
kakuhou_add_test(crash_test crash_test.cpp)
