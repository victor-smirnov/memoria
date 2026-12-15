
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

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/MemoriaToolchain.cmake)

project (Memoria VERSION 0.1.0)

# The SQL engine's C API is a shared library holding the engine's static
# libraries (docs/sql-capi-design.md, F1): everything is position-independent.
# Without semantic interposition, calls inside a library stay direct and
# inlinable; executables link the same objects.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  add_compile_options(-fno-semantic-interposition)
endif()

include(CMakePackageConfigHelpers)
include(GNUInstallDirs)

set(MEMORIA_TOOLS_INSTALL_DIR  tools/memoria)
set(MEMORIA_CONFIG_INSTALL_DIR share/memoria)
set(MEMORIA_INCLUDES_INSTALL_DIR ${MEMORIA_CONFIG_INSTALL_DIR})

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The presets build with -std=c++26 (GCC 16.2 with static reflection); the
# public headers of Core stay valid C++23.
set (MEMORIA_CXX_STANDARD 23 CACHE STRING "C++ standard of the build")

set(CMAKE_CXX_STANDARD ${MEMORIA_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# C++26 static reflection (P2996), GCC 16 only. The profiles, the container
# factory, the registry and MBT need it; only BUILD_CORE_ONLY builds without it.
option(MEMORIA_REFLECTION "Compile C++ with -freflection (needs GCC 16 and MEMORIA_CXX_STANDARD 26)" OFF)
if (MEMORIA_REFLECTION)
  if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "MEMORIA_REFLECTION needs GCC 16 or later; the C++ compiler is "
      "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} (${CMAKE_CXX_COMPILER})")
  endif()
  if (MEMORIA_CXX_STANDARD LESS 26)
    message(FATAL_ERROR "MEMORIA_REFLECTION needs MEMORIA_CXX_STANDARD 26, it is ${MEMORIA_CXX_STANDARD}")
  endif()
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-freflection>)
endif()

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build." FORCE)
endif()

IF(CMAKE_BUILD_TYPE STREQUAL "Debug")
    option(USE_ASAN "Compile with Address Sanitizer ON (Default with Debug build)" OFF)
else()
    option(USE_ASAN "Compile with Address Sanitizer ON (Default with Debug build)" OFF)
ENDIF()



# Checks of packed blocks (containers/.../packed/tools/packed_checks.hpp):
# addresses into zones used after the zones shifted, shifts while a view is
# borrowed. On in every build but Release.
if (CMAKE_BUILD_TYPE STREQUAL "Release")
    option(MEMORIA_PKD_CHECKS "Check packed blocks for stale addresses and borrowed views" OFF)
else()
    option(MEMORIA_PKD_CHECKS "Check packed blocks for stale addresses and borrowed views" ON)
endif()
if (MEMORIA_PKD_CHECKS)
    add_compile_definitions(MEMORIA_PKD_CHECKS)
endif()

option(USE_TSAN "Compile with Thread Sanitizer ON" OFF)
option(USE_USAN "Compile with UB Sanitizer ON (Default with Debug build)" OFF)

option(BUILD_SANDBOX    "Build selected programs in the project's sandbox" OFF)
option(BUILD_EXAMPLES   "Build project examples" ON)
option(BUILD_BENCHMARKS "Build project benchmarks" ON)
option(BUILD_SPIKES     "Build the spikes in spikes/ (built and run as tests, label spike; they skip what lacks its packages)" ON)


option(BUILD_WITH_STATIC_BOOST     "Use static boost libraries" OFF)

# Every profile of the profile registry (containers-api/include/memoria/
# profiles/all.hpp) is built unless it is named here. The list goes to MBT
# (--disable) and to C++ (memoria/generator/profile_switches.hpp, which
# memoria/generator/enabled.hpp checks against the registry).
set(MEMORIA_DISABLED_PROFILES "" CACHE STRING
    "Profiles not to build, by name (CowProfile;CowLiteProfile;NoCowProfile); all are built by default")
foreach(old_option BUILD_COW_PROFILE BUILD_COW_LITE_PROFILE BUILD_NO_COW_PROFILE)
  if (DEFINED CACHE{${old_option}})
    if (NOT ${old_option})
      message(FATAL_ERROR "${old_option} is gone; name the profile in MEMORIA_DISABLED_PROFILES instead")
    endif()
    unset(${old_option} CACHE)
  endif()
endforeach()

option(BUILD_TESTS              "Build Unit/Functional/Integration/Randomized tests" ON)
option(BUILD_TESTS_PACKED       "Build Packed Structires tests" ON)
option(BUILD_TESTS_CONTAINERS   "Build Containers tests" ON)
option(BUILD_TESTS_DATATYPES    "Build Datatype tests" ON)
option(BUILD_TESTS_STORES       "Build Stores tests" ON)
option(BUILD_TESTS_HRPC         "Build HRPC Protocol tests" ON)


