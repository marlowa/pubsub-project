# tell_the_test: a program tells the test that started it what has happened, as data.
#
# This directory builds by itself, with nothing but a C++17 compiler, and as part of a larger project:
#
#   tell_the_test           headers only, for a program that has its own way of sending and receiving
#   tell_the_test_sockets   the same, with an ordinary TCP connection for a program that has none
cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(tell_the_test LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    add_compile_options(-Wall -Wextra -Wpedantic -Werror)
    find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)
    set(tell_the_test_python ${Python3_EXECUTABLE})
    enable_testing()
else()
    set(tell_the_test_python ${GENERATOR_PYTHON})
endif()

add_library(tell_the_test INTERFACE)
target_include_directories(tell_the_test INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_library(tell_the_test_sockets STATIC src/SocketEventChannel.cpp)
target_link_libraries(tell_the_test_sockets PUBLIC tell_the_test)

add_executable(tell_the_test_example_server example/ExampleServer.cpp)
target_link_libraries(tell_the_test_example_server PRIVATE tell_the_test_sockets)

# The tests are Python programs that use only its standard library. Each is told where the example server was built
# and where the library's Python is.
foreach(test_name IN ITEMS tests/test_tell_the_test.py example/test_two_servers.py)
    add_test(NAME ${test_name}
            COMMAND ${tell_the_test_python} ${CMAKE_CURRENT_SOURCE_DIR}/${test_name})
    set_tests_properties(${test_name} PROPERTIES ENVIRONMENT
            "EXAMPLE_SERVER=$<TARGET_FILE:tell_the_test_example_server>;PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/python:${CMAKE_CURRENT_SOURCE_DIR}/example;PYTHONDONTWRITEBYTECODE=1")
endforeach()
