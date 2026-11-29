# Shared CPM dependency definitions for ZLIB, HDF5, and matio.
# Included either by cmake/deps/CMakeLists.txt (standalone prebuild)
# or by the root CMakeLists.txt (fallback when PYMATIO_DEPS_PREFIX is not set).

if(DEFINED ENV{CPM_SOURCE_CACHE} AND NOT "$ENV{CPM_SOURCE_CACHE}" STREQUAL "")
  set(CPM_SOURCE_CACHE "$ENV{CPM_SOURCE_CACHE}")
elseif(EXISTS "/host/home/myuan/.cache/CPM/")
  set(CPM_SOURCE_CACHE "/host/home/myuan/.cache/CPM/")
else()
  set(CPM_SOURCE_CACHE "${CMAKE_BINARY_DIR}/cpm-cache")
endif()

message(STATUS "CPM_SOURCE_CACHE: ${CPM_SOURCE_CACHE}")

include(${PYMATIO_ROOT_DIR}/cmake/CPM.cmake)

CPMAddPackage(
  NAME ZLIB
  GITHUB_REPOSITORY zlib-ng/zlib-ng
  GIT_TAG 2.3.3
  OPTIONS
    "ZLIB_COMPAT ON"
    "ZLIB_ENABLE_TESTS OFF"
    "ZLIBNG_ENABLE_TESTS OFF"
    "WITH_GTEST OFF"
    "BUILD_SHARED_LIBS OFF"
)