set (LIBRARY_OUTPUT_PATH ${PROJECT_BINARY_DIR}/lib)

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
add_subdirectory(tools/kb)
if (BUILD_CORE_ONLY)
  add_subdirectory(tools/datascope)
endif()

if (NOT BUILD_CORE_ONLY)

# MBT, the generator (mbt/main.cpp), reads the container registry
# (memoria/generator/registry.hpp) by C++26 reflection when it is compiled,
# and writes the instantiation files and a CMake list of them when it runs.
# CMake needs the list at configure time, so MBT is configured, built and
# run here, before the main targets exist. It is built by the product's
# compiler (GCC 16 with -freflection), from the same headers.
if (NOT MEMORIA_REFLECTION)
  message(FATAL_ERROR "MBT reads the container registry by reflection; configure with MEMORIA_REFLECTION ON (GCC 16)")
endif()

set(MBT_BINARY_DIR ${CMAKE_BINARY_DIR}/mbt-explicit)
set(MBT_EXECUTABLE ${MBT_BINARY_DIR}/mbt)
set(MBT_LIST ${CMAKE_BINARY_DIR}/generated/instances.cmake)

message(STATUS "Configuring MBT in ${MBT_BINARY_DIR}")
execute_process(COMMAND ${CMAKE_COMMAND}
    -Wno-dev
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
    "-DMEMORIA_GCC_ROOT=${MEMORIA_GCC_ROOT}"
    "-DCMAKE_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
    "-DLogosWrit_DIR=${LogosWrit_DIR}"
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

# The profile switches, for MBT and for C++.
set(MEMORIA_GENERATED_INCLUDE_DIR ${CMAKE_BINARY_DIR}/generated/include)
list(LENGTH MEMORIA_DISABLED_PROFILES MEMORIA_DISABLED_PROFILES_COUNT)
set(MEMORIA_DISABLED_PROFILES_CXX "")
set(MBT_PROFILE_ARGS)
foreach(p IN LISTS MEMORIA_DISABLED_PROFILES)
  string(APPEND MEMORIA_DISABLED_PROFILES_CXX "\"${p}\", ")
  list(APPEND MBT_PROFILE_ARGS --disable ${p})
endforeach()
configure_file(${CMAKE_SOURCE_DIR}/cmake/profile_switches.hpp.in
    ${MEMORIA_GENERATED_INCLUDE_DIR}/memoria/generator/profile_switches.hpp @ONLY)

set(MBT_ARGS --output ${CMAKE_BINARY_DIR} --cmake ${MBT_LIST} ${MBT_PROFILE_ARGS})

execute_process(
    COMMAND ${MBT_EXECUTABLE} ${MBT_ARGS}
    COMMAND_ERROR_IS_FATAL ANY
)
# MEMORIA_PROFILES, MEMORIA_ENABLED_PROFILES, MEMORIA_GENERATED_CORE_SOURCES,
# MEMORIA_GENERATED_STORE_SOURCES.
include(${MBT_LIST})
message(STATUS "Enabled profiles: ${MEMORIA_ENABLED_PROFILES}")

# The set of files changes only with the registry: the profile descriptions,
# the registry, or MBT itself. CMake runs again when one of them changes, or
# when a build-time run of MBT (below) rewrote the list.
file(GLOB_RECURSE MBT_REGISTRY_FILES CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/containers-api/include/memoria/generator/*.hpp
    ${CMAKE_SOURCE_DIR}/containers-api/include/memoria/profiles/*.hpp
    ${CMAKE_SOURCE_DIR}/mbt/*.cpp
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${MBT_REGISTRY_FILES} ${MBT_LIST})

# At build time MBT is rebuilt when a header it reads changes (mbt-tool),
# and a new MBT rewrites the files whose text changed (the headers of an
# instance come from where its types are declared).
set(MBT_STAMP ${CMAKE_BINARY_DIR}/generated/mbt.stamp)
add_custom_command(
    OUTPUT ${MBT_STAMP}
    BYPRODUCTS ${MEMORIA_GENERATED_CORE_SOURCES} ${MEMORIA_GENERATED_STORE_SOURCES}
    DEPENDS ${MBT_EXECUTABLE}
    COMMAND ${MBT_EXECUTABLE} ${MBT_ARGS}
    COMMAND ${CMAKE_COMMAND} -E touch ${MBT_STAMP}
    COMMENT "MBT: writing the instantiation files"
    USES_TERMINAL
)
add_custom_target(mbt-run DEPENDS ${MBT_STAMP})

add_library(DSLEngine STATIC)
add_subdirectory(dsl-engine)


add_library(Containers STATIC)
target_sources(Containers PRIVATE ${MEMORIA_GENERATED_CORE_SOURCES})
add_dependencies(Containers mbt-run)

add_subdirectory(containers-api)
add_subdirectory(containers)

add_library(Stores STATIC)
target_sources(Stores PRIVATE ${MEMORIA_GENERATED_STORE_SOURCES})
add_dependencies(Stores mbt-run)

add_subdirectory(stores-api)
add_subdirectory(stores)

add_library(RuntimeApi STATIC)
add_library(ReactorLib STATIC)

add_subdirectory(runtimes)
memoria_msqld_target()   # dsl-engine/CMakeLists.txt: msqld needs runtimes/http

add_subdirectory(app_init)

# Datascope's store relations, over the stores above, and the datascope tool.
add_subdirectory(introspect/store)
add_subdirectory(tools/datascope)

if (BUILD_SANDBOX)
  add_subdirectory(sandbox)
endif()

if (BUILD_TESTS)
  enable_testing()

  # Tests keep their files (stores, sockets, scratch) in TMPDIR: a tmpfs by
  # default, so that the stores' barriers (fdatasync, FUA writes) cost no disk
  # flushes; tmpfs takes O_DIRECT since Linux 6.6. Empty: the system's TMPDIR.
  # MEMORIA_TEST_TMPDIR in the environment of ctest overrides it for a run.
  # The cost of a real disk is measured by benchmarks (build/release), not tests.
  set(MEMORIA_TEST_TMPDIR "/dev/shm" CACHE STRING "Directory for the tests' temporary files (empty: TMPDIR)")
  # A raw partition the tests may destroy (docs/raw-device-design.md, R4):
  # the stores' tests on a block device run when it exists, and skip
  # otherwise. The GPT name memoria-raw-1 is the opt-in; empty: none.
  # MEMORIA_TEST_PARTITION in the environment of ctest overrides it.
  set(MEMORIA_TEST_PARTITION "/dev/disk/by-partlabel/memoria-raw-1" CACHE STRING
      "A raw partition the tests may overwrite (empty: none)")
  string(MD5 MEMORIA_BUILD_TAG "${CMAKE_BINARY_DIR}")
  string(SUBSTRING "${MEMORIA_BUILD_TAG}" 0 8 MEMORIA_BUILD_TAG)
  file(WRITE "${CMAKE_BINARY_DIR}/memoria_test_env.cmake"
"# Generated by CMakeLists.txt: the tests' TMPDIR (read by ctest).
if(DEFINED ENV{MEMORIA_TEST_TMPDIR})
  set(ENV{TMPDIR} \"\$ENV{MEMORIA_TEST_TMPDIR}\")
elseif(NOT \"${MEMORIA_TEST_TMPDIR}\" STREQUAL \"\" AND IS_DIRECTORY \"${MEMORIA_TEST_TMPDIR}\")
  set(ENV{TMPDIR} \"${MEMORIA_TEST_TMPDIR}\")
endif()
if(NOT DEFINED ENV{MEMORIA_TEST_PARTITION} AND EXISTS \"${MEMORIA_TEST_PARTITION}\")
  set(ENV{MEMORIA_TEST_PARTITION} \"${MEMORIA_TEST_PARTITION}\")
endif()
")
  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${CMAKE_BINARY_DIR}/memoria_test_env.cmake")

  add_subdirectory(tests/runner)
  add_subdirectory(tests/main)

  add_subdirectory(tests/reactor)
  add_subdirectory(tests/unit)
  add_subdirectory(tests/golden)
  add_subdirectory(tests/profiles)
  add_subdirectory(tests/generator)
  add_subdirectory(tests/factory)
  add_subdirectory(tests/model)
  add_subdirectory(tests/proto)
  add_subdirectory(tests/rides)
  add_subdirectory(tests/write_txn)
  add_subdirectory(tests/sql_functions)
  add_subdirectory(tests/datalog)
  add_subdirectory(tests/sql)
  add_subdirectory(tests/msql)
  add_subdirectory(tests/msqld)
  add_subdirectory(tests/drivers)
  add_subdirectory(tests/pgdiff)
  add_subdirectory(tests/capi)
  add_subdirectory(tests/bindings)
  add_subdirectory(tests/values)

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

# The examples of the solutions knowledge base's entries, run as tests.
if (BUILD_TESTS AND NOT BUILD_CORE_ONLY)
  add_subdirectory(kb)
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


