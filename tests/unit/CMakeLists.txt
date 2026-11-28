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

# Deterministic unit tests (Catch2), beside the randomized tests-rr.

file(GLOB UNIT_TEST_SOURCES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} *_test.cpp)

# Small stores of every kind with known content: the store relation tests and the
# datascope CTest sessions (tools/datascope/tests) build theirs with it.
add_library(MemoriaStoreFixture STATIC fixtures/store_fixture.cpp)
target_include_directories(MemoriaStoreFixture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)
set_target_properties(MemoriaStoreFixture PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
target_link_libraries(MemoriaStoreFixture PUBLIC AppInit Stores Containers)

add_executable(memoria_unit_tests)
target_sources(memoria_unit_tests PRIVATE ${UNIT_TEST_SOURCES})
set_target_properties(memoria_unit_tests PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
target_link_libraries(memoria_unit_tests PRIVATE AppInit Stores Containers ReactorLib FibersLib Catch2::Catch2WithMain)   # AppInit: store_inspect_test; ReactorLib: uid_text_test (IPv4)
target_link_libraries(memoria_unit_tests PRIVATE DatascopeLib MemoriaStoreFixture)   # introspect_test, datascope_test, store_relations_test
target_compile_definitions(memoria_unit_tests PRIVATE MEMORIA_UNIT_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")

# A child process for the death tests of assertion_scope_test.cpp.
add_executable(memoria_assert_helper assert_helper.cpp)
target_link_libraries(memoria_assert_helper PRIVATE Core)
add_dependencies(memoria_unit_tests memoria_assert_helper)
target_compile_definitions(memoria_unit_tests PRIVATE MEMORIA_ASSERT_HELPER="$<TARGET_FILE:memoria_assert_helper>")

include(Catch)
catch_discover_tests(memoria_unit_tests
  TEST_PREFIX "unit."
  PROPERTIES LABELS "unit"
)

# The malloc replacement (docs/memory-design.md, step 2) in a program of its
# own: once malloc has used the CPU heaps they stay started.
add_executable(memoria_malloc_tests malloc/malloc_test.cpp)
set_target_properties(memoria_malloc_tests PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
# The tests look at what malloc returns for requests that fail; the compiler
# would otherwise assume that they succeed and drop them.
target_compile_options(memoria_malloc_tests PRIVATE -fno-builtin)
target_link_libraries(memoria_malloc_tests PRIVATE Core Catch2::Catch2WithMain)
catch_discover_tests(memoria_malloc_tests
  TEST_PREFIX "malloc."
  PROPERTIES LABELS "unit"
)
