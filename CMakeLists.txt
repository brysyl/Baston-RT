cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{QNX_TARGET} AND NOT DEFINED CMAKE_SYSTEM_NAME)
    set(CMAKE_SYSTEM_NAME QNX)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "QNX" AND NOT DEFINED CMAKE_C_COMPILER)
    set(CMAKE_C_COMPILER qcc CACHE FILEPATH "QNX C compiler")
endif()

project(BastionRT VERSION 0.2.0 LANGUAGES C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(CMAKE_SYSTEM_NAME STREQUAL "QNX" OR CMAKE_C_COMPILER_ID STREQUAL "QCC")
    set(BASTION_QNX TRUE)
else()
    set(BASTION_QNX FALSE)
endif()

find_package(Threads REQUIRED)

set(BASTION_COMMON_SOURCES
    src/telemetry.c
    src/fault_handler.c
    src/watchdog.c
)

add_executable(bastion_daemon src/main.c ${BASTION_COMMON_SOURCES})
add_executable(bastion_worker src/worker.c ${BASTION_COMMON_SOURCES})

foreach(target bastion_daemon bastion_worker)
    target_include_directories(${target} PRIVATE include)
    target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L)
    target_compile_options(${target} PRIVATE
        -Wall
        -Wextra
        -Werror
        -O3
        -pthread
    )
    target_link_libraries(${target} PRIVATE Threads::Threads)
endforeach()

if(BASTION_QNX)
    target_compile_definitions(bastion_daemon PRIVATE BASTION_QNX=1)
    target_compile_definitions(bastion_worker PRIVATE BASTION_QNX=1)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(bastion_daemon PRIVATE rt)
    target_link_libraries(bastion_worker PRIVATE rt)
endif()

install(TARGETS bastion_daemon bastion_worker RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING AND NOT BASTION_QNX)
    add_test(
        NAME daemon_help
        COMMAND bastion_daemon --help
    )
    add_test(
        NAME daemon_stress
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/scripts/smoke_test.sh
                $<TARGET_FILE:bastion_daemon>
    )
endif()
