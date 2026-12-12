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
  # The EE has no fused multiply-add: never let the compiler contract a*b+c.
  add_compile_options(-ffp-contract=off)
endif()

# Core library: ISO, ELF/overlays, R5900 decoder, disc loading, analysis.
add_library(ballas_core STATIC
  src/common/sha1.cpp
  src/common/file.cpp
  src/common/pad_script.cpp
  src/iso/iso9660.cpp
  src/elf/elf.cpp
  src/elf/mwo3.cpp
  src/r5900/disasm.cpp
  src/game/disc.cpp
  src/game/dev_tools.cpp
  src/game/draw_distance.cpp
  src/game/frame_trace.cpp
  src/game/game_catalog.cpp
  src/game/patches.cpp
  src/game/player_view.cpp
  src/game/scm.cpp
  src/game/script_bridge.cpp
  src/game/widescreen.cpp
  src/assets/img_archive.cpp
  src/assets/rw_txd.cpp
  src/assets/pc_textures.cpp
  src/hlr/atomic.cpp
  src/hlr/camera.cpp
  src/hlr/frame.cpp
  src/hlr/immediate.cpp
  src/hlr/pc_textures.cpp
  src/hlr/plants.cpp
  src/hlr/ps2_geometry.cpp
  src/hlr/ps2_texture.cpp
  src/hlr/skin.cpp
  src/vu/vif.cpp
  src/gs/gs_memory.cpp
  src/gs/gs.cpp
  src/gs/gif.cpp
  src/vu/vu_micro.cpp
  src/analysis/analyzer.cpp
  src/runtime/hooks.cpp
  src/runtime/interpreter.cpp
  src/runtime/dispatch.cpp
  src/recomp/emitter.cpp
  src/recomp/vu_emitter.cpp
  src/ee/kernel.cpp
  src/ee/sif.cpp
  src/iop/hle_servers.cpp
  src/iop/memcard.cpp
  src/iop/audio_driver.cpp
  src/audio/mixer.cpp
  src/iop/pad.cpp
  src/input/pc_controls.cpp
  src/host/fiber_posix.cpp
  src/config/ini.cpp
  src/config/settings.cpp
  src/config/fixes.cpp
  src/mods/mods.cpp
  src/launcher/model.cpp
  src/perf/perf_monitor.cpp
)
target_include_directories(ballas_core PUBLIC src)

add_executable(ballas-inspect tools/ballas-inspect/main.cpp)
target_link_libraries(ballas-inspect PRIVATE ballas_core)

add_executable(ballas-analyze tools/ballas-analyze/main.cpp)
target_link_libraries(ballas-analyze PRIVATE ballas_core)
add_executable(ballas-recomp tools/ballas-recomp/main.cpp)
target_link_libraries(ballas-recomp PRIVATE ballas_core)
add_executable(ballas-hlr-export tools/ballas-hlr-export/main.cpp)


# The game runner. Set BALLAS_GENERATED_DIR to a directory produced by
# `ballas-recomp <iso> -o <dir>` (under build/, never committed) to link the
# recompiled code; without it the runner uses the interpreter.
set(BALLAS_GENERATED_DIR "" CACHE PATH "Output directory of ballas-recomp to link into ballas")
# Host window: SDL3 + Vulkan (system packages).
find_package(SDL3 REQUIRED CONFIG)
find_package(Vulkan REQUIRED)
add_library(ballas_display STATIC src/host/display_vulkan.cpp src/host/audio_out.cpp)
target_include_directories(ballas_display PUBLIC src)
target_link_libraries(ballas_display PUBLIC SDL3::SDL3 Vulkan::Vulkan)
target_compile_options(ballas_display PRIVATE -Wno-missing-field-initializers)

