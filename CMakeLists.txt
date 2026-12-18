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

# Sources are grouped by layer: a folder uses only its own headers and those
# of the folders listed before it (render/ uses only base/).
set(JOOBALLIN_CORE_SOURCES
    # base/ - types, arenas, hash map, text, XML, memory layout, jobs, OS layer.
    src/base/base.h
    src/base/base.cpp
    src/base/arena.h
    src/base/arena.cpp
    src/base/hash.h
    src/base/hash.cpp
    src/base/text.h
    src/base/text.cpp
    src/base/memory.h
    src/base/memory.cpp
    src/base/jobs.h
    src/base/jobs.cpp
    src/base/xml.h
    src/base/xml.cpp
    src/base/sha256.h
    src/base/sha256.cpp
    src/base/json.h
    src/base/json.cpp
    src/base/platform.h
    # solution/ - the solution model, its loaders and the Solution Explorer tree.
    src/solution/solution.h
    src/solution/solution.cpp
    src/solution/solution_sln.cpp
    src/solution/solution_slnx.cpp
    src/solution/solution_cmake.cpp
    src/solution/project.cpp
    src/solution/tree.h
    src/solution/tree.cpp
    # code/ - reading, indexing, completing and editing source text.
    src/code/symbols.h
    src/code/symbols.cpp
    src/code/system_headers.h
    src/code/system_headers.cpp
    src/code/syntax.h
    src/code/syntax.cpp
    src/code/search.h
    src/code/search.cpp
    src/code/symbol_colors.h
    src/code/symbol_colors.cpp
    src/code/completion.h
    src/code/completion.cpp
    src/code/dotnet.h
    src/code/dotnet.cpp
    src/code/finder.h
    src/code/finder.cpp
    src/code/editor.h
    src/code/editor.cpp
    src/code/rename.h
    src/code/rename.cpp
    # ide/ - what the IDE does, without UI: workspace, build, debug, create, terminal, Git, updates.
    src/ide/workspace.h
    src/ide/workspace.cpp
    src/ide/explorer.h
    src/ide/explorer.cpp
    src/ide/watch.h
    src/ide/watch.cpp
    src/ide/source_watch.cpp
    src/ide/build.h
    src/ide/build.cpp
    src/ide/build_eval.cpp
    src/ide/build_cmake.cpp
    src/ide/debugger.h
    src/ide/debugger.cpp
    src/ide/scaffold.h
    src/ide/scaffold.cpp
    src/ide/exclusions.h
    src/ide/exclusions.cpp
    src/ide/reveal.h
    src/ide/reveal.cpp
    src/ide/rename_files.h
    src/ide/rename_files.cpp
    src/ide/jumplist.h
    src/ide/jumplist.cpp
    src/ide/terminal.h
    src/ide/terminal.cpp
    src/ide/git.h
    src/ide/git.cpp
    src/ide/git_publish.h
    src/ide/git_publish.cpp
    src/ide/update.h
    src/ide/update.cpp
    src/ide/session.h
    src/ide/session.cpp
    # render/ - fonts, glyph atlas, draw lists and the reference renderer.
    src/render/font.h
    src/render/font.cpp
    src/render/glyph_atlas.h
    src/render/glyph_atlas.cpp
    src/render/draw.h
    src/render/draw.cpp
    src/render/render_cpu.h
    src/render/render_cpu.cpp
    src/render/ico.h
    src/render/ico.cpp
    # ui/ - the immediate-mode UI and the views drawn with it.
    src/ui/ui.h
    src/ui/ui.cpp
    src/ui/ui_menu.cpp
    src/ui/ui_chrome.cpp
    src/ui/ui_widgets.cpp
    src/ui/ui_memory.h
    src/ui/ui_memory.cpp
    src/ui/dock.h
    src/ui/dock.cpp
    src/ui/ui_dock.h
    src/ui/ui_dock.cpp
    src/ui/ui_editor.h
    src/ui/ui_editor.cpp
    src/ui/ui_completion.h
    src/ui/ui_completion.cpp
    src/ui/ui_create.h
    src/ui/ui_create.cpp
    src/ui/ui_terminal.h
    src/ui/ui_terminal.cpp
    src/ui/ui_update.h
    src/ui/ui_update.cpp
)
if(WIN32)
    list(APPEND JOOBALLIN_CORE_SOURCES src/base/platform_win32.cpp)
