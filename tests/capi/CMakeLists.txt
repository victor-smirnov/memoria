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

# The C API's laws (docs/sql-capi-design.md, F1), through libmsql.so as a
# program links it: label `capi`.

add_executable(memoria_capi_tests sql_capi_test.cpp)
target_link_libraries(memoria_capi_tests PRIVATE MemoriaSqlC Catch2::Catch2WithMain)
# A sanitizer's runtime first in the program (Core's PUBLIC options do not
# reach it: libmsql.so links Core privately; X-R8, ASan's "runtime does not
# come first" failed the build of build/asan and build/tsan).
foreach(san IN ITEMS ASAN USAN TSAN)
  if (USE_${san})
    string(TOLOWER ${san} kind)
    if (kind STREQUAL "asan")
      set(flag -fsanitize=address)
    elseif (kind STREQUAL "usan")
      set(flag -fsanitize=undefined)
    else()
      set(flag -fsanitize=thread)
    endif()
    target_compile_options(memoria_capi_tests PRIVATE ${flag})
    target_link_options(memoria_capi_tests PRIVATE ${flag})
  endif()
endforeach()
include(Catch)
catch_discover_tests(memoria_capi_tests
  TEST_PREFIX "capi."
  PROPERTIES LABELS "capi;unit"
)

# The export map: msql_* only.
find_program(CAPI_PYTHON python3)
find_program(CAPI_READELF readelf)
if (CAPI_PYTHON AND CAPI_READELF)
  add_test(NAME capi.exports COMMAND ${CAPI_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/exports.py $<TARGET_FILE:MemoriaSqlC>)
  set_tests_properties(capi.exports PROPERTIES LABELS "capi;unit")
endif()
