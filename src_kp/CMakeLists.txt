cmake_minimum_required(VERSION 3.16)
project(os_coursework LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(chat_ipc STATIC
    src/common/message_queue.c
    src/common/shared_memory.c
)
target_include_directories(chat_ipc PUBLIC include)
target_link_libraries(chat_ipc PUBLIC Threads::Threads)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(chat_ipc PUBLIC rt)
endif()

add_executable(server
    src/server/main.c
    src/server/server.c
    src/server/history.c
)
target_link_libraries(server PRIVATE chat_ipc)

add_library(chat_client STATIC src/client/client.c)
target_include_directories(chat_client PUBLIC src/client)
target_link_libraries(chat_client PUBLIC chat_ipc)

add_executable(client src/client/main.c)
target_link_libraries(client PRIVATE chat_client)
