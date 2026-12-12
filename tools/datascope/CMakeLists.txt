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

# The datascope tool: a SQL shell and an MCP server over introspection relations.
# DatascopeLib holds everything but main(), so the unit tests can drive the shell
# and the MCP server over streams.

add_library(DatascopeLib STATIC)
file(GLOB DATASCOPE_LIB_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(DatascopeLib PRIVATE ${DATASCOPE_LIB_SOURCES})
target_include_directories(DatascopeLib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
# The SQL: Memoria's engine when the build has it (docs/sql-engine-design.md 6.5, R4),
# SQLite in a build of the core only.
target_sources(DatascopeLib PRIVATE lib/sql/sql_common.cpp)
if (TARGET MemoriaSql)
  target_sources(DatascopeLib PRIVATE lib/sql/sql_engine.cpp)
  target_link_libraries(DatascopeLib PUBLIC MemoriaSql MemoriaTables IntrospectCore)
  target_compile_definitions(DatascopeLib PUBLIC MEMORIA_DATASCOPE_ENGINE)
else()
  target_sources(DatascopeLib PRIVATE lib/sql/sql_sqlite.cpp)
  target_link_libraries(DatascopeLib PUBLIC IntrospectSqlite)
endif()
if (NOT BUILD_CORE_ONLY)
  # The store relations (introspect/store, added after the stores).
  target_link_libraries(DatascopeLib PUBLIC IntrospectStore)
  target_compile_definitions(DatascopeLib PUBLIC MEMORIA_DATASCOPE_STORES)
  if (TARGET MemoriaSql)
    # The SQL databases in the stores (docs/sql-tables-design.md, T-i).
    target_sources(DatascopeLib PRIVATE lib/sql/sql_tables.cpp)
  endif()
endif()
set_target_properties(DatascopeLib PROPERTIES OUTPUT_NAME memoria_datascope)

add_executable(datascope main.cpp)
target_link_libraries(datascope PRIVATE DatascopeLib)

# The MCP Streamable HTTP transport, on runtimes/http when it is built.
if (NOT BUILD_CORE_ONLY AND MEMORIA_HTTP_FOUND)
  add_library(DatascopeHttp STATIC http/mcp_http.cpp)
  target_link_libraries(DatascopeHttp PUBLIC DatascopeLib HttpLib)
  target_compile_definitions(DatascopeHttp PUBLIC MEMORIA_DATASCOPE_HTTP)
  set_target_properties(DatascopeHttp PROPERTIES OUTPUT_NAME memoria_datascope_http)
  target_link_libraries(datascope PRIVATE DatascopeHttp)
endif()

install(TARGETS datascope DESTINATION ${MEMORIA_TOOLS_INSTALL_DIR})

if (BUILD_TESTS AND NOT BUILD_CORE_ONLY)
  enable_testing()
  # MCP sessions fed to the binary on stdin; the script compares stdout with the
  # expected JSON-RPC responses.
  add_test(NAME datascope.mcp_session
    COMMAND ${CMAKE_COMMAND}
      -DDATASCOPE=$<TARGET_FILE:datascope>
      -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/tests/mcp_session.jsonl
      -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/mcp_session.expected.jsonl
      -DARGS=mcp$<SEMICOLON>--demo$<SEMICOLON>--demo-nodes=50
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_session.cmake)
  add_test(NAME datascope.cli_query
    COMMAND ${CMAKE_COMMAND}
      -DDATASCOPE=$<TARGET_FILE:datascope>
      -DINPUT=/dev/null
      -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_query.expected.txt
      "-DARGS=--demo$<SEMICOLON>--demo-nodes=50$<SEMICOLON>-e$<SEMICOLON>WITH RECURSIVE p(id) AS (SELECT 37 UNION ALL SELECT t.parent_id FROM tnodes t JOIN p ON t.id = p.id WHERE t.parent_id IS NOT NULL) SELECT n.id, n.depth, n.label FROM p JOIN tnodes n ON n.id = p.id ORDER BY n.depth"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_session.cmake)

  # Sessions over a generated store (the fixture of tests/unit/fixtures), built in
  # the build tree and removed by the script.
  add_executable(datascope_make_test_store tests/make_test_store.cpp)
  set_target_properties(datascope_make_test_store PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
  target_link_libraries(datascope_make_test_store PRIVATE MemoriaStoreFixture)

  set(DATASCOPE_STORE_SQL
    "SELECT store_id, kind, profile, block_size, clean, needs_recovery FROM stores"
    "SELECT name FROM branches ORDER BY name"
    "SELECT count(*) AS snapshots, sum(is_head) AS heads, sum(system) AS system, count(*) FILTER (WHERE parent_id IS NULL) AS roots FROM snapshots"
    "SELECT c.system_kind, c.ctr_id, c.datatype, c.size, c.height > 1 AS multilevel FROM snapshots s JOIN containers c ON c.store_id = s.store_id AND c.snapshot_id = s.snapshot_id WHERE s.store_id = 's' AND s.sequence_id = 2 ORDER BY c.system_kind IS NOT NULL, c.system_kind, c.ctr_id"
    "WITH RECURSIVE w(kind, id, depth) AS (SELECT 'store', 's', 0 UNION ALL SELECT e.child_kind, e.child_id, w.depth + 1 FROM w JOIN edges e ON e.store_id = 's' AND e.parent_kind = w.kind AND e.parent_id = w.id) SELECT kind, count(*) AS objects, max(depth) AS deepest FROM w GROUP BY kind ORDER BY kind"
    "SELECT count(*) AS findings FROM checks WHERE store_id = 's'"
  )
  set(DATASCOPE_STORE_ARGS open s=@STORE@)
  foreach(q IN LISTS DATASCOPE_STORE_SQL)
    list(APPEND DATASCOPE_STORE_ARGS -e "${q}")
  endforeach()
  list(JOIN DATASCOPE_STORE_ARGS "$<SEMICOLON>" DATASCOPE_STORE_ARGS)
  add_test(NAME datascope.store_cli
    COMMAND ${CMAKE_COMMAND}
      -DDATASCOPE=$<TARGET_FILE:datascope>
      -DMAKE_STORE=$<TARGET_FILE:datascope_make_test_store>
      -DKIND=swmr-cow
      -DSTORE=${CMAKE_CURRENT_BINARY_DIR}/store_cli.mma
      -DINPUT=/dev/null
      -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/store_cli.expected.txt
      "-DARGS=${DATASCOPE_STORE_ARGS}"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_store_session.cmake)
  add_test(NAME datascope.store_mcp_session
    COMMAND ${CMAKE_COMMAND}
      -DDATASCOPE=$<TARGET_FILE:datascope>
      -DMAKE_STORE=$<TARGET_FILE:datascope_make_test_store>
      -DKIND=swmr-cowlite
      -DSTORE=${CMAKE_CURRENT_BINARY_DIR}/store_mcp.mma
      -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/tests/store_mcp_session.jsonl
      -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/store_mcp_session.expected.jsonl
      -DARGS=mcp
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_store_session.cmake)
  # Damaged stores (review Q-R20): no relation crashes, hangs or grows without bound.
  find_program(DATASCOPE_PYTHON python3)
  if (DATASCOPE_PYTHON)
    add_test(NAME datascope.damaged_store
      COMMAND ${DATASCOPE_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/tests/damaged_store_test.py
              $<TARGET_FILE:datascope> $<TARGET_FILE:datascope_make_test_store>)
    set_tests_properties(datascope.damaged_store PROPERTIES TIMEOUT 600)
  endif()
  # A SQL database made by msql (docs/sql-tables-design.md, T-i): its relations,
  # columns and rows.
  if (TARGET msql)
    set(DATASCOPE_SQL_ARGS open db=@STORE@
      -e "SELECT oid, schema, name, kind, table_name, clustered, ctr_ids IS NOT NULL AS has_ctrs FROM sql_relations ORDER BY oid"
      -e "SELECT r.name AS tbl, c.ordinal, c.name, c.type, c.not_null FROM sql_columns c JOIN sql_relations r ON r.store_id = c.store_id AND r.snapshot_id = c.snapshot_id AND r.oid = c.table_oid ORDER BY 1, 2"
      -e "SELECT r.name AS tbl, d.rid, d.row FROM sql_relations r JOIN sql_rows d ON d.store_id = r.store_id AND d.snapshot_id = r.snapshot_id AND d.table_oid = r.oid WHERE r.kind = 'table' AND r.name NOT IN ('docs', 'many', 'many_c') ORDER BY 1, 2"
      -e "SELECT r.name, length(d.row) AS bytes FROM sql_relations r JOIN sql_rows d ON d.store_id = r.store_id AND d.snapshot_id = r.snapshot_id AND d.table_oid = r.oid WHERE r.name = 'docs'"
      -e "SELECT r.name, count(*) AS n, min(d.rid) AS lo, max(d.rid) AS hi, sum(d.rid) AS s FROM sql_relations r JOIN sql_rows d ON d.store_id = r.store_id AND d.snapshot_id = r.snapshot_id AND d.table_oid = r.oid WHERE r.name IN ('many', 'many_c') GROUP BY r.name ORDER BY 1"
      -e "SELECT d.rid FROM sql_relations r JOIN sql_rows d ON d.store_id = r.store_id AND d.snapshot_id = r.snapshot_id AND d.table_oid = r.oid WHERE r.name = 'many_c' LIMIT 3")
    list(JOIN DATASCOPE_SQL_ARGS "$<SEMICOLON>" DATASCOPE_SQL_ARGS)
    add_test(NAME datascope.sql_database
      COMMAND ${CMAKE_COMMAND}
        -DDATASCOPE=$<TARGET_FILE:datascope>
        -DMAKE_STORE=$<TARGET_FILE:msql>
        -DSQL_SCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/tests/sql_database.sql
        -DSTORE=${CMAKE_CURRENT_BINARY_DIR}/sql_database.mdb
        -DINPUT=/dev/null
        -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/sql_database.expected.txt
        "-DARGS=${DATASCOPE_SQL_ARGS}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_store_session.cmake)
  endif()
  # The MCP Streamable HTTP transport, on the HTTP tests' harness (tests/http):
  # one process per test, `datascope_http_tests NAME`.
  if (MEMORIA_HTTP_FOUND)
    add_executable(datascope_http_tests
      tests/mcp_http_test.cpp
      ${CMAKE_SOURCE_DIR}/tests/http/http_test_main.cpp
      ${CMAKE_SOURCE_DIR}/tests/http/http_test_support.cpp)
    target_include_directories(datascope_http_tests PRIVATE ${CMAKE_SOURCE_DIR}/tests/http)
    target_link_libraries(datascope_http_tests PRIVATE DatascopeHttp MemoriaStoreFixture)
    target_compile_definitions(datascope_http_tests PRIVATE DATASCOPE_BINARY="$<TARGET_FILE:datascope>")
    add_dependencies(datascope_http_tests datascope)
    set(DATASCOPE_HTTP_TESTS
      mcp_http_legacy_session
      mcp_http_modern
      mcp_http_security
      mcp_http_batch
      mcp_http_concurrent_sessions
      mcp_http_session_limits
      mcp_http_tls
      mcp_http_options
      mcp_http_interrupt
      mcp_http_cli
    )
    foreach(name ${DATASCOPE_HTTP_TESTS})
      add_test(NAME datascope.http.${name} COMMAND datascope_http_tests ${name})
      set_tests_properties(datascope.http.${name} PROPERTIES TIMEOUT 120 LABELS "http")
    endforeach()
    add_test(NAME datascope.http.all_listed
      COMMAND ${CMAKE_COMMAND} -DHTTP_TESTS_BIN=$<TARGET_FILE:datascope_http_tests> "-DHTTP_TESTS=${DATASCOPE_HTTP_TESTS}"
              -P ${CMAKE_SOURCE_DIR}/tests/http/check_listed.cmake)
    set_tests_properties(datascope.http.all_listed PROPERTIES TIMEOUT 30 LABELS "http")
  endif()

  # A memory store's block UID from one process names the same node in others.
  add_test(NAME datascope.memory_dump_by_uid
    COMMAND ${CMAKE_COMMAND}
      -DDATASCOPE=$<TARGET_FILE:datascope>
      -DMAKE_STORE=$<TARGET_FILE:datascope_make_test_store>
      -DSTORE=${CMAKE_CURRENT_BINARY_DIR}/uid_dump.mms
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_uid_dump.cmake)
endif()
