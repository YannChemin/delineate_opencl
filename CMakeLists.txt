# libdelineatecl: Delineate-Anything field delineation with OpenCL (through
# libyolocl), and the delineatecl command.
# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(delineatecl VERSION 0.1.0 LANGUAGES C)

include(GNUInstallDirs)
set(SOVERSION 0)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(GDAL REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenMP COMPONENTS C)
find_package(PkgConfig REQUIRED)
pkg_check_modules(YOLOCL REQUIRED IMPORTED_TARGET yolocl>=0.1.0)
option(DELINEATECL_BUILD_TESTS "Build the test helpers" ON)

add_library(delineatecl SHARED
  src/options.c src/util.c src/cvport.c src/input.c src/detect.c
  src/region.c src/vector.c src/simplify.c src/run.c)
target_include_directories(delineatecl
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE src)
target_compile_definitions(delineatecl PRIVATE _GNU_SOURCE)
target_compile_options(delineatecl PRIVATE -Wall -Wextra -Wno-unused-parameter
                       -Wno-sign-compare)
# OpenCV's resize rounds separate multiplies and adds: keep them unfused.
set_source_files_properties(src/cvport.c PROPERTIES
  COMPILE_OPTIONS "-ffp-contract=off")
target_link_libraries(delineatecl PRIVATE PkgConfig::YOLOCL GDAL::GDAL
                      Threads::Threads m)
if(OpenMP_C_FOUND)
  target_link_libraries(delineatecl PRIVATE OpenMP::OpenMP_C)
endif()
set_target_properties(delineatecl PROPERTIES
  VERSION ${PROJECT_VERSION} SOVERSION ${SOVERSION})

add_executable(delineatecl-cli cli/delineatecl.c)
target_link_libraries(delineatecl-cli PRIVATE delineatecl PkgConfig::YOLOCL)
target_compile_definitions(delineatecl-cli PRIVATE _GNU_SOURCE)
set_target_properties(delineatecl-cli PROPERTIES OUTPUT_NAME delineatecl)

if(DELINEATECL_BUILD_TESTS)
  # cvport.c alone, for tests/cvport_test.py (compared with cv2).
  add_library(cvport_test SHARED src/cvport.c)
  set_target_properties(cvport_test PROPERTIES OUTPUT_NAME cvport)
  set_source_files_properties(src/cvport.c TARGET_DIRECTORY cvport_test
    PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
  target_link_libraries(cvport_test PRIVATE m)
endif()

configure_file(delineatecl.pc.in delineatecl.pc @ONLY)

install(TARGETS delineatecl LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(TARGETS delineatecl-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES include/delineatecl.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/delineatecl.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
install(PROGRAMS tools/delineatecl-fetch DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES doc/delineatecl.1 doc/delineatecl-fetch.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1 OPTIONAL)
install(DIRECTORY DESTINATION ${CMAKE_INSTALL_DATADIR}/delineatecl/models)

if(DELINEATECL_BUILD_TESTS)
  # Detection of one tile, for tests/detect_test.py.
  add_executable(tile_dump tests/tile_dump.c)
  target_include_directories(tile_dump PRIVATE src)
  target_link_libraries(tile_dump PRIVATE delineatecl GDAL::GDAL)
  target_compile_definitions(tile_dump PRIVATE _GNU_SOURCE)
endif()
