cmake_minimum_required(VERSION 3.25)
project(kura LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Tsunagi lives next to this repository, a project that already has it keeps its own
set(TSUNAGI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Tsunagi" CACHE PATH "Path of the Tsunagi source")

option(KURA_SANITIZE "Build with address and undefined behavior sanitizers" OFF)
if(KURA_SANITIZE)
    set(TSUNAGI_SANITIZE ON CACHE BOOL "" FORCE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

if(NOT TARGET tsunagi)
    add_subdirectory(${TSUNAGI_DIR} tsunagi)
endif()

file(GLOB_RECURSE KURA_SOURCES CONFIGURE_DEPENDS src/*.cpp) # Find the all sources

add_library(kura STATIC ${KURA_SOURCES})

target_compile_features(kura PUBLIC cxx_std_23)
target_include_directories(kura PUBLIC include)
# SHA-256 comes from OpenSSL, it uses the SHA instructions of the CPU
find_package(OpenSSL REQUIRED)

target_link_libraries(kura PUBLIC tsunagi PRIVATE OpenSSL::Crypto)
target_compile_options(kura PRIVATE -Wall -Wextra)

# Tests only when kura is not a subproject
if(PROJECT_IS_TOP_LEVEL)
    enable_testing()
    add_subdirectory(tests)

    # Measures a real disk, nothing runs it by itself
    add_executable(store_bench benchmarks/store_bench.cpp)
    target_link_libraries(store_bench PRIVATE kura)
    target_compile_options(store_bench PRIVATE -Wall -Wextra)
endif()
