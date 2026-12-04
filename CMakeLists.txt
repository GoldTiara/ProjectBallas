# ProjectBallas - static recompilation of GTA San Andreas (PS2) to PC.
# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.24)
project(ProjectBallas LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter)
endif()

# Core library: ISO, ELF/overlays, R5900 decoder, disc loading, analysis.
add_library(ballas_core STATIC
  src/common/sha1.cpp
  src/common/file.cpp
  src/iso/iso9660.cpp
  src/elf/elf.cpp
  src/elf/mwo3.cpp
  src/r5900/disasm.cpp
  src/game/disc.cpp
  src/analysis/analyzer.cpp
  src/runtime/hooks.cpp
  src/runtime/interpreter.cpp
)
target_include_directories(ballas_core PUBLIC src)

add_executable(ballas-inspect tools/ballas-inspect/main.cpp)
target_link_libraries(ballas-inspect PRIVATE ballas_core)

add_executable(ballas-analyze tools/ballas-analyze/main.cpp)
target_link_libraries(ballas-analyze PRIVATE ballas_core)

option(BALLAS_TESTS "Build tests" ON)
if(BALLAS_TESTS)
  enable_testing()
  add_executable(ballas_tests tests/test_main.cpp)
  target_link_libraries(ballas_tests PRIVATE ballas_core)
  add_test(NAME ballas_tests COMMAND ballas_tests)
endif()
