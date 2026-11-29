# bfbc - ReXGlue Recompiled Project
#
# The SDK provides the build entry points. The reference is
# refs/rexglue-src/docs/site/pages/reference/cmake.md; the two lines below are the migration
# it documents for a project that used an earlier SDK (delete generated/rexglue.cmake, then
# find the package and call rexglue_project). rexglue_project errors when that file exists.

cmake_minimum_required(VERSION 3.25)
project(bfbc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(rexglue 0.12.0 REQUIRED CONFIG)
rexglue_project(bfbc OUTPUT_DIR generated/default)

# Sources
set(BFBC_SOURCES
    src/main.cpp
    src/bfbc_compat_hooks.cpp
    src/bfbc_fault_report.cpp
)

if(WIN32)
    add_executable(bfbc WIN32 ${BFBC_SOURCES})
else()
    add_executable(bfbc ${BFBC_SOURCES})
endif()

# Add the generated sources, the SDK target and the runtime files. As of SDK 0.11 this also
# stages every runtime module (rexgpu-xenos-d3d12.dll and friends) next to the executable:
# rexglue_setup_target used to need GPU_PLUGINS xenos because plugins were absent from
# TARGET_RUNTIME_DLLS, and that argument is gone - the SDK stages the modules itself, so
# naming a GPU plugin here would now be an error.
rexglue_setup_target(bfbc)

# Ask the linker for a map file. When the runtime reports a host-side fault it gives frames as
# "bfbc.exe!0xD45E13" - offsets with no name attached, which is no use for finding the guest function that
# caused them. A map lists every symbol with its RVA, so a reported offset can be resolved to the generated
# function it belongs to (and from that name to the guest address). This changes only the link step: the
# executable itself is bit-for-bit what it was without the option.
# through -Xlinker because the link step is driven by clang++, which does not know /MAP itself.
target_link_options(bfbc PRIVATE -Xlinker /MAP)

# Input replay: a stand-in xinput1_4.dll that serves gamepad state from a recorded session, so a play
# session recorded by tools/gamepad_record.ps1 can be replayed as a test. It is deliberately built into
# its own subdirectory: a library by that name sitting next to bfbc.exe would be picked up by SDL during
# ordinary play. tools/playtest.ps1 copies it beside the executable for the duration of one scripted run
# and removes it afterwards.
add_library(bfbc_xinput_shim SHARED
    src/input_shim/xinput_shim.cpp
    src/input_shim/xinput1_4.def
)
# The shim is a host-side utility: it reads C environment variables and files, and the portable names are
# what it uses. Silencing the secure-CRT suggestions keeps the build log free of noise that hides errors.
target_compile_definitions(bfbc_xinput_shim PRIVATE _CRT_SECURE_NO_WARNINGS)
set_target_properties(bfbc_xinput_shim PROPERTIES
    OUTPUT_NAME xinput1_4
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/input_shim
)

# The runtime reads "<exe_dir>/<app name>.toml" before logging starts, which is the
# only place settings that must hold from the first frame can be set. Ship the
# project's copy with the binary instead of repeating it on the command line.
#
# This is a target of its own, not a POST_BUILD step on bfbc: a POST_BUILD command only runs
# when the executable links, so editing the configuration alone would leave the copy next to the
# exe stale - it looks built, and the game runs with the old settings. An ALL target with the
# configuration as its dependency runs on every build (copy_if_different makes that free) and
# therefore follows the file.
add_custom_target(bfbc_runtime_config ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_CURRENT_SOURCE_DIR}/config/bfbc.toml
            $<TARGET_FILE_DIR:bfbc>/bfbc.toml
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/config/bfbc.toml
    COMMENT "Installing runtime configuration bfbc.toml")
add_dependencies(bfbc bfbc_runtime_config)