if(ZLIB_ADDED)
  # zlib-ng with BUILD_SHARED_LIBS=OFF builds the static library as target "zlib"
  # and defines "zlibstatic" as an ALIAS to it.
  get_target_property(_zlibstatic_aliased zlibstatic ALIASED_TARGET)
  if(_zlibstatic_aliased)
    set(PYMATIO_ZLIB_TARGET "${_zlibstatic_aliased}")
  else()
    set(PYMATIO_ZLIB_TARGET zlibstatic)
  endif()
  set_target_properties(${PYMATIO_ZLIB_TARGET} PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_include_directories(${PYMATIO_ZLIB_TARGET} PUBLIC
    $<BUILD_INTERFACE:${ZLIB_BINARY_DIR}>
    $<BUILD_INTERFACE:${ZLIB_SOURCE_DIR}>
  )
  if(NOT TARGET zlib-static)
    add_library(zlib-static ALIAS ${PYMATIO_ZLIB_TARGET})
  endif()
endif()

set(HDF5_VERSION_STRING "1.14.5")

set(ZLIB_FOUND ON CACHE BOOL "Found zlib" FORCE)
set(ZLIB_INCLUDE_DIRS "${ZLIB_BINARY_DIR};${ZLIB_SOURCE_DIR}" CACHE STRING "Zlib include dirs" FORCE)
set(ZLIB_LIBRARIES "${PYMATIO_ZLIB_TARGET}" CACHE STRING "Zlib libraries" FORCE)
set(ZLIB_LIBRARY "${PYMATIO_ZLIB_TARGET}" CACHE STRING "Zlib library" FORCE)
set(ZLIB_INCLUDE_DIR "${ZLIB_BINARY_DIR}" CACHE STRING "Zlib include dir" FORCE)

set(CMAKE_FIND_PACKAGE_PREFER_CONFIG OFF)

# Disable HDF5 2.0 C99 _Complex conversion tables (~400 KiB on GCC); matio uses its
# own split-complex representation and does not need HDF5 C99 complex types.
set(H5_HAVE_COMPLEX_H 0 CACHE INTERNAL "Disable C99 complex in HDF5")

CPMAddPackage(
  NAME HDF5
  GITHUB_REPOSITORY HDFGroup/hdf5
  GIT_TAG 2.0.0
  OPTIONS
    "HDF5_ENABLE_ZLIB_SUPPORT ON"
    "HDF5_BUILD_TOOLS OFF"
    "HDF5_BUILD_EXAMPLES OFF"
    "HDF5_BUILD_HL_LIB OFF"
    "HDF5_BUILD_CPP_LIB OFF"
    "BUILD_TESTING OFF"
    "HDF5_ENABLE_SZIP_ENCODING OFF"
    "HDF5_ENABLE_SZIP_SUPPORT OFF"
    "HDF5_ENABLE_DEPRECATED_SYMBOLS OFF"
    "HDF5_ENABLE_NONSTANDARD_FEATURE_FLOAT16 OFF"

    # Enable built-in filters without plugin support
    "HDF5_ENABLE_FILTER_DEFLATE ON"
    "HDF5_USE_FILTER_DEFLATE ON"
    "HDF5_ENABLE_PLUGIN_SUPPORT OFF"

    # Force zlib detection
    "CMAKE_FIND_PACKAGE_PREFER_CONFIG OFF"
    "ZLIB_FOUND ON"
    "ZLIB_INCLUDE_DIRS ${ZLIB_BINARY_DIR};${ZLIB_SOURCE_DIR}"
    "H5_ZLIB_INCLUDE_DIRS ${ZLIB_BINARY_DIR};${ZLIB_SOURCE_DIR}"
    "ZLIB_LIBRARIES ${PYMATIO_ZLIB_TARGET}"
    "ZLIB_LIBRARY ${PYMATIO_ZLIB_TARGET}"
    "ZLIB_INCLUDE_DIR ${ZLIB_BINARY_DIR}"
    "H5_ZLIB_HEADER zlib.h"
    "HDF5_USE_ZLIB_STATIC ON"

    "HDF5_EXTERNALLY_CONFIGURED ON"
    "HDF5_BUILD_STATIC_LIBS ON"
    "HDF5_BUILD_SHARED_LIBS OFF"
    "CMAKE_POSITION_INDEPENDENT_CODE ON"
)

if(HDF5_ADDED)
  add_dependencies(hdf5-static ${PYMATIO_ZLIB_TARGET})
  if(TARGET hdf5-static)
    set_target_properties(hdf5-static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(hdf5-static PRIVATE zlib-static)
    target_link_directories(hdf5-static INTERFACE ${HDF5_BINARY_DIR}/src)
  endif()
  set(HDF5_LIBRARY_NAME hdf5-static)
endif()

CPMAddPackage(
  NAME matio
  GITHUB_REPOSITORY tbeu/matio
  GIT_TAG v1.5.29
  OPTIONS
    "MATIO_WITH_HDF5 ON"
    "MATIO_WITH_ZLIB ON"
    "MATIO_MAT73 ON"
    "MATIO_DEFAULT_FILE_VERSION 5"
    "HDF5_VERSION ${HDF5_VERSION_STRING}"
    "HDF5_USE_STATIC_LIBRARIES ON"
    "MATIO_SHARED OFF"
    "MATIO_BUILD_TESTING OFF"
    "CMAKE_POSITION_INDEPENDENT_CODE ON"
)

if(matio_ADDED)
  set_target_properties(matio PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(matio PUBLIC ${HDF5_LIBRARY_NAME} zlib-static)
endif()

# Enable function/data section splitting and hidden visibility on static deps
# so the final Python extension linker can dead-strip unused code and avoid
# exporting internal symbols. Keep zlib and matio at full -O3 / /O2 speed
# (where compression and parsing hot loops live), while optimizing the large
# HDF5 control-plane library for size (-Os / /O1).
foreach(_pymatio_dep_target IN ITEMS ${PYMATIO_ZLIB_TARGET} ${HDF5_LIBRARY_NAME} matio)
  if(TARGET ${_pymatio_dep_target})
    if(MSVC)
      target_compile_options(${_pymatio_dep_target} PRIVATE /Gy /Gw)
    else()
      target_compile_options(${_pymatio_dep_target} PRIVATE
        -ffunction-sections
        -fdata-sections
        -fvisibility=hidden
      )
    endif()
  endif()
endforeach()

if(TARGET ${HDF5_LIBRARY_NAME})
  if(MSVC)
    target_compile_options(${HDF5_LIBRARY_NAME} PRIVATE /O1)
  else()
    target_compile_options(${HDF5_LIBRARY_NAME} PRIVATE -Os)
  endif()
endif()
