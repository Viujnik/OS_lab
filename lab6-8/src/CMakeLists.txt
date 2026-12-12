cmake_minimum_required(VERSION 3.16)
project(os_lab678 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_path(ZeroMQ_INCLUDE_DIR
        NAMES zmq.h
        HINTS /opt/homebrew/include /usr/local/include
)
find_library(ZeroMQ_LIBRARY
        NAMES zmq
        HINTS /opt/homebrew/lib /usr/local/lib
)

if(NOT ZeroMQ_INCLUDE_DIR OR NOT ZeroMQ_LIBRARY)
    message(FATAL_ERROR "ZeroMQ development files are required (libzmq3-dev on Ubuntu, zeromq on macOS).")
endif()
find_package(Threads REQUIRED)

add_executable(lab678 main.c controller.c worker.c protocol.c search.c)
target_compile_definitions(lab678 PRIVATE _POSIX_C_SOURCE=200809L)
if(APPLE)
    target_compile_definitions(lab678 PRIVATE _DARWIN_C_SOURCE)
endif()
target_include_directories(lab678 PRIVATE ${ZeroMQ_INCLUDE_DIR})
target_link_libraries(lab678 PRIVATE ${ZeroMQ_LIBRARY} Threads::Threads)
target_compile_options(lab678 PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME lab678_integration
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lab678.py"
                "$<TARGET_FILE:lab678>")
        set_tests_properties(lab678_integration PROPERTIES TIMEOUT 30)
    endif()
endif()
