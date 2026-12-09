cmake_minimum_required(VERSION 3.20)
project(mgo1_runtime CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_executable(mgo1-run
  src/main.cpp
  src/memory.cpp
  src/interp.cpp
  src/kernel.cpp
  src/vu0.cpp
  src/iop.cpp
  src/devices.cpp
  src/iso.cpp
  src/jsifman.cpp
  src/snd.cpp
  src/gs.cpp
  src/gs_mem.cpp
  src/gs_vif0.cpp
  src/gs_capture.cpp
  src/gs_worker.cpp
  src/gs_gif.cpp
  src/gs_vu.cpp
  src/gs_gpu.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/gs_raster.spv.h
  ${CMAKE_CURRENT_BINARY_DIR}/gs_display.spv.h
  ${CMAKE_CURRENT_BINARY_DIR}/gs_overlay.spv.h
  src/savestate.cpp
  src/profiler.cpp
  src/vu1.cpp
  src/vu_jit.cpp
  src/hle.cpp
  src/net.cpp
  src/hud.cpp
  src/mc.cpp
  src/dbc.cpp
  src/decomp/cache.cpp
  src/decomp/decomp.cpp
  src/decomp/exe.cpp
  src/decomp/gcl.cpp
  src/decomp/cmd.cpp
  src/decomp/res.cpp
  src/decomp/mem.cpp
  src/decomp/pack.cpp
  src/decomp/stage.cpp
  src/decomp/tex.cpp
  src/netcnf.cpp
  src/window.cpp
  src/ds3.cpp
  src/pad_map.cpp
  src/usbkb.cpp
  src/disc.cpp
  src/crash.cpp
)
target_include_directories(mgo1-run PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../toolchain/vulkan-headers/Vulkan-Headers-1.4.363/include)

# Compute shaders: GLSL -> SPIR-V as a C array (glslang from toolchain/).
set(GLSLANG ${CMAKE_CURRENT_SOURCE_DIR}/../toolchain/glslang/bin/glslang.exe)
foreach(SHADER gs_raster gs_display gs_overlay)
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${SHADER}.spv.h
    COMMAND ${GLSLANG} -V --target-env vulkan1.1 --vn ${SHADER}_spv -o ${CMAKE_CURRENT_BINARY_DIR}/${SHADER}.spv.h ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER}.comp
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER}.comp ${CMAKE_CURRENT_SOURCE_DIR}/shaders/gs_swizzle.glsl
    COMMENT "Compiling ${SHADER}.comp")
endforeach()
target_compile_options(mgo1-run PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Static runtime so the exe runs without the toolchain's DLLs on PATH.
target_link_options(mgo1-run PRIVATE -static)
# Static recompiler (docs/RECOMP.md), opt-in: -DMGO_RECOMP=ON translates the game's code from
# the user's own disc (disc/MGS3_N.unpacked.bin) to C++ in the build directory and builds it
# in. The result contains code derived from the game: never commit or distribute such a build.
option(MGO_RECOMP "Build in the statically recompiled game code (local builds only)" OFF)
if(MGO_RECOMP)
  set(RC_IMAGE ${CMAKE_CURRENT_SOURCE_DIR}/../disc/MGS3_N.unpacked.bin)
  set(RC_GEN ${CMAKE_CURRENT_SOURCE_DIR}/../tools/ee_recomp.py)
  set(RC_DIR ${CMAKE_CURRENT_BINARY_DIR}/recomp)
  # Stage overlays: disc/overlays/<stage>.bin (tools/extract_overlays.py), at configure time.
  file(GLOB RC_OVERLAYS ${CMAKE_CURRENT_SOURCE_DIR}/../disc/overlays/*.bin)
  set(RC_OUT ${RC_DIR}/rc_table.cpp)
  set(RC_ARGS)
  foreach(N RANGE 0 15)
    string(LENGTH "${N}" L)
    if(L EQUAL 1)
      set(N "0${N}")
    endif()
    list(APPEND RC_OUT ${RC_DIR}/rc_elf_${N}.cpp)
  endforeach()
  foreach(OV ${RC_OVERLAYS})
    get_filename_component(STAGE ${OV} NAME_WE)
    list(APPEND RC_ARGS --overlay ${STAGE}=${OV})
    foreach(N RANGE 0 7)
      list(APPEND RC_OUT ${RC_DIR}/rc_${STAGE}_0${N}.cpp)
    endforeach()
  endforeach()
  set(RC_SYMBOLS ${CMAKE_CURRENT_SOURCE_DIR}/../ghidra/symbols.txt)   # (names in the generated code)
  find_program(RC_PYTHON NAMES python python3 REQUIRED)
  add_custom_command(OUTPUT ${RC_OUT}
    COMMAND ${RC_PYTHON} -I ${RC_GEN} ${RC_IMAGE} ${RC_DIR} ${RC_ARGS} --shards 16 --overlay-shards 8 --symbols ${RC_SYMBOLS}
    DEPENDS ${RC_GEN} ${RC_IMAGE} ${RC_OVERLAYS} ${RC_SYMBOLS}
    COMMENT "Recompiling the game's code (tools/ee_recomp.py)")
  target_sources(mgo1-run PRIVATE ${RC_OUT})
  set_source_files_properties(${RC_OUT} PROPERTIES COMPILE_OPTIONS "-g0;-Wno-unused-label;-Wno-unused-variable")
  target_compile_definitions(mgo1-run PRIVATE MGO_RECOMP)
endif()
# Local experiments (git-ignored): src/dev_local.cpp, built in when present.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/dev_local.cpp)
  target_sources(mgo1-run PRIVATE src/dev_local.cpp)
  target_compile_definitions(mgo1-run PRIVATE MGO_DEV_LOCAL)
endif()
target_link_libraries(mgo1-run PRIVATE ws2_32 gdi32 user32 winmm ole32 hid setupapi shell32 uuid msimg32 iphlpapi bcrypt)

# Version shown by the launcher, the runtime (--version) and crash reports.
set(MGO_VERSION_BASE "0.1.0")
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE MGO_GIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(MGO_GIT)
  set(MGO_VERSION "${MGO_VERSION_BASE}-${MGO_GIT}")
else()
  set(MGO_VERSION "${MGO_VERSION_BASE}")
endif()
target_compile_definitions(mgo1-run PRIVATE MGO_VERSION="${MGO_VERSION}")

# The launcher (../launcher): settings, disc check / build, starts mgo1-run. Shares the
# controller readers with the runtime for its pad tester.
add_executable(MGOLauncher WIN32 ../launcher/launcher.cpp src/ds3.cpp src/pad_map.cpp)
target_include_directories(MGOLauncher PRIVATE src)
target_compile_definitions(MGOLauncher PRIVATE MGO_VERSION="${MGO_VERSION}")
target_compile_options(MGOLauncher PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_link_options(MGOLauncher PRIVATE -static -municode)
target_link_libraries(MGOLauncher PRIVATE user32 gdi32 comdlg32 shell32 winmm hid setupapi ole32 uuid)
# Its icon: ../launcher/launcher.ico when present (git-ignored, as it's a logo that isn't ours).
set(LAUNCHER_ICON ${CMAKE_CURRENT_SOURCE_DIR}/../launcher/launcher.ico)
if(EXISTS ${LAUNCHER_ICON})
  enable_language(RC)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/launcher.rc "1 ICON \"${LAUNCHER_ICON}\"\n")
  set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/launcher.rc PROPERTIES OBJECT_DEPENDS ${LAUNCHER_ICON})
  target_sources(MGOLauncher PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/launcher.rc)
endif()