# The Vulkan device the GPU renderers share.
add_library(ballas_gpu STATIC src/gpu/vulkan_device.cpp)
target_include_directories(ballas_gpu PUBLIC src)
target_link_libraries(ballas_gpu PUBLIC Vulkan::Vulkan)
# The window presents from that device when the renderers run on it.
target_link_libraries(ballas_display PUBLIC ballas_gpu)

# GS renderer on the GPU: compute shaders compiled to SPIR-V at build time.
find_program(GLSLC glslc REQUIRED)
set(BALLAS_GS_SHADERS gs_draw gs_upload gs_copy gs_clut gs_display gs_inject gs_snapshot)
set(BALLAS_GS_SPV "")
foreach(shader ${BALLAS_GS_SHADERS})
  set(src ${CMAKE_SOURCE_DIR}/src/gs/vulkan/shaders/${shader}.comp)
  set(out ${CMAKE_BINARY_DIR}/shaders/${shader}.spv.inc)
  add_custom_command(
    OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/shaders
    COMMAND ${GLSLC} --target-env=vulkan1.1 -O -mfmt=c -MD -MF ${out}.d -o ${out} ${src}
    DEPENDS ${src}
    DEPFILE ${out}.d
    COMMENT "Compiling ${shader}.comp"
    VERBATIM)
  list(APPEND BALLAS_GS_SPV ${out})
endforeach()
add_library(ballas_gs_vulkan STATIC src/gs/vulkan/gs_vulkan.cpp ${BALLAS_GS_SPV})
target_include_directories(ballas_gs_vulkan PUBLIC src PRIVATE ${CMAKE_BINARY_DIR}/shaders)
target_link_libraries(ballas_gs_vulkan PUBLIC ballas_core ballas_gpu)
target_compile_options(ballas_gs_vulkan PRIVATE -Wno-missing-field-initializers)

# High-level renderer on the GPU: graphics shaders compiled the same way.
set(BALLAS_HLR_SPV "")
foreach(shader hlr.vert hlr.frag)
  set(src ${CMAKE_SOURCE_DIR}/src/hlr/vulkan/shaders/${shader})
  set(out ${CMAKE_BINARY_DIR}/shaders/${shader}.spv.inc)
  add_custom_command(
    OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/shaders
    COMMAND ${GLSLC} --target-env=vulkan1.1 -O -mfmt=c -MD -MF ${out}.d -o ${out} ${src}
    DEPENDS ${src}
    DEPFILE ${out}.d
    COMMENT "Compiling ${shader}"
    VERBATIM)
  list(APPEND BALLAS_HLR_SPV ${out})
endforeach()
# The vertex shader again for skinned atomics.
set(out ${CMAKE_BINARY_DIR}/shaders/hlr_skin.vert.spv.inc)
add_custom_command(
  OUTPUT ${out}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/shaders
  COMMAND ${GLSLC} --target-env=vulkan1.1 -O -mfmt=c -DSKINNED -MD -MF ${out}.d -o ${out}
          ${CMAKE_SOURCE_DIR}/src/hlr/vulkan/shaders/hlr.vert
  DEPENDS ${CMAKE_SOURCE_DIR}/src/hlr/vulkan/shaders/hlr.vert
  DEPFILE ${out}.d
  COMMENT "Compiling hlr.vert (skinned)"
  VERBATIM)
list(APPEND BALLAS_HLR_SPV ${out})
add_library(ballas_hlr_vulkan STATIC src/hlr/vulkan/hlr_vulkan.cpp ${BALLAS_HLR_SPV})
target_include_directories(ballas_hlr_vulkan PUBLIC src PRIVATE ${CMAKE_BINARY_DIR}/shaders)
target_link_libraries(ballas_hlr_vulkan PUBLIC ballas_core ballas_gpu)
target_compile_options(ballas_hlr_vulkan PRIVATE -Wno-missing-field-initializers)

