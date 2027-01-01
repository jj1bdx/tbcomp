# Copyright (c) 2027 Kenji Rikitake
#
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.21)
set(CMAKE_OSX_DEPLOYMENT_TARGET
    "11.0"
    CACHE STRING "Minimum macOS version")
# Both plugins get their version from here. Also change the number in
# README.md. Write all three numbers, and keep the second and the third
# at 255 or less (see AU_VERSION_INTEGER).
project(
  tbcomp
  VERSION 0.3.1
  LANGUAGES C CXX)
include(FetchContent)
enable_testing()

set(CMAKE_CXX_EXTENSIONS OFF)

# ---- Sanitizers ----
# They apply to all targets, because a test and the plugin that it loads
# must both use the same one. The reports, and the suppression in
# tests/tsan.supp, need the function names from -g.
set(TBCOMP_SANITIZE
    ""
    CACHE STRING "Sanitizer for all targets: empty, address, or thread")
set_property(CACHE TBCOMP_SANITIZE PROPERTY STRINGS "" address thread)
if(TBCOMP_SANITIZE STREQUAL "address")
  add_compile_options(-g -fsanitize=address,undefined
                      -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
elseif(TBCOMP_SANITIZE STREQUAL "thread")
  add_compile_options(-g -fsanitize=thread)
  add_link_options(-fsanitize=thread)
elseif(TBCOMP_SANITIZE)
  message(
    FATAL_ERROR
      "TBCOMP_SANITIZE is \"${TBCOMP_SANITIZE}\", but must be address or thread"
  )
endif()

# ---- Core: headers only, no dependencies ----
add_library(core INTERFACE)
target_include_directories(core INTERFACE src/core)
target_compile_features(core INTERFACE cxx_std_23)

add_executable(test_core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE core)
target_compile_options(test_core PRIVATE -Wall -Wextra)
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

# ---- Tests of the plugins ----
# Each test loads the plugin from the build directory and acts as its
# host.
add_executable(test_clap tests/test_clap.cpp)
target_link_libraries(test_clap PRIVATE clap ${CMAKE_DL_LIBS})
target_compile_features(test_clap PRIVATE cxx_std_23)
target_compile_options(test_clap PRIVATE -Wall -Wextra)
add_dependencies(test_clap compressor_clap)
add_test(NAME clap COMMAND test_clap $<TARGET_FILE:compressor_clap>
                           ${PROJECT_VERSION})

if(APPLE)
  foreach(t test_au test_view)
    add_executable(${t} tests/${t}.mm)
    target_compile_features(${t} PRIVATE cxx_std_23)
    target_compile_options(${t} PRIVATE -Wall -Wextra -fobjc-arc)
    target_link_libraries(${t} PRIVATE "-framework AudioToolbox"
                                       "-framework Foundation")
    add_dependencies(${t} compressor_au)
  endforeach()
  target_link_libraries(test_view PRIVATE "-framework Cocoa"
                                          "-framework CoreAudioKit")
  add_test(NAME au
           COMMAND test_au $<TARGET_BUNDLE_DIR:compressor_au>
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/state-0.1.0.plist)
  # Needs a login session with a screen, but shows no window.
  add_test(NAME view
           COMMAND test_view $<TARGET_BUNDLE_DIR:compressor_au>
                   ${PROJECT_VERSION})
  if(TBCOMP_SANITIZE STREQUAL "thread")
    set_tests_properties(
      au view
      PROPERTIES
        ENVIRONMENT
        "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp"
    )
  endif()
endif()

# clap-validator is a separate program, so this runs only if it is
# installed. It cannot load a plugin that was built with a sanitizer.
find_program(CLAP_VALIDATOR clap-validator)
if(CLAP_VALIDATOR AND NOT TBCOMP_SANITIZE)
  if(APPLE)
    set(CLAP_PATH $<TARGET_BUNDLE_DIR:compressor_clap>)
  else()
    set(CLAP_PATH $<TARGET_FILE:compressor_clap>)
  endif()
  add_test(NAME clap-validator COMMAND ${CLAP_VALIDATOR} validate
                                       ${CLAP_PATH})
endif()
