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
  src/gs.cpp
  src/gs_mem.cpp
  src/gs_vif0.cpp
  src/gs_capture.cpp
  src/gs_worker.cpp
  src/savestate.cpp
  src/profiler.cpp
  src/vu1.cpp
  src/vu_jit.cpp
  src/hle.cpp
  src/net.cpp
  src/mc.cpp
  src/dbc.cpp
  src/netcnf.cpp
  src/window.cpp
)
target_include_directories(mgo1-run PRIVATE src)
target_compile_options(mgo1-run PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Static runtime so the exe runs without the toolchain's DLLs on PATH.
target_link_options(mgo1-run PRIVATE -static)
target_link_libraries(mgo1-run PRIVATE ws2_32 gdi32 user32 winmm)
