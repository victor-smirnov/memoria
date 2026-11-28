# Copyright 2022-2025 Victor Smirnov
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

if (NOT MEMORIA_HAS_TOP_LEVEL)
  # Standalone build: the top-level build configures MBT this way at
  # configure time, because MBT must run before the main targets exist.
  cmake_minimum_required (VERSION 3.22)
  project (MBT VERSION 0.1.0)

  include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/LogosWrit.cmake)
  set(CMAKE_CXX_STANDARD 23)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)

  include(${CMAKE_CURRENT_LIST_DIR}/../cmake/MemoriaDependencies.cmake)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../core ${CMAKE_BINARY_DIR}/core)
endif()

if (NOT LogosWrit_FOUND)   # found by the top level, or above (standalone)
  include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/LogosWrit.cmake)
endif()
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/MemoriaClang.cmake)

add_executable(mbt)

target_include_directories(mbt PRIVATE include)
target_include_directories(mbt PRIVATE ${CLANG_INCLUDE_DIRS})
target_include_directories(mbt PRIVATE ${CMAKE_BINARY_DIR})

target_link_libraries(mbt PRIVATE Core)
target_link_libraries(mbt PRIVATE Boost::program_options)
target_link_libraries(mbt PRIVATE clangBasic clangLex clangParse clangAST clangFrontend clangTooling)
target_link_libraries(mbt PRIVATE Logos::writ)

file(GLOB MBT_SOURCES *.cpp *.hpp)
file(GLOB_RECURSE MBT_HEADERS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "include/*.*" )

target_sources(
  mbt
  PRIVATE ${MBT_SOURCES}
  PRIVATE ${MBT_HEADERS}
)

install(TARGETS
  mbt
    EXPORT MemoriaTargets
    RUNTIME DESTINATION ${MEMORIA_TOOLS_INSTALL_DIR}
)
