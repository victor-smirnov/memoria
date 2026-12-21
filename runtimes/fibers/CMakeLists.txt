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

# Memoria's fiber runtime (docs/fibers-design.md). Linux, x86-64 only (AArch64 is to be added when needed).

if (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "memoria::fibers is Linux-only")
endif()

if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  message(FATAL_ERROR "memoria::fibers has no context switch for ${CMAKE_SYSTEM_PROCESSOR}")
endif()

enable_language(ASM)

add_library(FibersLib STATIC)
set_target_properties(FibersLib PROPERTIES OUTPUT_NAME memoria_fibers)

file(GLOB_RECURSE FIBERS_HEADERS include/*.hpp)
file(GLOB FIBERS_SOURCES fibers/*.cpp)

target_sources(FibersLib
  PRIVATE ${FIBERS_HEADERS} ${FIBERS_SOURCES}
  PRIVATE fibers/switch_x86_64.S
)

target_include_directories(FibersLib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/fibers/include>
)

# From Core the fibers use the error model (Error, Expected, panic). Core
# also carries the project's compile options, the sanitizer flags among them,
# which the switch code must see.
target_link_libraries(FibersLib PUBLIC Core)

# The library is exception-free (docs/error-model.md): the compiler checks it.
# Its headers still catch, under __cpp_exceptions, what escapes a fiber in
# code that throws (TEMPORARY).
target_compile_options(FibersLib PRIVATE -fno-exceptions)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/fibers
)

install(TARGETS FibersLib EXPORT MemoriaTargets)
