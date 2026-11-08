cmake_minimum_required(VERSION 3.25)
project(kakuhou LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Kagune lives next to this repository, a project that already has it keeps its own
set(KAGUNE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Kagune" CACHE PATH "Path of the Kagune source")

option(KAKUHOU_SANITIZE "Build with address and undefined behavior sanitizers" OFF)
if(KAKUHOU_SANITIZE)
    set(KAGUNE_SANITIZE ON CACHE BOOL "" FORCE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

if(NOT TARGET kagune)
    add_subdirectory(${KAGUNE_DIR} kagune)
endif()

file(GLOB_RECURSE KAKUHOU_SOURCES CONFIGURE_DEPENDS src/*.cpp) # Find the all sources

add_library(kakuhou STATIC ${KAKUHOU_SOURCES})

target_compile_features(kakuhou PUBLIC cxx_std_23)
target_include_directories(kakuhou PUBLIC include)
target_link_libraries(kakuhou PUBLIC kagune)
target_compile_options(kakuhou PRIVATE -Wall -Wextra)

# Tests only when kakuhou is not a subproject
if(PROJECT_IS_TOP_LEVEL)
    enable_testing()
    add_subdirectory(tests)
endif()
