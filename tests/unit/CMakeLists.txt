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

if (NOT TARGET MemoriaPgWire)
  list(REMOVE_ITEM UNIT_TEST_SOURCES pgwire_test.cpp pgwire_hba_test.cpp)
endif()
add_executable(memoria_unit_tests)
target_sources(memoria_unit_tests PRIVATE ${UNIT_TEST_SOURCES})
set_target_properties(memoria_unit_tests PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
target_link_libraries(memoria_unit_tests PRIVATE AppInit Stores Containers ReactorLib FibersLib Catch2::Catch2WithMain)   # AppInit: store_inspect_test; ReactorLib: uid_text_test (IPv4)
target_link_libraries(memoria_unit_tests PRIVATE DatascopeLib MemoriaStoreFixture MemoriaTables MemoriaSql MemoriaSqlFunctions IntrospectSqlite)   # introspect_test, datascope_test, store_relations_test, tables_test, datalog_test
target_compile_definitions(memoria_unit_tests PRIVATE MEMORIA_UNIT_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if (TARGET MemoriaPgWire)
  target_link_libraries(memoria_unit_tests PRIVATE MemoriaPgWire)   # pgwire_test
endif()

# A child process for the death tests of assertion_scope_test.cpp.
# M-R20: Memoria's Writ datatypes are registered with no initialisation call.
add_executable(memoria_writ_datatypes_static_init writ_datatypes_static_init.cpp)
target_link_libraries(memoria_writ_datatypes_static_init PRIVATE Core)
add_test(NAME unit.writ_datatypes_static_init COMMAND memoria_writ_datatypes_static_init)
set_tests_properties(unit.writ_datatypes_static_init PROPERTIES LABELS "unit;memoria-review")

add_executable(memoria_assert_helper assert_helper.cpp)
target_link_libraries(memoria_assert_helper PRIVATE Core)
add_dependencies(memoria_unit_tests memoria_assert_helper)
target_compile_definitions(memoria_unit_tests PRIVATE MEMORIA_ASSERT_HELPER="$<TARGET_FILE:memoria_assert_helper>")

include(Catch)
catch_discover_tests(memoria_unit_tests
  TEST_PREFIX "unit."
  PROPERTIES LABELS "unit"
)

# The SQL engine's tests on the OLTP store (docs/msqld-parallelism-design.md,
# P0): every in-memory database of theirs an OLTP store in a file of its own;
# savepoints (0A000 there) and sessions of two threads (the store is one
# thread's) left out.
add_test(NAME oltp.sql COMMAND memoria_unit_tests "[sql]~[savepoints]~[threads]")
set_tests_properties(oltp.sql PROPERTIES TIMEOUT 1500 LABELS "oltp;unit" ENVIRONMENT "MEMORIA_SQL_STORE=oltp")

# The same on a store of branches (docs/sql-branches-design.md, BR1): SWMR's
# block counters, the database its branch main.
add_test(NAME swmr.sql COMMAND memoria_unit_tests "[sql]~[savepoints]~[threads]")
set_tests_properties(swmr.sql PROPERTIES TIMEOUT 1500 LABELS "branches;unit" ENVIRONMENT "MEMORIA_SQL_STORE=swmr")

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

# The errors of memoria::meta (meta_errors.cpp): each test compiles the file
# with -DMETA_ERROR=n, must fail, and its diagnostic must contain the
# expected message. The file needs only core/include.
function(meta_error_test n regex)
    set(test unit.meta.error.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DMETA_ERROR=${n}
            -I${CMAKE_SOURCE_DIR}/core/include
            ${CMAKE_CURRENT_SOURCE_DIR}/meta_errors.cpp)
    set_tests_properties(${test} PROPERTIES TIMEOUT 120 LABELS "unit" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

# Without META_ERROR the file compiles.
add_test(NAME unit.meta.error.none
    COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only
        -I${CMAKE_SOURCE_DIR}/core/include ${CMAKE_CURRENT_SOURCE_DIR}/meta_errors.cpp)
set_tests_properties(unit.meta.error.none PROPERTIES TIMEOUT 120 LABELS "unit")

meta_error_test(1  "meta::at: index 3 is out of range for a list of 3 elements")
meta_error_test(2  "meta::value_at: index 2 is out of range for a list of 2 elements")
meta_error_test(3  "meta::take: 4 elements asked from a list of 3 elements")
meta_error_test(4  "meta::drop: 4 elements asked from a list of 3 elements")
meta_error_test(5  "meta::sublist: elements \\[2, 1\\) asked from a list of 3 elements")
meta_error_test(6  "meta::replace: index 3 is out of range for a list of 3 elements")
meta_error_test(7  "meta::size: the argument is not a TypeList, std::tuple or ValueList")
meta_error_test(8  "meta::at: the argument is not a TypeList or std::tuple")
meta_error_test(9  "meta::value_at: the argument is not a ValueList")
meta_error_test(10 "meta::concat_values: an argument is not a ValueList or ConstValue")
meta_error_test(11 "meta::take, meta::drop, meta::sublist: the argument is not a TypeList")
meta_error_test(12 "meta::transform: the argument is not a TypeList")
meta_error_test(13 "meta::to_tuple: the argument is not a TypeList or std::tuple")
meta_error_test(14 "meta::at: index 5 is out of range for a list of 3 elements")