# Launcher UI: Dear ImGui (third_party/imgui, MIT) on SDL3 + Vulkan.
add_library(imgui STATIC
  third_party/imgui/imgui.cpp
  third_party/imgui/imgui_draw.cpp
  third_party/imgui/imgui_tables.cpp
  third_party/imgui/imgui_widgets.cpp
  third_party/imgui/backends/imgui_impl_sdl3.cpp
  third_party/imgui/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui SYSTEM PUBLIC third_party/imgui third_party/imgui/backends)
target_link_libraries(imgui PUBLIC SDL3::SDL3 Vulkan::Vulkan)
target_compile_options(imgui PRIVATE -w)
add_library(ballas_launcher STATIC src/launcher/ui.cpp)
target_link_libraries(ballas_launcher PUBLIC ballas_core imgui)
target_compile_options(ballas_launcher PRIVATE -Wno-missing-field-initializers)
# The in-game developer menu (F1), drawn by the display's ImGui overlay.
target_link_libraries(ballas_display PRIVATE imgui)
add_library(ballas_devmenu STATIC src/devmenu/dev_menu.cpp src/devmenu/perf_overlay.cpp)
target_link_libraries(ballas_devmenu PUBLIC ballas_core imgui)

add_executable(ballas tools/ballas/main.cpp)
target_link_libraries(ballas PRIVATE ballas_core ballas_display ballas_gs_vulkan ballas_hlr_vulkan ballas_launcher
                                     ballas_devmenu)
target_link_libraries(ballas-hlr-export PRIVATE ballas_core ballas_hlr_vulkan)
if(BALLAS_GENERATED_DIR)
  file(GLOB BALLAS_GENERATED_SOURCES CONFIGURE_DEPENDS ${BALLAS_GENERATED_DIR}/ballas_recomp_*.cpp)
  add_library(ballas_generated STATIC ${BALLAS_GENERATED_SOURCES})
  target_include_directories(ballas_generated PRIVATE ${BALLAS_GENERATED_DIR})
  target_link_libraries(ballas_generated PRIVATE ballas_core)
  target_compile_options(ballas_generated PRIVATE -w)
  target_link_libraries(ballas PRIVATE ballas_generated)
  target_compile_definitions(ballas PRIVATE BALLAS_HAVE_GENERATED=1)
