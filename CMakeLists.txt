cmake_minimum_required(VERSION 3.16)
project(JooballinIDE LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Enable link-time optimization for shipping builds when the toolchain supports it.
include(CheckIPOSupported)
check_ipo_supported(RESULT JOOBALLIN_IPO_SUPPORTED OUTPUT JOOBALLIN_IPO_ERROR LANGUAGES CXX)
if(JOOBALLIN_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
else()
    message(STATUS "Release IPO is unavailable: ${JOOBALLIN_IPO_ERROR}")
endif()

# C-style C++: no exceptions, no RTTI, warnings as errors.
if(MSVC)
    string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REGEX REPLACE "(^|[ \t])/GR([ \t]|$)" "\\1" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    set(JOOBALLIN_FLAGS /W4 /WX /GR- /EHs-c- /permissive- /utf-8 /D_HAS_EXCEPTIONS=0 /D_CRT_SECURE_NO_WARNINGS)
    add_link_options(/WX)
else()
    set(JOOBALLIN_FLAGS -Wall -Wextra -Werror -fno-exceptions -fno-rtti)
endif()
add_compile_options(${JOOBALLIN_FLAGS})

if(MSVC)
    add_compile_options("$<$<CONFIG:Release>:/O2;/Ob2;/Oi;/Ot;/Gy;/Gw>")
    add_link_options("$<$<CONFIG:Release>:/OPT:REF;/OPT:ICF;/INCREMENTAL:NO>")
else()
    add_compile_options("$<$<CONFIG:Release>:-O3;-ffunction-sections;-fdata-sections>")
    if(NOT APPLE)
        add_link_options("$<$<CONFIG:Release>:-Wl,--gc-sections>")
    endif()
endif()

set(JOOBALLIN_CORE_SOURCES
    src/base.cpp
    src/arena.cpp
    src/hash.cpp
    src/text.cpp
    src/memory.cpp
    src/jobs.cpp
    src/xml.cpp
    src/solution.cpp
    src/solution_sln.cpp
    src/solution_slnx.cpp
    src/project.cpp
    src/tree.cpp
    src/symbols.cpp
    src/search.cpp
    src/build.cpp
)
if(WIN32)
    list(APPEND JOOBALLIN_CORE_SOURCES src/platform_win32.cpp src/build_win32.cpp)
else()
    list(APPEND JOOBALLIN_CORE_SOURCES src/platform_posix.cpp)
endif()

add_library(jooballin_core STATIC ${JOOBALLIN_CORE_SOURCES})
target_include_directories(jooballin_core PUBLIC src)
if(WIN32)
    target_compile_definitions(jooballin_core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0601)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(jooballin_core PUBLIC Threads::Threads)
endif()

# The IDE itself (Windows only).
if(WIN32)
    set(JOOBALLIN_APP_SOURCES src/win32_main.cpp)
    if(MSVC)
        list(APPEND JOOBALLIN_APP_SOURCES src/app.manifest)
    else()
        enable_language(RC)
        list(APPEND JOOBALLIN_APP_SOURCES src/app.rc)
    endif()
    add_executable(JooballinIDE WIN32 ${JOOBALLIN_APP_SOURCES})
    target_link_libraries(JooballinIDE PRIVATE jooballin_core comctl32 comdlg32 shell32 ole32 uxtheme dwmapi user32 gdi32)
    if(NOT MSVC)
        target_link_options(JooballinIDE PRIVATE -municode -static)
    endif()
endif()

# Console tool that prints the explorer tree (all platforms).
add_executable(jooballin_dump tools/sln_dump.cpp)
target_link_libraries(jooballin_dump PRIVATE jooballin_core)

# Tests.
include(CTest)
if(BUILD_TESTING)
    add_executable(jooballin_tests tests/tests.cpp)
    target_link_libraries(jooballin_tests PRIVATE jooballin_core)
    target_compile_definitions(jooballin_tests PRIVATE JOOBALLIN_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME jooballin_tests COMMAND jooballin_tests)
    add_executable(jooballin_build_tests tests/build_tests.cpp)
    target_link_libraries(jooballin_build_tests PRIVATE jooballin_core)
    add_test(NAME jooballin_build_tests COMMAND jooballin_build_tests)
    set_tests_properties(jooballin_build_tests PROPERTIES TIMEOUT 30)
    if(WIN32)
        add_executable(jooballin_ui_tests tests/win32_ui_tests.cpp)
        target_link_libraries(jooballin_ui_tests PRIVATE jooballin_core comctl32 comdlg32 shell32 ole32 uxtheme dwmapi user32 gdi32)
        target_compile_definitions(jooballin_ui_tests PRIVATE JOOBALLIN_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        if(MSVC)
            target_sources(jooballin_ui_tests PRIVATE src/app.manifest)
        else()
            target_sources(jooballin_ui_tests PRIVATE src/app.rc)
            target_link_options(jooballin_ui_tests PRIVATE -static)
        endif()
        add_test(NAME jooballin_ui_tests COMMAND jooballin_ui_tests)
        set_tests_properties(jooballin_ui_tests PROPERTIES TIMEOUT 90)
    endif()
endif()
