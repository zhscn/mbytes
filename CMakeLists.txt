cmake_minimum_required(VERSION 4.5)
project(mbytes LANGUAGES CXX)

find_package(Threads REQUIRED)
add_library(mbytes STATIC)
add_library(mbytes::mbytes ALIAS mbytes)
target_compile_features(mbytes PUBLIC cxx_std_20)
target_link_libraries(mbytes PRIVATE Threads::Threads)
target_sources(mbytes
    PUBLIC FILE_SET headers TYPE HEADERS BASE_DIRS include
        FILES include/mbytes/ffi.h
    PUBLIC FILE_SET api TYPE CXX_MODULES BASE_DIRS src
        FILES src/mbytes.cppm src/span.cppm src/protocol.cppm
              src/buffer.cppm src/chain.cppm
    PRIVATE FILE_SET impl TYPE CXX_MODULES BASE_DIRS src
        FILES src/buffer.cc src/chain.cc src/pool.cc)

if(UNIX)
    add_library(mbytes_posix STATIC)
    add_library(mbytes::posix ALIAS mbytes_posix)
    target_link_libraries(mbytes_posix PUBLIC mbytes)
    target_sources(mbytes_posix PUBLIC FILE_SET CXX_MODULES BASE_DIRS src FILES src/posix.cppm)
endif()

if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
    add_executable(receive examples/receive.cc)
    target_link_libraries(receive PRIVATE mbytes)
    if(BUILD_TESTING)
        add_executable(check tests/check.cc)
        target_link_libraries(check PRIVATE mbytes Threads::Threads)
        add_test(NAME buffers COMMAND check)
        add_executable(check_allocation tests/allocation.cc)
        target_link_libraries(check_allocation PRIVATE mbytes)
        add_test(NAME allocation COMMAND check_allocation)
        add_executable(check_protocol tests/protocol.cc)
        target_link_libraries(check_protocol PRIVATE mbytes)
        add_test(NAME protocol COMMAND check_protocol)
        if(UNIX)
            add_executable(check_posix tests/posix.cc)
            target_link_libraries(check_posix PRIVATE mbytes_posix)
            add_test(NAME vectored_io COMMAND check_posix)
        endif()
        add_test(NAME receive COMMAND receive)
    endif()
endif()
