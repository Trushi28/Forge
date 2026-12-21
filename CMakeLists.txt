# Native Windows build with MSVC (cl.exe), the way Neovim builds on Windows:
#
#   cmake -S . -B build-msvc -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-msvc
#   ctest --test-dir build-msvc --output-on-failure
#
# Run it from a "Developer PowerShell for VS" (or "x64 Native Tools Command
# Prompt"), which puts cl.exe, the Windows SDK and Ninja on PATH. The result
# is a self-contained forge.exe: the C runtime is linked in, nothing else to
# install. forge-net.exe comes from `cargo build --release` in net/ (Rust
# targets MSVC on Windows by default); put it next to forge.exe.
#
# Linux, macOS and MinGW-w64 use the Makefile. CMake accepts MinGW too, but
# only so this file can be checked without Visual Studio.
cmake_minimum_required(VERSION 3.21)
project(forge C)

if(NOT WIN32)
  message(FATAL_ERROR "CMakeLists.txt is for Windows; use the Makefile on this system (make).")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
# Release without NDEBUG, as the Makefile builds: assert() stays on (some
# tests do their work inside one).
if(MSVC)
  set(CMAKE_C_FLAGS_RELEASE "/O2")
else()
  set(CMAKE_C_FLAGS_RELEASE "-O2")
endif()
# The C runtime linked in (/MT), so forge.exe runs without a redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# The same files as SRCS in the Makefile, plus the Windows layer.
set(FORGE_CORE_SOURCES
  core/arena.c core/panes.c core/pluginmgr.c core/session.c core/netjson.c
  core/clipboard.c core/syntax.c core/utf8.c core/buffer.c core/config.c
  core/theme.c core/input.c core/ui.c core/render.c core/lsp.c core/completion.c
  core/palette.c core/undo.c core/git.c core/plugin.c core/sandbox.c
  core/forgescript.c core/ipc.c core/globals.c core/prompt.c core/recovery.c
  core/lang.c core/textops.c core/findbar.c core/loclist.c core/macro.c
  core/wrap.c core/layout.c core/explorer.c core/lspedit.c core/setup.c
  core/registry.c
  core/win_posix.c core/win_console.c core/win_sandbox.c)
# These need main.c's editor state, so the tests leave them out (EDITOR_ONLY
# in the Makefile).
set(FORGE_EDITOR_SOURCES core/main.c core/collab.c core/guildui.c core/lspui.c)

# Settings every Forge file is compiled with.
add_library(forge_settings INTERFACE)
target_include_directories(forge_settings INTERFACE core/win/include)
target_compile_definitions(forge_settings INTERFACE _WIN32_WINNT=0x0A00)
if(MSVC)
  # core/win/msvc: <unistd.h>, <dirent.h> and the other POSIX headers MSVC
  # lacks. core/win/posix.h is included first in every file, as -include
  # does for MinGW.
  target_include_directories(forge_settings INTERFACE core/win/msvc)
  target_compile_definitions(forge_settings INTERFACE
    _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS _CRT_DECLARE_NONSTDC_NAMES=1)
  target_compile_options(forge_settings INTERFACE
    /utf-8 /W3
    /FI${CMAKE_CURRENT_SOURCE_DIR}/core/win/posix.h
    # size_t -> int and double -> int conversions: everywhere in C code that
    # GCC's -Wall accepts; they would drown out real warnings.
    /wd4244 /wd4267)
  # 8 MiB of stack like Linux; Windows' default 1 MiB is too small for some
  # of the editor's larger locals.
  target_link_options(forge_settings INTERFACE /STACK:8388608)
else()
  target_compile_definitions(forge_settings INTERFACE _GNU_SOURCE)
  target_compile_options(forge_settings INTERFACE
    -Wall -Wextra -Wno-unused-result -Wno-format-truncation -Wno-missing-field-initializers
    -Wno-unknown-pragmas -include ${CMAKE_CURRENT_SOURCE_DIR}/core/win/posix.h)
  target_link_options(forge_settings INTERFACE -static -Wl,--stack,8388608)
endif()
target_link_libraries(forge_settings INTERFACE ws2_32 advapi32 user32 userenv ole32)

add_library(forge_core OBJECT ${FORGE_CORE_SOURCES})
target_link_libraries(forge_core PRIVATE forge_settings)

add_executable(forge ${FORGE_EDITOR_SOURCES} $<TARGET_OBJECTS:forge_core>)
target_link_libraries(forge PRIVATE forge_settings)

# The C test suite, as `make test` builds it.
add_executable(test_forge tests/test_main.c tests/win_net.c $<TARGET_OBJECTS:forge_core>)
target_link_libraries(test_forge PRIVATE forge_settings)

# Starts forge.exe in a real console and reads the screen back (CI runs it).
add_executable(win_screen_check tests/win_screen_check.c)
if(MSVC)
  target_compile_options(win_screen_check PRIVATE /utf-8 /W3)
endif()

enable_testing()
# From the source folder: the tests read examples and docs by relative path.
add_test(NAME forge_core_tests COMMAND test_forge WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
