find_package(Threads REQUIRED)

# Every file is one executable and one test
function(kura_add_test name source)
    add_executable(${name} ${source} support.cpp)
    target_link_libraries(${name} PRIVATE kura Threads::Threads)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    target_compile_options(${name} PRIVATE -Wall -Wextra)

    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()

kura_add_test(checksum_test checksum_test.cpp)
kura_add_test(store_test store_test.cpp)
kura_add_test(walk_test walk_test.cpp)
kura_add_test(record_test record_test.cpp)
kura_add_test(crash_test crash_test.cpp)
kura_add_test(disk_full_test disk_full_test.cpp)

# A power cut needs a file system that can forget what wasn't synced, FUSE gives one without root
find_package(PkgConfig)

if(PkgConfig_FOUND)
    pkg_check_modules(FUSE3 IMPORTED_TARGET fuse3)
endif()

if(FUSE3_FOUND)
    add_executable(powercut_fs powercut/powercut_fs.cpp)
    target_link_libraries(powercut_fs PRIVATE PkgConfig::FUSE3)
    target_compile_features(powercut_fs PRIVATE cxx_std_23)
    target_compile_options(powercut_fs PRIVATE -Wall -Wextra)

    kura_add_test(power_test power_test.cpp)
    target_compile_definitions(power_test PRIVATE KURA_POWERCUT_FS="$<TARGET_FILE:powercut_fs>")
    add_dependencies(power_test powercut_fs)
endif()
