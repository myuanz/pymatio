cmake_minimum_required(VERSION 3.18...3.27 FATAL_ERROR)
# 设置默认构建类型为静态库
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)

# <utils>

macro(get_all_targets_recursive targets dir)
  get_property(subdirectories DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
  foreach(subdir ${subdirectories})
    get_all_targets_recursive(${targets} ${subdir})
  endforeach()

  get_property(current_targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
  list(APPEND ${targets} ${current_targets})
endmacro()

function(print_all_targets)
  set(targets)
  get_all_targets_recursive(targets ${CMAKE_CURRENT_SOURCE_DIR})
  message("All targets: ${targets}")
endfunction()


function(print_target_properties TARGET_NAME)
  if(NOT TARGET ${TARGET_NAME})
    message(STATUS "目标 '${TARGET_NAME}' 不存在")
    return()
  endif()

  message(STATUS "目标 '${TARGET_NAME}' 的属性:")

  # 获取目标类型
  get_property(TARGET_TYPE TARGET ${TARGET_NAME} PROPERTY TYPE)
  message(STATUS "  类型: ${TARGET_TYPE}")

  # 获取源文件
  get_property(TARGET_SOURCES TARGET ${TARGET_NAME} PROPERTY SOURCES)
  message(STATUS "  源文件: ${TARGET_SOURCES}")

  # 获取包含目录
  get_property(TARGET_INCLUDE_DIRS TARGET ${TARGET_NAME} PROPERTY INCLUDE_DIRECTORIES)
  message(STATUS "  包含目录: ${TARGET_INCLUDE_DIRS}")

  # 获取链接库
  get_property(TARGET_LINK_LIBRARIES TARGET ${TARGET_NAME} PROPERTY LINK_LIBRARIES)
  message(STATUS "  链接库: ${TARGET_LINK_LIBRARIES}")

  # 获取编译定义
  get_property(TARGET_COMPILE_DEFINITIONS TARGET ${TARGET_NAME} PROPERTY COMPILE_DEFINITIONS)
  message(STATUS "  编译定义: ${TARGET_COMPILE_DEFINITIONS}")

  # 获取编译选项
  get_property(TARGET_COMPILE_OPTIONS TARGET ${TARGET_NAME} PROPERTY COMPILE_OPTIONS)
  message(STATUS "  编译选项: ${TARGET_COMPILE_OPTIONS}")

  # 获取链接选项
  get_property(TARGET_LINK_OPTIONS TARGET ${TARGET_NAME} PROPERTY LINK_OPTIONS)
  message(STATUS "  链接选项: ${TARGET_LINK_OPTIONS}")

  # 如果是库，获取输出名称
  if(TARGET_TYPE STREQUAL "STATIC_LIBRARY" OR TARGET_TYPE STREQUAL "SHARED_LIBRARY")
    get_property(TARGET_OUTPUT_NAME TARGET ${TARGET_NAME} PROPERTY OUTPUT_NAME)
    message(STATUS "  输出名称: ${TARGET_OUTPUT_NAME}")
  endif()

  # 获取自定义属性（如果有的话）
  get_property(TARGET_CUSTOM_PROPERTIES TARGET ${TARGET_NAME} PROPERTY CUSTOM_PROPERTIES)
  if(TARGET_CUSTOM_PROPERTIES)
    message(STATUS "  自定义属性: ${TARGET_CUSTOM_PROPERTIES}")
  endif()
endfunction()
# </utils>

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(libpymatio LANGUAGES CXX)

# <setup nanobind>-----------------------------
set(DEV_MODULE Development)
# When configuring directly (not via scikit-build-core), CMake on Windows
# tends to prefer registry/system Python over an activated venv. If a venv is
# active, bias FindPython to use it.
if(DEFINED ENV{VIRTUAL_ENV})
  set(Python_FIND_VIRTUALENV FIRST)
  set(Python_FIND_REGISTRY NEVER)
  if(NOT DEFINED Python_ROOT_DIR)
    set(Python_ROOT_DIR "$ENV{VIRTUAL_ENV}")
  endif()
endif()
find_package(Python 
  REQUIRED COMPONENTS Interpreter Development.Module
  OPTIONAL_COMPONENTS Development.SABIModule)

if(Python_FOUND)
  if(WIN32)
    set(Python_LIBRARY ${Python_INCLUDE_DIRS}/../libs)
    set(Python_LIBRARIES ${Python_LIBRARY}/python${Python_VERSION_MAJOR}${Python_VERSION_MINOR}.lib)
    link_directories(${Python_LIBRARY})
  endif()

  message(STATUS "Python_EXECUTABLE: ${Python_EXECUTABLE}")
  message(STATUS "Python_LIBRARY: ${Python_LIBRARY}")
  message(STATUS "Python_LIBRARIES: ${Python_LIBRARIES}")
  message(STATUS "Python_INCLUDE_DIRS: ${Python_INCLUDE_DIRS}")

  execute_process(
    COMMAND "${Python_EXECUTABLE}" -c "import sys; f=getattr(sys, '_is_gil_enabled', None); print('1' if (callable(f) and not f()) else '0')"
    OUTPUT_VARIABLE PYMATIO_PY_FREE_THREADED
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
  message(STATUS "PYMATIO_PY_FREE_THREADED: ${PYMATIO_PY_FREE_THREADED}")

  if(DEFINED ENV{VIRTUAL_ENV})
    file(TO_CMAKE_PATH "$ENV{VIRTUAL_ENV}" _venv_root)
    file(TO_CMAKE_PATH "${Python_EXECUTABLE}" _python_executable_norm)
    string(FIND "${_python_executable_norm}" "${_venv_root}" _venv_idx)
    if(_venv_idx EQUAL -1)
      if(WIN32)
        set(_venv_python_hint "${_venv_root}/Scripts/python.exe")
      else()
        set(_venv_python_hint "${_venv_root}/bin/python")
      endif()
      message(WARNING "An active virtual environment was detected (${_venv_root}), but CMake resolved Python_EXECUTABLE to '${Python_EXECUTABLE}'. If you reused an existing build directory, delete CMakeCache.txt or reconfigure with -DPython_EXECUTABLE='${_venv_python_hint}'.")
    endif()
  endif()
  
endif()
message("CMAKE_BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build." FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

execute_process(
  COMMAND "${Python_EXECUTABLE}" -m nanobind --cmake_dir
  OUTPUT_STRIP_TRAILING_WHITESPACE OUTPUT_VARIABLE nanobind_ROOT)
find_package(nanobind CONFIG REQUIRED)

# </setup nanobind>-----------------------------

if(MSVC)
  add_compile_options(/utf-8 /wd4819)
endif()

if (NOT SKBUILD)
  message(WARNING "\
  This CMake file is meant to be executed using 'scikit-build-core'.
  Running it directly will almost certainly not produce the desired
  result. If you are a user trying to install this package, use the
  command below, which will install all necessary build dependencies,
  compile the package in an isolated environment, and then install it.
  =====================================================================
   $ pip install .
  =====================================================================
  If you are a software developer, and this is your own package, then
  it is usually much more efficient to install the build dependencies
  in your environment once and use the following command that avoids
  a costly creation of a new virtual environment at every compilation:
  =====================================================================
   $ pip install nanobind scikit-build-core[pyproject]
   $ pip install --no-build-isolation -ve .
  =====================================================================
  You may optionally add -Ceditable.rebuild=true to auto-rebuild when
  the package is imported. Otherwise, you need to rerun the above
  after editing C++ files.")
endif()

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)
link_directories(build)

set(PYMATIO_NANOBIND_FLAGS STABLE_ABI NB_STATIC)
if(PYMATIO_PY_FREE_THREADED STREQUAL "1")
  list(APPEND PYMATIO_NANOBIND_FLAGS FREE_THREADED)
endif()
nanobind_add_module(libpymatio ${PYMATIO_NANOBIND_FLAGS} src/pymatio.cpp src/savemat.cpp src/lazy_hdf5.cpp)
nanobind_add_stub(
  libpymatio-stub
  MODULE libpymatio
  OUTPUT libpymatio.pyi
  PYTHON_PATH $<TARGET_FILE_DIR:libpymatio>
  DEPENDS libpymatio
)

# <include CPM and packages or prebuilt deps>-----------------------------
if(NOT DEFINED PYMATIO_DEPS_PREFIX OR "${PYMATIO_DEPS_PREFIX}" STREQUAL "")
  if(DEFINED ENV{PYMATIO_DEPS_PREFIX} AND NOT "$ENV{PYMATIO_DEPS_PREFIX}" STREQUAL "")
    set(PYMATIO_DEPS_PREFIX "$ENV{PYMATIO_DEPS_PREFIX}")
  endif()
endif()

if(DEFINED PYMATIO_DEPS_PREFIX AND EXISTS "${PYMATIO_DEPS_PREFIX}/pymatio_deps_manifest.cmake")
  message(STATUS "Using prebuilt pymatio dependencies from: ${PYMATIO_DEPS_PREFIX}")
  include("${PYMATIO_DEPS_PREFIX}/pymatio_deps_manifest.cmake")
  target_include_directories(libpymatio PRIVATE ${PYMATIO_DEP_INCLUDE_DIRS})
  target_link_libraries(libpymatio PRIVATE ${PYMATIO_DEP_LIBS})
  if(WIN32)
    target_link_libraries(libpymatio PRIVATE shlwapi)
  else()
    find_package(Threads REQUIRED)
    target_link_libraries(libpymatio PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)
  endif()
else()
  set(PYMATIO_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/deps.cmake)
  target_link_libraries(libpymatio PRIVATE
    zlib-static
    ${HDF5_LIBRARY_NAME}
    matio
  )
endif()
# </include CPM and packages or prebuilt deps>-----------------------------

set_target_properties(libpymatio PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MSVC)
  target_link_options(libpymatio PRIVATE /OPT:REF /OPT:ICF)
elseif(NOT APPLE)
  target_link_options(libpymatio PRIVATE -Wl,--gc-sections -Wl,--exclude-libs,ALL)
endif()

print_target_properties(libpymatio)

# set_target_properties(libpymatio PROPERTIES LINK_FLAGS "-static-libgcc -static-libstdc++")

# 只安装 Python 模块
install(TARGETS libpymatio LIBRARY DESTINATION pymatio)

# 明确不安装其他文件
install(CODE "
  file(REMOVE_RECURSE \${CMAKE_INSTALL_PREFIX}/include)
  file(REMOVE_RECURSE \${CMAKE_INSTALL_PREFIX}/lib)
  file(REMOVE_RECURSE \${CMAKE_INSTALL_PREFIX}/bin)
")

install(
  FILES 
    ${CMAKE_CURRENT_BINARY_DIR}/libpymatio.pyi
    ${CMAKE_CURRENT_SOURCE_DIR}/pymatio/py.typed
  DESTINATION pymatio
)
