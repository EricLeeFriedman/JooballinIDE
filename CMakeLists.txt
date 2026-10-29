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

# MSVC is the only supported Windows toolchain.
if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR "Windows builds require MSVC (Visual Studio 2026).")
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
    src/syntax.cpp
    src/search.cpp
    src/exclusions.cpp
    src/font.cpp
    src/glyph_atlas.cpp
    src/draw.cpp
    src/render_cpu.cpp
    src/ui_memory.cpp
    src/ui.cpp
    src/ui_menu.cpp
    src/ui_chrome.cpp
    src/ui_widgets.cpp
    src/explorer.cpp
    src/workspace.cpp
    src/watch.cpp
    src/reveal.cpp
    src/finder.cpp
    src/editor.cpp
    src/dock.cpp
    src/ui_dock.cpp
    src/ui_editor.cpp
    src/ui_completion.cpp
    src/ui_create.cpp
    src/symbol_colors.cpp
    src/completion.cpp
    src/build.cpp
    src/build_eval.cpp
    src/debugger.cpp
    src/scaffold.cpp
    src/dotnet.cpp
    src/terminal.cpp
    src/ui_terminal.cpp
)
# Parts that completion.cpp includes: listed (to show in the IDE) but not
# compiled on their own.
set(JOOBALLIN_CORE_PARTS
    src/completion_analysis.cpp
    src/completion_index.cpp
    src/completion_items.cpp
    src/completion_dotnet.cpp
    src/completion_signatures.cpp
    src/completion_worker.cpp
)
set_source_files_properties(${JOOBALLIN_CORE_PARTS} PROPERTIES HEADER_FILE_ONLY TRUE)
list(APPEND JOOBALLIN_CORE_SOURCES ${JOOBALLIN_CORE_PARTS})
if(WIN32)
    list(APPEND JOOBALLIN_CORE_SOURCES src/platform_win32.cpp)
else()
    list(APPEND JOOBALLIN_CORE_SOURCES src/platform_posix.cpp)
endif()

