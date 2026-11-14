cmake_minimum_required(VERSION 3.16)

project(BastionRT VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_executable(bastion_daemon
    src/main.c
    src/watchdog.c
    src/fault_handler.c
    src/telemetry.c
)

target_include_directories(bastion_daemon PRIVATE include)
target_compile_definitions(bastion_daemon PRIVATE _POSIX_C_SOURCE=200809L)
target_compile_options(bastion_daemon PRIVATE
    -Wall
    -Wextra
    -O3
)
target_link_libraries(bastion_daemon PRIVATE Threads::Threads)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(bastion_daemon PRIVATE rt)
endif()

install(TARGETS bastion_daemon RUNTIME DESTINATION bin)
