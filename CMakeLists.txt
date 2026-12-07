cmake_minimum_required(VERSION 3.16)
project(lrdb LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(lrdb_core STATIC
    src/io.cpp
    src/memtable.cpp
    src/wal.cpp
    src/sstable.cpp
    src/db.cpp
    src/http_server.cpp
)

target_include_directories(lrdb_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lrdb_core PUBLIC Threads::Threads)

if(WIN32)
    target_link_libraries(lrdb_core PUBLIC ws2_32)
endif()

if(MSVC)
    target_compile_options(lrdb_core PRIVATE /W4)
else()
    target_compile_options(lrdb_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(lrdb src/main.cpp)
target_link_libraries(lrdb PRIVATE lrdb_core)

enable_testing()
add_executable(lrdb_test tests/lrdb_test.cpp)
target_link_libraries(lrdb_test PRIVATE lrdb_core)
add_test(NAME lrdb_test COMMAND lrdb_test)
