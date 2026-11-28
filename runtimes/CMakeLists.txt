
# Copyright 2023 Victor Smirnov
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

set_target_properties(RuntimeApi PROPERTIES OUTPUT_NAME memoria_runtime_api)

target_link_libraries(RuntimeApi PUBLIC Core)   # with Writ/C++ (HRPC messages, ADR 0062 R11d)
target_include_directories(RuntimeApi PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes/include>
)

file(GLOB RUNTIME_API_SOURCES *.cpp)
file(GLOB_RECURSE RUNTIME_API_HEADERS include/*.hpp)

target_sources(
  RuntimeApi
  PRIVATE ${RUNTIME_API_HEADERS}
  PRIVATE ${RUNTIME_API_SOURCES}
)

# HRPC is exception-free (docs/error-model.md); the compiler checks it. The
# exception: hrpc_impl_handler.cpp, the TEMPORARY catch around request
# handlers that still throw.
set(RUNTIME_API_NOEXCEPT_SOURCES ${RUNTIME_API_SOURCES})
list(FILTER RUNTIME_API_NOEXCEPT_SOURCES EXCLUDE REGEX "hrpc_impl_handler\\.cpp$")
set_source_files_properties(${RUNTIME_API_NOEXCEPT_SOURCES} TARGET_DIRECTORY RuntimeApi PROPERTIES COMPILE_OPTIONS -fno-exceptions)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/runtimes
)

install(TARGETS RuntimeApi EXPORT MemoriaTargets)

add_subdirectory(fibers)
add_subdirectory(reactor)
add_subdirectory(quic)
add_subdirectory(http)


