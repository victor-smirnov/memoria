# Copyright 2022-2026 Victor Smirnov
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

# MBT, the generator (main.cpp). The top-level build configures and builds
# this project at configure time, in build/<preset>/mbt-explicit, because
# MBT must run before the main targets exist. MBT reads the container
# registry by C++26 reflection when it is compiled, so it is built by GCC 16
# with -freflection, from the same headers as the product.

cmake_minimum_required (VERSION 3.22)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/MemoriaToolchain.cmake)
project (MBT VERSION 0.2.0)

include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/LogosWrit.cmake)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/MemoriaDependencies.cmake)
# For Core's headers and their dependencies; MBT calls nothing of Core.
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../core ${CMAKE_BINARY_DIR}/core)

set(MEMORIA_SOURCE_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)

add_executable(mbt main.cpp)
target_compile_options(mbt PRIVATE -freflection)
# The registry and the headers of the types it names.
target_include_directories(mbt PRIVATE
    ${MEMORIA_SOURCE_ROOT}/containers-api/include
    ${MEMORIA_SOURCE_ROOT}/containers/include
    ${MEMORIA_SOURCE_ROOT}/stores/include
)
target_link_libraries(mbt PRIVATE Core Logos::writ)