endif()
# VU1 microprograms compiled by `ballas-recomp --vu1 <capture dir> -o <dir>`
# (also under build/, never committed).
set(BALLAS_VU1_DIR "" CACHE PATH "Output directory of ballas-recomp --vu1 to link into ballas")
if(BALLAS_VU1_DIR)
  file(GLOB BALLAS_VU1_SOURCES CONFIGURE_DEPENDS ${BALLAS_VU1_DIR}/ballas_vu1_*.cpp)
  target_sources(ballas PRIVATE ${BALLAS_VU1_SOURCES})
  set_source_files_properties(${BALLAS_VU1_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
  target_compile_definitions(ballas PRIVATE BALLAS_HAVE_VU1=1)
endif()

option(BALLAS_TESTS "Build tests" ON)
if(BALLAS_TESTS)
  enable_testing()
  add_executable(ballas_tests tests/test_main.cpp)
  target_link_libraries(ballas_tests PRIVATE ballas_core ballas_gs_vulkan)
  add_test(NAME ballas_tests COMMAND ballas_tests)
  # The PC control scheme: key mapping and player state (synthetic memory).
  add_executable(ballas_input_tests tests/test_input.cpp)
  target_link_libraries(ballas_input_tests PRIVATE ballas_core)
  add_test(NAME ballas_input_tests COMMAND ballas_input_tests)
  # The developer menu's command layer and disc parsers (no game data).
  add_executable(ballas_dev_tests tests/test_dev_tools.cpp)
  target_link_libraries(ballas_dev_tests PRIVATE ballas_core)
  add_test(NAME ballas_dev_tests COMMAND ballas_dev_tests)
  # The performance monitor: frame-time figures and DRM fdinfo parsing.
  add_executable(ballas_perf_tests tests/test_perf.cpp)
  target_link_libraries(ballas_perf_tests PRIVATE ballas_core)
  add_test(NAME ballas_perf_tests COMMAND ballas_perf_tests)

  # Differential test: synthetic program -> ballas-recomp -> C++ compiled here,
  # checked against the interpreter. Uses no game data.
  set(DIFFTEST_GEN ${CMAKE_CURRENT_BINARY_DIR}/difftest)
  add_executable(ballas-difftest-gen tests/difftest/gen.cpp)
  target_link_libraries(ballas-difftest-gen PRIVATE ballas_core)
  add_custom_command(
    OUTPUT ${DIFFTEST_GEN}/synthetic.bin
    COMMAND ${CMAKE_COMMAND} -E make_directory ${DIFFTEST_GEN}
    COMMAND ballas-difftest-gen ${DIFFTEST_GEN}/synthetic.bin
    DEPENDS ballas-difftest-gen)
  add_custom_command(
    OUTPUT ${DIFFTEST_GEN}/difftest_decls.h ${DIFFTEST_GEN}/difftest_000.cpp ${DIFFTEST_GEN}/difftest_table.cpp
    COMMAND ballas-recomp --raw ${DIFFTEST_GEN}/synthetic.bin --base 0x00100000 --entry 0x00100000
            --prefix difftest --per-file 100000 -o ${DIFFTEST_GEN}
    DEPENDS ballas-recomp ${DIFFTEST_GEN}/synthetic.bin)
  add_executable(ballas_difftest tests/difftest/difftest.cpp
                 ${DIFFTEST_GEN}/difftest_000.cpp ${DIFFTEST_GEN}/difftest_table.cpp)
  target_include_directories(ballas_difftest PRIVATE ${DIFFTEST_GEN} tests/difftest)
  target_link_libraries(ballas_difftest PRIVATE ballas_core)
  add_test(NAME ballas_difftest COMMAND ballas_difftest)

  # The same for VU microprograms: random programs -> capture files ->
  # ballas-recomp --vu1 -> compiled here, checked against the interpreter.
  set(VU_DIFFTEST_GEN ${CMAKE_CURRENT_BINARY_DIR}/vu_difftest)
  add_executable(ballas-vu-difftest-gen tests/vu_difftest/gen.cpp)
  target_link_libraries(ballas-vu-difftest-gen PRIVATE ballas_core)
  # 300 programs, 6 per generated file.
  set(VU_DIFFTEST_SOURCES ${VU_DIFFTEST_GEN}/vu_difftest_main.cpp)
  foreach(i RANGE 0 49)
    string(LENGTH "${i}" len)
    if(len EQUAL 1)
      set(n "00${i}")
    else()
      set(n "0${i}")
    endif()
    list(APPEND VU_DIFFTEST_SOURCES ${VU_DIFFTEST_GEN}/vu_difftest_${n}.cpp)
  endforeach()
  add_custom_command(
    OUTPUT ${VU_DIFFTEST_SOURCES}
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${VU_DIFFTEST_GEN}/capture
    COMMAND ${CMAKE_COMMAND} -E make_directory ${VU_DIFFTEST_GEN}/capture
    COMMAND ballas-vu-difftest-gen ${VU_DIFFTEST_GEN}/capture
    COMMAND ballas-recomp --vu1 ${VU_DIFFTEST_GEN}/capture --prefix vu_difftest -o ${VU_DIFFTEST_GEN}
    DEPENDS ballas-vu-difftest-gen ballas-recomp)
  add_executable(ballas_vu_difftest tests/vu_difftest/vu_difftest.cpp ${VU_DIFFTEST_SOURCES})
  target_include_directories(ballas_vu_difftest PRIVATE tests/vu_difftest)
  target_link_libraries(ballas_vu_difftest PRIVATE ballas_core)
  add_test(NAME ballas_vu_difftest COMMAND ballas_vu_difftest)
endif()
