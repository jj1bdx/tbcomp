# Copyright (c) 2027 Kenji Rikitake
#
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.21)
set(CMAKE_OSX_DEPLOYMENT_TARGET
    "11.0"
    CACHE STRING "Minimum macOS version")
# The plugin version is set only here. Write all three numbers, and keep
# the second and the third at 255 or less (see AU_VERSION_INTEGER).
project(
  tbcomp
  VERSION 0.3.0
  LANGUAGES C CXX)
include(FetchContent)
enable_testing()

set(CMAKE_CXX_EXTENSIONS OFF)
option(
  TBCOMP_SANITIZE
  "Build the core test with address and undefined-behavior sanitizers"
  OFF)

# ---- Core: headers only, no dependencies ----
add_library(core INTERFACE)
target_include_directories(core INTERFACE src/core)
target_compile_features(core INTERFACE cxx_std_23)

add_executable(test_core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE core)
target_compile_options(test_core PRIVATE -Wall -Wextra)
if(TBCOMP_SANITIZE)
  target_compile_options(test_core PRIVATE -fsanitize=address,undefined
                                           -fno-sanitize-recover=all)
  target_link_options(test_core PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME core COMMAND test_core)

# ---- CLAP wrapper ----
# The commit is version 1.2.6, pinned because a tag can be moved.
FetchContent_Declare(
  clap
  GIT_REPOSITORY https://github.com/free-audio/clap.git
  GIT_TAG 69a69252fdd6ac1d06e246d9a04c0a89d9607a17)
FetchContent_MakeAvailable(clap)

add_library(compressor_clap MODULE src/clap/compressor_clap.cpp)
target_link_libraries(compressor_clap PRIVATE core clap)
target_compile_features(compressor_clap PRIVATE cxx_std_23)
target_compile_options(compressor_clap PRIVATE -Wall -Wextra)
target_compile_definitions(compressor_clap
                           PRIVATE TBCOMP_VERSION="${PROJECT_VERSION}")
set_target_properties(
  compressor_clap
  PROPERTIES OUTPUT_NAME tbcomp
             PREFIX ""
             SUFFIX ".clap"
             CXX_VISIBILITY_PRESET hidden)

if(APPLE)
  set_target_properties(
    compressor_clap
    PROPERTIES SUFFIX ""
               BUNDLE TRUE
               BUNDLE_EXTENSION clap
               MACOSX_BUNDLE_INFO_PLIST
               ${CMAKE_CURRENT_SOURCE_DIR}/src/clap/Info.plist.in
               MACOSX_BUNDLE_GUI_IDENTIFIER tokyo.jj1bdx.tbcomp
               MACOSX_BUNDLE_BUNDLE_NAME tbcomp
               MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
               MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION})

  # ---- AUv2 wrapper ----
  # Apple's AudioUnitSDK has no CMakeLists.txt, so this only downloads
  # it. The commit is version 1.4.0, pinned because a tag can be moved.
  FetchContent_Declare(
    AudioUnitSDK
    GIT_REPOSITORY https://github.com/apple/AudioUnitSDK.git
    GIT_TAG bd98b31feff57a15989fcfab4cd86dc63382b1ac)
  FetchContent_MakeAvailable(AudioUnitSDK)
  file(GLOB AUSDK_SOURCES
       ${audiounitsdk_SOURCE_DIR}/src/AudioUnitSDK/*.cpp)
  add_library(ausdk STATIC ${AUSDK_SOURCES})
  target_include_directories(ausdk SYSTEM
                             PUBLIC ${audiounitsdk_SOURCE_DIR}/include)
  target_compile_features(ausdk PUBLIC cxx_std_23)
  set_target_properties(ausdk PROPERTIES CXX_VISIBILITY_PRESET hidden)
  target_link_libraries(
    ausdk PUBLIC "-framework AudioToolbox" "-framework CoreAudio"
                 "-framework CoreMIDI" "-framework CoreFoundation")

  # The AUv2 version is one integer, 0xMMMMmmDD (major, minor, dot).
  # src/au/Info.plist.in uses this variable.
  math(
    EXPR
    AU_VERSION_INTEGER
    "${PROJECT_VERSION_MAJOR} * 65536 + ${PROJECT_VERSION_MINOR} * 256 + ${PROJECT_VERSION_PATCH}"
  )

  # The view is Objective-C++. AppKit and CoreAudioKit are part of
  # macOS.
  enable_language(OBJCXX)
  add_library(compressor_au MODULE src/au/compressor_au.cpp
                                   src/au/view_au.mm)
  set_source_files_properties(src/au/view_au.mm
                              PROPERTIES COMPILE_OPTIONS -fobjc-arc)
  target_link_libraries(
    compressor_au PRIVATE core ausdk "-framework AppKit"
                          "-framework CoreAudioKit")
  target_compile_options(compressor_au PRIVATE -Wall -Wextra)
  target_compile_definitions(
    compressor_au PRIVATE TBCOMP_VERSION="${PROJECT_VERSION}")
  set_target_properties(
    compressor_au
    PROPERTIES OUTPUT_NAME tbcomp
               PREFIX ""
               CXX_VISIBILITY_PRESET hidden
               OBJCXX_VISIBILITY_PRESET hidden
               BUNDLE TRUE
               BUNDLE_EXTENSION component
               MACOSX_BUNDLE_INFO_PLIST
               ${CMAKE_CURRENT_SOURCE_DIR}/src/au/Info.plist.in
               MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
               MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION})

  # The signature covers Info.plist, which CMake writes when it
  # generates the build files. Link again when its sources change, so
  # that the bundle is also signed again.
  set_property(
    TARGET compressor_clap
    APPEND
    PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt
             ${CMAKE_CURRENT_SOURCE_DIR}/src/clap/Info.plist.in)
  set_property(
    TARGET compressor_au
    APPEND
    PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt
             ${CMAKE_CURRENT_SOURCE_DIR}/src/au/Info.plist.in)

  foreach(t compressor_clap compressor_au)
    add_custom_command(
      TARGET ${t}
      POST_BUILD
      COMMAND codesign -f -s - $<TARGET_BUNDLE_DIR:${t}>)
  endforeach()
endif()
