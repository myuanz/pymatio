cmake_minimum_required(VERSION 3.18...3.27 FATAL_ERROR)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)

project(pymatio_deps LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build." FORCE)
endif()

if(MSVC)
  add_compile_options(/utf-8 /wd4819)
endif()

get_filename_component(PYMATIO_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
include(${PYMATIO_ROOT_DIR}/cmake/deps.cmake)

# Install only the 4 static libraries and headers needed by libpymatio
install(
  FILES
    $<TARGET_FILE:fmt>
    $<TARGET_FILE:matio>
    $<TARGET_FILE:${HDF5_LIBRARY_NAME}>
    $<TARGET_FILE:zlibstatic>
  DESTINATION lib
  COMPONENT pymatio_deps
)

install(DIRECTORY "${fmt_SOURCE_DIR}/include/fmt" DESTINATION include COMPONENT pymatio_deps)
install(
  FILES
    "${ZLIB_SOURCE_DIR}/zlib.h"
    "${ZLIB_BINARY_DIR}/zconf.h"
  DESTINATION include
  COMPONENT pymatio_deps
)
install(
  DIRECTORY "${matio_SOURCE_DIR}/src/"
  DESTINATION include
  COMPONENT pymatio_deps
  FILES_MATCHING PATTERN "*.h"
)
install(
  DIRECTORY "${matio_BINARY_DIR}/src/"
  DESTINATION include
  COMPONENT pymatio_deps
  FILES_MATCHING PATTERN "*.h"
)
install(
  DIRECTORY "${HDF5_SOURCE_DIR}/src/"
  DESTINATION include
  COMPONENT pymatio_deps
  FILES_MATCHING PATTERN "*.h"
)
install(
  DIRECTORY "${HDF5_BINARY_DIR}/src/"
  DESTINATION include
  COMPONENT pymatio_deps
  FILES_MATCHING PATTERN "*.h"
)

file(
  GENERATE
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/pymatio_deps_manifest.cmake"
  CONTENT
"set(PYMATIO_DEP_INCLUDE_DIRS
  \"\${CMAKE_CURRENT_LIST_DIR}/include\"
  \"\${CMAKE_CURRENT_LIST_DIR}/include/H5FDsubfiling\"
)
set(PYMATIO_DEP_LIBS
  \"\${CMAKE_CURRENT_LIST_DIR}/lib/$<TARGET_FILE_NAME:fmt>\"
  \"\${CMAKE_CURRENT_LIST_DIR}/lib/$<TARGET_FILE_NAME:matio>\"
  \"\${CMAKE_CURRENT_LIST_DIR}/lib/$<TARGET_FILE_NAME:${HDF5_LIBRARY_NAME}>\"
  \"\${CMAKE_CURRENT_LIST_DIR}/lib/$<TARGET_FILE_NAME:zlibstatic>\"
)
"
)

install(
  FILES "${CMAKE_CURRENT_BINARY_DIR}/pymatio_deps_manifest.cmake"
  DESTINATION .
  COMPONENT pymatio_deps
)
