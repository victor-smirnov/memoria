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

# The examples of the knowledge base's entries (docs/solutions-kb-design.md):
# kb/examples/<id>/<name>.cpp is built as kb_<id>_<name> and run as the test
# kb.example.<id>.<name> (label kb), each in a working directory of its own.

file(GLOB KB_EXAMPLES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/examples/*/*.cpp)
foreach(src ${KB_EXAMPLES})
  get_filename_component(dir ${src} DIRECTORY)
  get_filename_component(id ${dir} NAME)
  get_filename_component(name ${src} NAME_WE)
  string(REPLACE "-" "_" target "kb_${id}_${name}")
  # An example of a library that this build does not have is left out (the
  # HTTP library needs llhttp, nghttp2, ngtcp2, nghttp3 and OpenSSL 3.5).
  if (id STREQUAL "http-server" AND NOT TARGET HttpLib)
    message(STATUS "kb: ${id}/${name} not built: the HTTP library is not built")
    continue()
  endif()
  if (id STREQUAL "embedded-sql" AND NOT TARGET MemoriaSql)
    message(STATUS "kb: ${id}/${name} not built: the SQL engine is not built")
    continue()
  endif()
  add_executable(${target} ${src})
  set_target_properties(${target} PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}" LINK_FLAGS "${MEMORIA_LINK_FLAGS}")
  target_link_libraries(${target} AppInit Stores Containers)
  if (TARGET ReactorLib)
    target_link_libraries(${target} ReactorLib)
  endif()
  if (id STREQUAL "http-server")
    target_link_libraries(${target} HttpLib)
  endif()
  if (id STREQUAL "embedded-sql")
    target_link_libraries(${target} MemoriaSql)
  endif()
  # An example that runs a tool gets its path.
  if (TARGET datascope)
    target_compile_definitions(${target} PRIVATE KB_DATASCOPE="$<TARGET_FILE:datascope>")
    add_dependencies(${target} datascope)
  endif()
  set(workdir ${CMAKE_CURRENT_BINARY_DIR}/run/${id}/${name})
  file(MAKE_DIRECTORY ${workdir})
  add_test(NAME kb.example.${id}.${name} COMMAND ${target} WORKING_DIRECTORY ${workdir})
  set_tests_properties(kb.example.${id}.${name} PROPERTIES TIMEOUT 120 LABELS "kb")
endforeach()