else()
    list(APPEND JOOBALLIN_CORE_SOURCES src/base/platform_posix.cpp)
endif()

add_library(jooballin_core STATIC ${JOOBALLIN_CORE_SOURCES})
target_include_directories(jooballin_core PUBLIC src)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/src" PREFIX src FILES ${JOOBALLIN_CORE_SOURCES})
if(WIN32)
    target_compile_definitions(jooballin_core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0601)
    target_link_libraries(jooballin_core PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(jooballin_core PUBLIC Threads::Threads)
endif()

# The build's version. CI stamps the builds it releases (pushes to main) with
# its run number; a local build is version 0, which never updates or
# installs itself (so it never replaces a debug build).
set(JOOBALLIN_VERSION "0" CACHE STRING "Build number stamped into the IDE (0: a local build)")
set(JOOBALLIN_COMMIT "" CACHE STRING "The commit built (hex)")
set(JOOBALLIN_UPDATE_REPOSITORY "EricLeeFriedman/JooballinIDE" CACHE STRING "The GitHub repository whose releases update the IDE")
set(JOOBALLIN_GITHUB_CLIENT_ID "" CACHE STRING "A GitHub App's client ID for signing in with the browser (empty: tokens only)")
if(NOT JOOBALLIN_VERSION MATCHES "^[0-9]+$" OR JOOBALLIN_VERSION GREATER 4294967295)
    message(FATAL_ERROR "JOOBALLIN_VERSION must be a number below 2^32.")
endif()
if(NOT JOOBALLIN_COMMIT MATCHES "^[0-9a-fA-F]*$")
    message(FATAL_ERROR "JOOBALLIN_COMMIT must be a hex commit hash.")
endif()
if(NOT JOOBALLIN_UPDATE_REPOSITORY MATCHES "^[A-Za-z0-9-]+/[A-Za-z0-9._-]+$")
    message(FATAL_ERROR "JOOBALLIN_UPDATE_REPOSITORY must be owner/name.")
endif()
if(NOT JOOBALLIN_GITHUB_CLIENT_ID MATCHES "^[A-Za-z0-9._-]*$")
    message(FATAL_ERROR "JOOBALLIN_GITHUB_CLIENT_ID must be a GitHub App client ID.")
endif()
math(EXPR JOOBALLIN_VERSION_HIGH "${JOOBALLIN_VERSION} / 65536")
math(EXPR JOOBALLIN_VERSION_LOW "${JOOBALLIN_VERSION} % 65536")
if(JOOBALLIN_VERSION EQUAL 0)
    set(JOOBALLIN_VERSION_TEXT "dev")
else()
    string(SUBSTRING "${JOOBALLIN_COMMIT}" 0 7 JOOBALLIN_COMMIT_SHORT)
    set(JOOBALLIN_VERSION_TEXT "${JOOBALLIN_VERSION} (${JOOBALLIN_COMMIT_SHORT})")
endif()
set(JOOBALLIN_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")

# The IDE itself (Windows only).
if(WIN32)
    enable_language(RC)
    configure_file(src/win32/version.h.in "${JOOBALLIN_GENERATED_DIR}/win32/version.h" @ONLY)
    # The exe's icon is the app mark, drawn at build time by the IDE's own
    # renderer (tools/mark_icon.cpp) so it matches the window's icon.
    set(JOOBALLIN_ICON "${JOOBALLIN_GENERATED_DIR}/app.ico")
    configure_file(src/win32/app.rc.in "${JOOBALLIN_GENERATED_DIR}/app.rc" @ONLY)
    add_executable(jooballin_mark_icon tools/mark_icon.cpp)
    target_link_libraries(jooballin_mark_icon PRIVATE jooballin_core)
    add_custom_command(
        OUTPUT "${JOOBALLIN_ICON}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${JOOBALLIN_GENERATED_DIR}"
        COMMAND jooballin_mark_icon "${JOOBALLIN_ICON}"
        DEPENDS jooballin_mark_icon
        COMMENT "Drawing the app icon"
        VERBATIM)
    set_source_files_properties("${JOOBALLIN_GENERATED_DIR}/app.rc" PROPERTIES OBJECT_DEPENDS "${JOOBALLIN_ICON}")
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
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/ui.hlsl"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders/ui.hlsl"
            COMMENT "Compiling shader ${name} (${profile})"
            VERBATIM)
        set(JOOBALLIN_SHADER_HEADERS ${JOOBALLIN_SHADER_HEADERS} "${header}" PARENT_SCOPE)
    endfunction()
    jooballin_shader(ui_vs vs_4_0 vs_main)
    jooballin_shader(ui_ps ps_4_0 ps_main)

    # The Direct3D 11 draw list renderer.
    add_library(jooballin_d3d11 STATIC src/render/render_d3d11.h src/render/render_d3d11.cpp ${JOOBALLIN_SHADER_HEADERS})
    target_include_directories(jooballin_d3d11 PRIVATE "${JOOBALLIN_SHADER_DIR}")
    target_link_libraries(jooballin_d3d11 PUBLIC jooballin_core d3d11 dxgi)

    # Windows drawn by the IDE's UI (input, custom frame, DPI).
    add_library(jooballin_win32_ui STATIC
        src/win32/win32_window.h src/win32/win32_window.cpp
        src/win32/win32_icons.h src/win32/win32_icons.cpp)
    target_link_libraries(jooballin_win32_ui PUBLIC jooballin_d3d11 user32 gdi32 comctl32 shell32 ole32)

    # The application: every window is drawn by the IDE's own renderer and UI.
    # Its version comes from the generated version.h and app.rc, its icon
    # from the generated app.ico.
    add_executable(JooballinIDE WIN32 src/win32/win32_main.cpp src/win32/app.manifest
        "${JOOBALLIN_GENERATED_DIR}/app.rc" "${JOOBALLIN_ICON}")
    source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/src" PREFIX src FILES
        src/render/render_d3d11.h src/render/render_d3d11.cpp
        src/win32/win32_window.h src/win32/win32_window.cpp
        src/win32/win32_icons.h src/win32/win32_icons.cpp
        src/win32/win32_main.cpp src/win32/app.manifest)
    target_include_directories(JooballinIDE PRIVATE "${JOOBALLIN_GENERATED_DIR}")
    # crypt32: DPAPI, used only by the token helper mode (its own process).
    target_link_libraries(JooballinIDE PRIVATE jooballin_win32_ui comdlg32 shell32 ole32 dwmapi crypt32)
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
        add_executable(jooballin_app_tests tests/app_tests.cpp src/win32/app.manifest)
        target_link_libraries(jooballin_app_tests PRIVATE jooballin_win32_ui comdlg32 shell32 ole32 dwmapi crypt32)
        target_include_directories(jooballin_app_tests PRIVATE tests "${JOOBALLIN_GENERATED_DIR}")
        target_compile_definitions(jooballin_app_tests PRIVATE JOOBALLIN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden"
            JOOBALLIN_IDE_EXE="$<TARGET_FILE:JooballinIDE>")
        # It reads the IDE's exe (its icon resource).
        add_dependencies(jooballin_app_tests JooballinIDE)
        add_test(NAME jooballin_app_tests COMMAND jooballin_app_tests)
        set_tests_properties(jooballin_app_tests PROPERTIES TIMEOUT 120)
    endif()
endif()
