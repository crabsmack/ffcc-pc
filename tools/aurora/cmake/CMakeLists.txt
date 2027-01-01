# The wrapper project tools/aurora/build.py configures: Aurora's libraries (the patched tree in
# AURORA_SOURCE_DIR, no examples or tests) plus one probe executable, aurora_linkinfo, that links
# the library set the port uses. build.py reads the probe's compile and link lines from
# build.ninja to report include dirs, defines, libraries and runtime DLLs to consumers
# (tools/port/build.py), so they never have to know Aurora's CMake.
cmake_minimum_required(VERSION 3.25)
project(ffcc_aurora LANGUAGES C CXX)

if (NOT AURORA_SOURCE_DIR)
  message(FATAL_ERROR "set -DAURORA_SOURCE_DIR=<patched Aurora tree>")
endif ()

# The DLLs built here (libpng, zlib) ship unchanged: without a debug record, which names this machine's folders, and
# with the same bytes under another key (compared 2027-01-01), so that their SHA-256 in config/pins.toml [shipped_intact] stays right.
if (WIN32)
  foreach (flag /DEBUG:NONE /Brepro)
    add_link_options("$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,SHARED_LIBRARY>:LINKER:${flag}>")
  endforeach ()
endif ()
add_subdirectory("${AURORA_SOURCE_DIR}" aurora)
include("${AURORA_SOURCE_DIR}/cmake/AuroraCopyRuntimeDLLs.cmake")

# The GameCube set (K1 §1: core + gx + os + vi is the minimum; the rest are what FFCC calls).
# Not linked: main (the port has its own entry point), ms/kpad/wpad (Wii).
set(FFCC_AURORA_LIBS aurora::core aurora::os aurora::gx aurora::gd aurora::vi aurora::pad aurora::si
    aurora::mtx aurora::dvd aurora::card aurora::thp)

add_executable(aurora_linkinfo linkinfo.cpp)
target_link_libraries(aurora_linkinfo PRIVATE ${FFCC_AURORA_LIBS})
aurora_copy_runtime_dlls(aurora_linkinfo)
