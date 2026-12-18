# libdelineatecl: Delineate-Anything field delineation with OpenCL (through
# libyolocl), and the delineatecl command.
# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(delineatecl VERSION 0.2.0 LANGUAGES C)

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

set(DELINEATECL_SOURCES
  src/options.c src/util.c src/cvport.c src/input.c src/detect.c
  src/region.c src/vector.c src/simplify.c src/run.c src/context.c)
# OpenCV's resize rounds separate multiplies and adds: keep them unfused.
set_source_files_properties(src/cvport.c PROPERTIES
  COMPILE_OPTIONS "-ffp-contract=off")

function(delineatecl_setup target)
  target_include_directories(${target}
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
           $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE src)
  target_compile_definitions(${target} PRIVATE _GNU_SOURCE)
  target_compile_options(${target} PRIVATE -Wall -Wextra
                         -Wno-unused-parameter -Wno-sign-compare)
  target_link_libraries(${target} PRIVATE PkgConfig::YOLOCL GDAL::GDAL
                        Threads::Threads m)
  if(OpenMP_C_FOUND)
    target_link_libraries(${target} PRIVATE OpenMP::OpenMP_C)
  endif()
endfunction()

add_library(delineatecl SHARED ${DELINEATECL_SOURCES})
delineatecl_setup(delineatecl)
# Only the delineatecl_* API is exported.
target_compile_definitions(delineatecl PRIVATE DELINEATECL_BUILDING)
set_target_properties(delineatecl PROPERTIES
  VERSION ${PROJECT_VERSION} SOVERSION ${SOVERSION}
  C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_link_options(delineatecl PRIVATE "LINKER:--as-needed"
                    "LINKER:--no-undefined")

add_executable(delineatecl-cli cli/delineatecl.c cli/selftest.c)
target_link_libraries(delineatecl-cli PRIVATE delineatecl GDAL::GDAL m)
target_compile_definitions(delineatecl-cli PRIVATE _GNU_SOURCE
  DELINEATECL_SELFTEST_DIR="${CMAKE_INSTALL_FULL_DATADIR}/delineatecl/selftest")
target_compile_options(delineatecl-cli PRIVATE -Wall -Wextra
                       -Wno-unused-parameter)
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

include(CMakePackageConfigHelpers)
configure_package_config_file(cmake/delineateclConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/delineateclConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/delineatecl)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/delineateclConfigVersion.cmake
  COMPATIBILITY SameMinorVersion)

install(TARGETS delineatecl EXPORT delineateclTargets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT delineateclTargets NAMESPACE delineatecl::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/delineatecl)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/delineateclConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/delineateclConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/delineatecl)
install(TARGETS delineatecl-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES include/delineatecl.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/delineatecl.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
install(PROGRAMS tools/delineatecl-fetch DESTINATION ${CMAKE_INSTALL_BINDIR})
option(DELINEATECL_INSTALL_MANPAGES
  "Install the man pages (Debian installs them with dh_installman)" ON)
if(DELINEATECL_INSTALL_MANPAGES)
  install(FILES doc/delineatecl.1 doc/delineatecl-fetch.1
          DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
  install(FILES doc/libdelineatecl.3
          DESTINATION ${CMAKE_INSTALL_MANDIR}/man3)
endif()
install(DIRECTORY DESTINATION ${CMAKE_INSTALL_DATADIR}/delineatecl/models)
install(FILES data/selftest/tile.tif data/selftest/expected-small.gpkg
              data/selftest/expected-large.gpkg
              data/selftest/expected-large_v2.gpkg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/delineatecl/selftest)

if(DELINEATECL_BUILD_TESTS)
  # A static copy with every symbol, for the helpers that call internals.
  add_library(delineatecl_internal STATIC EXCLUDE_FROM_ALL
              ${DELINEATECL_SOURCES})
  delineatecl_setup(delineatecl_internal)
  # Detection of one tile, for tests/detect_test.py.
  add_executable(tile_dump tests/tile_dump.c)
  target_include_directories(tile_dump PRIVATE src)
  target_link_libraries(tile_dump PRIVATE delineatecl_internal
                        PkgConfig::YOLOCL GDAL::GDAL Threads::Threads m)
  if(OpenMP_C_FOUND)
    target_link_libraries(tile_dump PRIVATE OpenMP::OpenMP_C)
  endif()
  target_compile_definitions(tile_dump PRIVATE _GNU_SOURCE)
  # The public API alone, as a C program sees it.
  add_executable(api_test tests/api_test.c)
  target_link_libraries(api_test PRIVATE delineatecl GDAL::GDAL
                        Threads::Threads m)
  target_compile_options(api_test PRIVATE -Wall -Wextra)
  enable_testing()
  add_test(NAME api COMMAND api_test
           ${CMAKE_CURRENT_SOURCE_DIR}/data/selftest)
endif()
