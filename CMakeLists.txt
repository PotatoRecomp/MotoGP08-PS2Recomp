# MotoGP 08 (PlayStation 2), statically recompiled

cmake_minimum_required(VERSION 3.25)
project(MotoGP08 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Locate SDK: sdk/ here, two folders up inside templates, or checkout beside this repository
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/Ps2Recomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/sdk)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/Ps2Recomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../..)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../PS2-ELFRecomp/cmake/Ps2Recomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../PS2-ELFRecomp)
else()
    message(FATAL_ERROR "PS2-ELFRecomp SDK not found beside repository or in sdk/")
endif()
include(${SDK}/cmake/Ps2Recomp.cmake)

file(GLOB PS2_HOST_SOURCES CONFIGURE_DEPENDS src/*/*.cpp)
list(FILTER PS2_HOST_SOURCES EXCLUDE REGEX "/src/game/")

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS config/game.toml)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/config/game.toml)
    file(STRINGS config/game.toml GAME_PARTITIONS REGEX "^partitions *=")
    string(REGEX MATCH "[0-9]+" GAME_PARTITIONS "${GAME_PARTITIONS}")
endif()
if(NOT GAME_PARTITIONS)
    set(GAME_PARTITIONS 64)
endif()

# target = GAME_EXE in build.bat, elf = GAME_ELF in assets/
add_elf_image(MotoGP08 SLUS_218.11 game.toml ${GAME_PARTITIONS} game)

# LTO takes many minutes on the VU1 programs
if(ANDROID)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/generated/game/vu1_aot.cpp PROPERTIES COMPILE_OPTIONS "-O3;-fno-lto")
endif()
