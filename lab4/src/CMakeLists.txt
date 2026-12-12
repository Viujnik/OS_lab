cmake_minimum_required(VERSION 4.1)
project(os_lab C)

set(CMAKE_C_STANDARD 23)

add_executable(main main.c)
add_executable(child1 child1.c)
add_executable(child2 child2.c)
add_dependencies(main child1 child2)
