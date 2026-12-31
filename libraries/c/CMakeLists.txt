# Copyright (c) 2026 Lukas Brinias
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20)     # for ctest --test-dir
project(lokprogrammer LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LOK_SANITIZE "AddressSanitizer and UndefinedBehaviorSanitizer (GCC, Clang)" OFF)

if(MSVC)
    add_compile_options(/W4)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()
if(LOK_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(lokprogrammer src/frame.c src/session.c src/service.c)
target_include_directories(lokprogrammer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(lok-check example/main.c)
if(WIN32)
    target_sources(lok-check PRIVATE example/port_windows.c)
else()
    target_sources(lok-check PRIVATE example/port_posix.c)
endif()
target_link_libraries(lok-check PRIVATE lokprogrammer)

# Tests: what the exchange files show, and test.c for the rest.
enable_testing()

add_executable(lok-test tests/test.c)
target_link_libraries(lok-test PRIVATE lokprogrammer)
add_test(NAME unit COMMAND lok-test)

# The header from C++, if there is a compiler for it.
include(CheckLanguage)
check_language(CXX)
if(CMAKE_CXX_COMPILER)
    enable_language(CXX)
    add_executable(lok-cpp tests/cpp.cpp)
    target_compile_features(lok-cpp PRIVATE cxx_std_11)
    target_link_libraries(lok-cpp PRIVATE lokprogrammer)
    add_test(NAME cpp COMMAND lok-cpp)
endif()

set(EXCHANGES ${CMAKE_CURRENT_SOURCE_DIR}/../../exchanges)
file(GLOB PASSING CONFIGURE_DEPENDS ${EXCHANGES}/*.txt)
file(GLOB BROKEN CONFIGURE_DEPENDS ${EXCHANGES}/broken/*.txt)
if(NOT PASSING OR NOT BROKEN)
    message(FATAL_ERROR "no exchange files in ${EXCHANGES}")
endif()
add_executable(lok-replay tests/replay.c)
target_link_libraries(lok-replay PRIVATE lokprogrammer)
add_test(NAME exchanges COMMAND lok-replay ${PASSING})
add_test(NAME broken-exchanges COMMAND lok-replay --must-fail ${BROKEN})