add_library(jooballin_core STATIC ${JOOBALLIN_CORE_SOURCES})
target_include_directories(jooballin_core PUBLIC src)
if(WIN32)
    target_compile_definitions(jooballin_core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0601)
    target_link_libraries(jooballin_core PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(jooballin_core PUBLIC Threads::Threads)
endif()

# The IDE itself (Windows only).
if(WIN32)
    # HLSL shaders are compiled to bytecode headers at build time with the
    # Windows SDK's fxc; nothing is compiled at run time.
    set(JOOBALLIN_FXC_HINTS)
    if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
        get_filename_component(JOOBALLIN_KITS_ROOT
            "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
        list(APPEND JOOBALLIN_FXC_HINTS "${JOOBALLIN_KITS_ROOT}/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
    endif()
    if(DEFINED ENV{WindowsSdkVerBinPath})
        list(APPEND JOOBALLIN_FXC_HINTS "$ENV{WindowsSdkVerBinPath}/x64")
    endif()
    foreach(JOOBALLIN_SDK_TOOL IN ITEMS "${CMAKE_MT}" "${CMAKE_RC_COMPILER}")
        if(JOOBALLIN_SDK_TOOL)
            get_filename_component(JOOBALLIN_SDK_TOOL_DIR "${JOOBALLIN_SDK_TOOL}" DIRECTORY)
            list(APPEND JOOBALLIN_FXC_HINTS "${JOOBALLIN_SDK_TOOL_DIR}")
        endif()
    endforeach()
    set(JOOBALLIN_PROGRAM_FILES_X86 "ProgramFiles(x86)")
    file(GLOB JOOBALLIN_FXC_INSTALLED "$ENV{${JOOBALLIN_PROGRAM_FILES_X86}}/Windows Kits/10/bin/*/x64/fxc.exe")
    list(SORT JOOBALLIN_FXC_INSTALLED)
    list(REVERSE JOOBALLIN_FXC_INSTALLED)
    foreach(JOOBALLIN_FXC_CANDIDATE IN LISTS JOOBALLIN_FXC_INSTALLED)
        get_filename_component(JOOBALLIN_FXC_CANDIDATE_DIR "${JOOBALLIN_FXC_CANDIDATE}" DIRECTORY)
        list(APPEND JOOBALLIN_FXC_HINTS "${JOOBALLIN_FXC_CANDIDATE_DIR}")
    endforeach()
    find_program(JOOBALLIN_FXC fxc HINTS ${JOOBALLIN_FXC_HINTS})
    if(NOT JOOBALLIN_FXC)
        message(FATAL_ERROR "fxc.exe (Windows SDK shader compiler) was not found.")
    endif()

    set(JOOBALLIN_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
    set(JOOBALLIN_SHADER_HEADERS)
    function(jooballin_shader name profile entry)
        set(header "${JOOBALLIN_SHADER_DIR}/${name}.h")
        add_custom_command(
            OUTPUT "${header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${JOOBALLIN_SHADER_DIR}"
            COMMAND "${JOOBALLIN_FXC}" /nologo /WX /O3 /Qstrip_reflect /Qstrip_debug
                    /T ${profile} /E ${entry} /Vn g_${name} /Fh "${header}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders/ui.hlsl"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders/ui.hlsl"
            COMMENT "Compiling shader ${name} (${profile})"
            VERBATIM)
        set(JOOBALLIN_SHADER_HEADERS ${JOOBALLIN_SHADER_HEADERS} "${header}" PARENT_SCOPE)
    endfunction()
    jooballin_shader(ui_vs vs_4_0 vs_main)
    jooballin_shader(ui_ps ps_4_0 ps_main)

    # The Direct3D 11 draw list renderer.
    add_library(jooballin_d3d11 STATIC src/render_d3d11.cpp ${JOOBALLIN_SHADER_HEADERS})
    target_include_directories(jooballin_d3d11 PRIVATE "${JOOBALLIN_SHADER_DIR}")
    target_link_libraries(jooballin_d3d11 PUBLIC jooballin_core d3d11 dxgi)

    # Windows drawn by the GPU UI (input, custom frame, DPI).
    add_library(jooballin_win32_ui STATIC src/win32_window.cpp src/win32_icons.cpp)
    target_link_libraries(jooballin_win32_ui PUBLIC jooballin_d3d11 user32 gdi32 comctl32 shell32 ole32)

    # The application: every window is drawn by the IDE's own renderer and UI.
    # win32_main.cpp includes its win32_main_*.cpp parts, so they are listed
    # (to show in the IDE) but not compiled on their own.
    set(JOOBALLIN_APP_PARTS
        src/win32_main_layout.cpp
        src/win32_main_documents.cpp
        src/win32_main_explorer.cpp
        src/win32_main_finder.cpp
        src/win32_main_defender.cpp
        src/win32_main_build.cpp
        src/win32_main_terminal.cpp
        src/win32_main_commands.cpp
        src/win32_main_dialogs.cpp
        src/win32_main_execute.cpp
        src/win32_main_views.cpp
        src/win32_main_windows.cpp
        src/win32_main_frame.cpp
        src/win32_main_lifetime.cpp
    )
    set_source_files_properties(${JOOBALLIN_APP_PARTS} PROPERTIES HEADER_FILE_ONLY TRUE)
    add_executable(JooballinIDE WIN32 src/win32_main.cpp ${JOOBALLIN_APP_PARTS} src/app.manifest)
    target_link_libraries(JooballinIDE PRIVATE jooballin_win32_ui comdlg32 shell32 ole32 dwmapi)
endif()

# Console tool that prints the explorer tree (all platforms).
add_executable(jooballin_dump tools/sln_dump.cpp)
target_link_libraries(jooballin_dump PRIVATE jooballin_core)

# Tests.
include(CTest)
if(BUILD_TESTING)
    add_executable(jooballin_tests
        tests/tests.cpp
        tests/tests_base.cpp
        tests/tests_build.cpp
        tests/tests_completion.cpp
        tests/tests_debugger.cpp
        tests/tests_dock.cpp
        tests/tests_dotnet.cpp
        tests/tests_editor.cpp
        tests/tests_scaffold.cpp
        tests/tests_search.cpp
        tests/tests_solution.cpp
        tests/tests_symbols.cpp
        tests/tests_terminal.cpp
        tests/tests_workspace.cpp)
    target_link_libraries(jooballin_tests PRIVATE jooballin_core)
    target_compile_definitions(jooballin_tests PRIVATE JOOBALLIN_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME jooballin_tests COMMAND jooballin_tests)

    # Fonts, glyph atlas, draw lists and the reference renderer (every platform).
    add_executable(jooballin_render_tests tests/render_tests.cpp)
    target_link_libraries(jooballin_render_tests PRIVATE jooballin_core)
    target_include_directories(jooballin_render_tests PRIVATE tests)
    target_compile_definitions(jooballin_render_tests PRIVATE JOOBALLIN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
    add_test(NAME jooballin_render_tests COMMAND jooballin_render_tests)

    # The immediate-mode UI core (every platform).
    add_executable(jooballin_ui_core_tests tests/ui_tests.cpp)
    target_link_libraries(jooballin_ui_core_tests PRIVATE jooballin_core)
    target_include_directories(jooballin_ui_core_tests PRIVATE tests)
    target_compile_definitions(jooballin_ui_core_tests PRIVATE JOOBALLIN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
    add_test(NAME jooballin_ui_core_tests COMMAND jooballin_ui_core_tests)
    if(WIN32)
        # The Direct3D renderer on WARP and the application's windows.
        add_executable(jooballin_app_tests tests/app_tests.cpp src/app.manifest)
        target_link_libraries(jooballin_app_tests PRIVATE jooballin_win32_ui comdlg32 shell32 ole32 dwmapi)
        target_include_directories(jooballin_app_tests PRIVATE tests)
        target_compile_definitions(jooballin_app_tests PRIVATE JOOBALLIN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
        add_test(NAME jooballin_app_tests COMMAND jooballin_app_tests)
        set_tests_properties(jooballin_app_tests PROPERTIES TIMEOUT 120)
    endif()
endif()
