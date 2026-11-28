
# Copyright 2016-2025 Victor Smirnov
# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# available variables to be used via -D switch in command line:
# 
# MEMORIA_COMPILE_FLAGS            Additional flags for compiler
# MEMORIA_LINK_FLAGS               Additional flags for linker

cmake_minimum_required (VERSION 3.22)

option(BUILD_CORE_ONLY "Build only Core library & tools" OFF)

project (Memoria VERSION 0.1.0)

include(CMakePackageConfigHelpers)
include(GNUInstallDirs)

set(MEMORIA_TOOLS_INSTALL_DIR  tools/memoria)
set(MEMORIA_CONFIG_INSTALL_DIR share/memoria)
set(MEMORIA_INCLUDES_INSTALL_DIR ${MEMORIA_CONFIG_INSTALL_DIR})

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The whole project, including its public headers, is C++23. The gcc-dev
# preset sets 26 to try GCC 16's C++26 features (spikes/meta).
set (MEMORIA_CXX_STANDARD 23 CACHE STRING "C++ standard of the build")

set(CMAKE_CXX_STANDARD ${MEMORIA_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build." FORCE)
endif()

IF(CMAKE_BUILD_TYPE STREQUAL "Debug")
    option(USE_ASAN "Compile with Address Sanitizer ON (Default with Debug build)" OFF)
else()
    option(USE_ASAN "Compile with Address Sanitizer ON (Default with Debug build)" OFF)
ENDIF()



option(USE_TSAN "Compile with Thread Sanitizer ON" OFF)
option(USE_USAN "Compile with UB Sanitizer ON (Default with Debug build)" OFF)

option(BUILD_SANDBOX    "Build selected programs in the project's sandbox" OFF)
option(BUILD_EXAMPLES   "Build project examples" ON)
option(BUILD_BENCHMARKS "Build project benchmarks" ON)
option(BUILD_SPIKES     "Build the spikes in spikes/ (built and run as tests, label spike; they skip what lacks its packages)" ON)


option(BUILD_WITH_STATIC_BOOST     "Use static boost libraries" OFF)
option(BUILD_REUSE_CODEGEN_CONFIG  "Reuse previously generated codegen configuration (faster iteration)" OFF)

option(BUILD_COW_PROFILE        "Build CowProfile" ON)
option(BUILD_COW_LITE_PROFILE   "Build CowLiteProfile" ON)
option(BUILD_NO_COW_PROFILE     "Build NoCowProfile" ON)

option(BUILD_TESTS              "Build Unit/Functional/Integration/Randomized tests" ON)
option(BUILD_TESTS_PACKED       "Build Packed Structires tests" ON)
option(BUILD_TESTS_CONTAINERS   "Build Containers tests" ON)
option(BUILD_TESTS_DATATYPES    "Build Datatype tests" ON)
option(BUILD_TESTS_STORES       "Build Stores tests" ON)
option(BUILD_TESTS_HRPC         "Build HRPC Protocol tests" ON)


set (LIBRARY_OUTPUT_PATH ${PROJECT_BINARY_DIR}/lib)

add_definitions(-Wno-unknown-warning-option)

SET(MEMORIA_HAS_TOP_LEVEL ON)

include(cmake/MemoriaDependencies.cmake)

# The tests runner (tests/runner) links ftxui too.
if (BUILD_TESTS)
    find_package(ftxui REQUIRED)
endif()

if (BUILD_TESTS)
    find_package(Catch2 CONFIG REQUIRED)
endif()

# Writ/C++ from Logos: Memoria's documents (ADR 0062 R11), found as ADR 0063 C2 says.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/LogosWrit.cmake)


set_property (GLOBAL PROPERTY GLOBAL_SOURCES)
file(GLOB_RECURSE MAIN_INCLUDES include/*.hpp)
set_property(GLOBAL APPEND PROPERTY GLOBAL_CORE_SOURCES ${MAIN_INCLUDES})

get_property(GLOBAL_CORE_SRCS GLOBAL PROPERTY GLOBAL_CORE_SOURCES)

add_subdirectory(core)

# Datascope: introspection relations, the SQLite adapter and the datascope tool.
# With the stores, the tool is added after them (below), with the store relations.
add_subdirectory(introspect)
if (BUILD_CORE_ONLY)
  add_subdirectory(tools/datascope)
endif()

if (NOT BUILD_CORE_ONLY)

# MBT generates container sources, and CMake needs the list of generated
# files at configure time. So MBT is configured and built as a separate
# project here, before the main targets exist, and the mbt-tool target
# below keeps it up to date at build time.
include(cmake/MemoriaClang.cmake)

set(MBT_BINARY_DIR ${CMAKE_BINARY_DIR}/mbt-explicit)

# MBT is a host tool linked against libclang; it may be built by another
# compiler than the product (the gcc-dev preset builds it with clang).
set(MBT_C_COMPILER ${CMAKE_C_COMPILER} CACHE STRING "C compiler for MBT")
set(MBT_CXX_COMPILER ${CMAKE_CXX_COMPILER} CACHE STRING "C++ compiler for MBT")
set(MBT_EXECUTABLE ${MBT_BINARY_DIR}/mbt)

message(STATUS "Configuring MBT in ${MBT_BINARY_DIR}")
execute_process(COMMAND ${CMAKE_COMMAND}
    -Wno-dev
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${MBT_C_COMPILER}
    -DCMAKE_CXX_COMPILER=${MBT_CXX_COMPILER}
    "-DCMAKE_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
    "-DLogosWrit_DIR=${LogosWrit_DIR}"
    -DMEMORIA_LLVM_VERSION=${MEMORIA_LLVM_VERSION}
    -S ${CMAKE_SOURCE_DIR}/mbt
    -B ${MBT_BINARY_DIR}
    -G ${CMAKE_GENERATOR}
    COMMAND_ERROR_IS_FATAL ANY
)

message(STATUS "Building MBT")
execute_process(
    COMMAND ${CMAKE_COMMAND} --build ${MBT_BINARY_DIR}
    COMMAND_ERROR_IS_FATAL ANY
)

add_custom_target(mbt-tool
    COMMAND ${CMAKE_COMMAND} --build ${MBT_BINARY_DIR}
    BYPRODUCTS ${MBT_EXECUTABLE}
    COMMENT "Updating MBT"
    USES_TERMINAL
)

install(PROGRAMS ${MBT_EXECUTABLE} DESTINATION ${MEMORIA_TOOLS_INSTALL_DIR})

SET (MMA_CLANG_INCLUDES_DIR ${CLANG_INCLUDE_DIRS})

if (BUILD_EXTRA_CONTAINERS)
    set(BUILD_EXTRA_CONTAINERS_OPT "MEMORIA_BUILD_EXTRA_CONTAINERS")
else()
    set(BUILD_EXTRA_CONTAINERS_OPT "MEMORIA_NONE")
endif()

if (BUILD_COW_PROFILE)
    set (BUILD_COW_PROFILE_OPT "--enable")
else()
    set (BUILD_COW_PROFILE_OPT "--disable")
endif()

if (BUILD_COW_LITE_PROFILE)
    set (BUILD_COW_LITE_PROFILE_OPT "--enable")
else()
    set (BUILD_COW_LITE_PROFILE_OPT "--disable")
endif()

if (BUILD_NO_COW_PROFILE)
    set (BUILD_NO_COW_PROFILE_OPT "--enable")
else()
    set (BUILD_NO_COW_PROFILE_OPT "--disable")
endif()

# MBT parses Memoria headers, which include headers of Core's external
# dependencies (Writ/C++ for memoria/core/error.hpp among them), so it gets
# their include directories too.
set(MBT_DEPENDENCY_INCLUDES)
list(REMOVE_DUPLICATES CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
foreach(dep_target fmt::fmt Boost::headers ICU::uc Logos::writ)
  get_target_property(dep_dirs ${dep_target} INTERFACE_INCLUDE_DIRECTORIES)
  if (NOT dep_dirs)
    continue()
  endif()
  foreach(dir ${dep_dirs})
    # Passing a compiler's own system directory (/usr/include) with -I
    # reorders the search path and breaks #include_next in libstdc++.
    if (NOT dir IN_LIST CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
      list(APPEND MBT_DEPENDENCY_INCLUDES -I ${dir})
    endif()
  endforeach()
endforeach()

set(MBT_ARGS
    -I ${CMAKE_SOURCE_DIR}/app_init/include
    -I ${CMAKE_SOURCE_DIR}/core/include
    -I ${CMAKE_SOURCE_DIR}/containers-api/include
    -I ${CMAKE_SOURCE_DIR}/containers/include
    -I ${CMAKE_SOURCE_DIR}/stores/include
    -I ${CMAKE_SOURCE_DIR}/codegen/include
    ${MBT_DEPENDENCY_INCLUDES}
    --std ${MEMORIA_CXX_STANDARD}
    -D MMA_ICU_CXX_NS=icu
    -D ${BUILD_EXTRA_CONTAINERS_OPT}
    ${BUILD_COW_LITE_PROFILE_OPT} CowLiteProfile
    ${BUILD_COW_PROFILE_OPT} CowProfile
    ${BUILD_NO_COW_PROFILE_OPT} NoCowProfile
    --config codegen_memoria.hpp
    --project-output ${CMAKE_BINARY_DIR}/generated
    --components-output-base ${CMAKE_BINARY_DIR}
)

message(STATUS "MBT: collecting project information")

execute_process(
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMAND ${MBT_EXECUTABLE} --dry-run ${MBT_ARGS}
    OUTPUT_VARIABLE GENERATED_SOURCES
    COMMAND_ERROR_IS_FATAL ANY
)

message ("========================  MBT GENERATED SOURCES OUTPUT: |${GENERATED_SOURCES}|============================")


SET (GENERATED_MAIN_SOURCES)
SET (GENERATED_STORE_SOURCES)

SET (GENERATED_MAIN_BYPRODUCTS)
SET (GENERATED_STORE_BYPRODUCTS)
SET (GENERATED_OTHER_BYPRODUCTS)
SET (ACTIVE_PROFILES)

foreach(FNAME ${GENERATED_SOURCES})
  if (FNAME MATCHES "^BYPRODUCT:")
    string(SUBSTRING ${FNAME} 10 -1 FNAME_OUT)
    if (FNAME_OUT MATCHES "containers")
      list(APPEND GENERATED_MAIN_BYPRODUCTS ${FNAME_OUT})
    elseif (FNAME_OUT MATCHES "stores")
      list(APPEND GENERATED_STORE_BYPRODUCTS ${FNAME_OUT})
    else()
      list(APPEND GENERATED_OTHER_BYPRODUCTS ${FNAME_OUT})
    endif()
  endif()

  if (FNAME MATCHES "^SOURCE:")
    string(SUBSTRING ${FNAME} 7 -1 FNAME_OUT)
    list(APPEND GENERATED_CTR_SOURCES ${FNAME_OUT})

    if (FNAME_OUT MATCHES "containers")
      list(APPEND GENERATED_MAIN_SOURCES ${FNAME_OUT})
    elseif (FNAME_OUT MATCHES "stores")
      list(APPEND GENERATED_STORE_SOURCES ${FNAME_OUT})
    else()
      message(FATAL_ERROR "Unknown destination for generated source: ${FNAME_OUT}")
    endif()
  endif()

  if (FNAME MATCHES "^PROFILE:")
    string(SUBSTRING ${FNAME} 8 -1 FNAME_OUT)
    list(APPEND ACTIVE_PROFILES ${FNAME_OUT})
  endif()
endforeach()

list(FIND ACTIVE_PROFILES "CowLiteProfile" COW_LITE_PROFILE_IDX)
if (COW_LITE_PROFILE_IDX EQUAL -1)
  set(COW_LITE_PROFILE OFF)
else()
  set(COW_LITE_PROFILE ON)
  add_definitions(-DMEMORIA_COW_LITE_PROFILE)
endif()

list(FIND ACTIVE_PROFILES "CowProfile" COW_PROFILE_IDX)
if (COW_PROFILE_IDX EQUAL -1)
  set(COW_PROFILE OFF)
else()
  set(COW_PROFILE ON)
  add_definitions(-DMEMORIA_COW_PROFILE)
endif()

list(FIND ACTIVE_PROFILES "NoCowProfile" NO_COW_PROFILE_IDX)
if (NO_COW_PROFILE_IDX EQUAL -1)
  set(NO_COW_PROFILE OFF)
else()
  set(NO_COW_PROFILE ON)
  add_definitions(-DMEMORIA_NO_COW_PROFILE)
endif()

message ("ActiveProfiles:")
message ("\tCowLiteProfile: ${COW_LITE_PROFILE}")
message ("\tCowProfile: ${COW_PROFILE}")
message ("\tNoCowProfile: ${NO_COW_PROFILE}")
message ("")

# For debugging
message ("======================== MBT  MAIN SRC: |${GENERATED_MAIN_SOURCES}|============================")
message ("======================== MBT STORE SRC: |${GENERATED_STORE_SOURCES}|===========================")

message ("======================== MBT  MAIN BP: |${GENERATED_MAIN_BYPRODUCTS}|============================")
message ("======================== MBT STORE BP: |${GENERATED_STORE_BYPRODUCTS}|===========================")
message ("======================== MBT OTHER BP: |${GENERATED_OTHER_BYPRODUCTS}|===========================")

message ("======================== MBT ACTIVE PROFILES: |${ACTIVE_PROFILES} |===========================")

if (BUILD_REUSE_CODEGEN_CONFIG)
  SET(BUILD_REUSE_CODEGEN_CONFIG_OPT "--reuse-config")
endif()


# MBT parses codegen_memoria.hpp, which includes most of the headers of
# these modules, so any of them can change the generated sources. MBT
# rewrites a generated file only when its content changes.
file(GLOB_RECURSE MBT_INPUT_HEADERS CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/app_init/include/*.hpp
    ${CMAKE_SOURCE_DIR}/core/include/*.hpp
    ${CMAKE_SOURCE_DIR}/containers-api/include/*.hpp
    ${CMAKE_SOURCE_DIR}/containers/include/*.hpp
    ${CMAKE_SOURCE_DIR}/stores/include/*.hpp
    ${CMAKE_SOURCE_DIR}/codegen/include/*.hpp
)

add_custom_command(
    OUTPUT ${GENERATED_MAIN_SOURCES} ${GENERATED_STORE_SOURCES}
    BYPRODUCTS ${GENERATED_MAIN_BYPRODUCTS} ${GENERATED_STORE_BYPRODUCTS} ${GENERATED_OTHER_BYPRODUCTS}
    DEPENDS ${MBT_EXECUTABLE} ${MBT_INPUT_HEADERS}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMAND ${MBT_EXECUTABLE} ${MBT_ARGS} ${BUILD_REUSE_CODEGEN_CONFIG_OPT}
    COMMENT "MBT: generating container sources"
    USES_TERMINAL
)

add_library(DSLEngine STATIC)
add_subdirectory(dsl-engine)


add_library(Containers STATIC)
target_sources(Containers PRIVATE ${GENERATED_MAIN_SOURCES})

add_subdirectory(containers-api)
add_subdirectory(containers)

add_library(Stores STATIC)
target_sources(Stores PRIVATE ${GENERATED_STORE_SOURCES})

add_subdirectory(stores-api)
add_subdirectory(stores)

add_library(RuntimeApi STATIC)
add_library(ReactorLib STATIC)

add_subdirectory(runtimes)

add_subdirectory(app_init)

# Datascope's store relations, over the stores above, and the datascope tool.
add_subdirectory(introspect/store)
add_subdirectory(tools/datascope)

if (BUILD_SANDBOX)
  add_subdirectory(sandbox)
endif()

if (BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests/runner)
  add_subdirectory(tests/main)

  add_subdirectory(tests/reactor)
  add_subdirectory(tests/unit)

  if (BUILD_TESTS_HRPC)
    add_subdirectory(tests/hrpc)
  endif()

  if (MEMORIA_HTTP_FOUND)
    add_subdirectory(tests/http)
  endif()

  if (BUILD_SPIKES)
    add_subdirectory(spikes/http)
    add_subdirectory(spikes/meta)
  endif()
endif()

if (BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if (BUILD_BENCHMARKS)
  add_subdirectory(benchmarks)
endif()

endif(NOT BUILD_CORE_ONLY)

configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Config.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/MemoriaConfig.cmake"
  INSTALL_DESTINATION ${MEMORIA_CONFIG_INSTALL_DIR}
)

# generate the version file for the config file
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/MemoriaConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY AnyNewerVersion
)

install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/MemoriaConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/MemoriaConfigVersion.cmake"
  DESTINATION ${MEMORIA_CONFIG_INSTALL_DIR}
)

install(
  EXPORT MemoriaTargets
  NAMESPACE Memoria::
  DESTINATION ${MEMORIA_CONFIG_INSTALL_DIR}
)


