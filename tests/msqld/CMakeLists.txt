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

# msqld (docs/msql-design.md, M-c), label `msqld`:
#  - msqld.protocol: a client of the protocol in Python, message by message;
#  - msqld.protocol_threads: the same, msqld on four threads (P3.2);
#  - msqld.stress: mixed load with cancels and terminates (X-R3);
#  - msqld.crash: SIGKILL under writers and DDL, recovery checked (X-R5);
#  - msqld.fuzz: malformed clients, binary parameters of every type (X-R6);
#  - msqld.resources: descriptors, max_connections, file size limits (X-R7);
#  - msqld.session_store: sessions' stores' files, crash cleanup, no barriers;
#  - msqld.msql_remote: msql's remote connections (msql_remote_test.py);
#  - msqld.psql: psql against msqld on tests/msql/formats.sql, its output
#    compared with PostgreSQL's (tests/msql/formats.expected), when psql is here;
#  - msqld.pg_dump: pg_dump, pg_restore and pg_dumpall (pg_dump_test.py), and
#    PostgreSQL's dump restored into msqld when a PostgreSQL server is installed.

if (NOT TARGET msqld)
  return()
endif()
find_program(MSQLD_PYTHON python3)
if (MSQLD_PYTHON)
  add_test(NAME msqld.protocol
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msqld_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/protocol)
  set_tests_properties(msqld.protocol PROPERTIES LABELS msqld TIMEOUT 300)
  # The same with the sessions spread over four threads (P3.2,
  # docs/msqld-parallelism-design.md): reads on their sessions' threads,
  # the rest on the database's.
  add_test(NAME msqld.protocol_threads
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msqld_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/protocol_threads)
  set_tests_properties(msqld.protocol_threads PROPERTIES LABELS msqld TIMEOUT 300 ENVIRONMENT "MSQLD_ARGS=--threads 4")
  # The same on stores of branches (docs/sql-branches-design.md, BR1), on
  # four threads: a SWMR database's statements run on its own thread.
  add_test(NAME msqld.protocol_swmr
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msqld_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/protocol_swmr)
  set_tests_properties(msqld.protocol_swmr PROPERTIES LABELS "msqld;branches" TIMEOUT 300 ENVIRONMENT "MSQLD_ARGS=--threads 4;MSQLD_STORE=swmr")
  # Branches (docs/sql-branches-design.md, BR2): db/branch, memoria_checkout,
  # BR-L6 to L8 with sessions on four threads.
  add_test(NAME msqld.branches
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/branches_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/branches)
  set_tests_properties(msqld.branches PROPERTIES LABELS "msqld;branches" TIMEOUT 300)
  # The cluster's system database (docs/msqld-cluster-design.md, CL4):
  # roles across databases, logins, CONNECT, DROP ROLE's references.
  add_test(NAME msqld.cluster
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/cluster_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/cluster)
  set_tests_properties(msqld.cluster PROPERTIES LABELS msqld TIMEOUT 300)
  # Series 13 H-R13: the cluster under concurrent role statements, DROP ROLE
  # races, login bursts past CONNECTION LIMIT, SIGKILL under two-phase commits.
  add_test(NAME msqld.cluster_hostile
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/cluster_hostile_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/cluster_hostile)
  set_tests_properties(msqld.cluster_hostile PROPERTIES LABELS msqld TIMEOUT 600)
  # Concurrent transactions as PostgreSQL's clients expect them
  # (docs/msqld-concurrency-design.md): a COMMIT never waits for another
  # session's open transaction (CC1), on the OLTP, SWMR and memory stores.
  add_test(NAME msqld.concurrency
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/concurrency_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/concurrency)
  set_tests_properties(msqld.concurrency PROPERTIES LABELS msqld TIMEOUT 600)
  # Mixed load: spills, streams, cancels and terminates on six threads
  # (docs/system-review.md, X-R3); on build/tsan, no data race.
  add_test(NAME msqld.stress
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/stress_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/stress 20)
  set_tests_properties(msqld.stress PROPERTIES LABELS msqld TIMEOUT 600)
  # SIGKILL under writers and DDL, restarted: acknowledged commits kept
  # (docs/system-review.md, X-R5).
  add_test(NAME msqld.crash
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/crash_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/crash 6)
  set_tests_properties(msqld.crash PROPERTIES LABELS msqld TIMEOUT 600)
  # Malformed clients and binary parameters (docs/system-review.md, X-R6).
  add_test(NAME msqld.fuzz
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/fuzz 80)
  set_tests_properties(msqld.fuzz PROPERTIES LABELS msqld TIMEOUT 900)
  # At the process's limits: descriptors, max_connections, file size
  # (docs/system-review.md, X-R7).
  add_test(NAME msqld.resources
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/resources_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/resources)
  set_tests_properties(msqld.resources PROPERTIES LABELS msqld TIMEOUT 600)
  # Sessions' stores: their files, a crash's left removed at the restart, no
  # barrier on them (docs/session-store-design.md, SS-L1, SS-L5).
  add_test(NAME msqld.session_store
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/session_store_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/session_store
            $<TARGET_FILE:msql>)
  set_tests_properties(msqld.session_store PROPERTIES LABELS msqld TIMEOUT 300)
endif()
find_program(MSQLD_PSQL psql)
if (MSQLD_PYTHON)
  # msql's remote connections: against msqld, and against a temporary
  # PostgreSQL cluster when its server is installed.
  add_test(NAME msqld.msql_remote
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/msql_remote_test.py $<TARGET_FILE:msqld> $<TARGET_FILE:msql>
            "${MSQLD_PSQL}" ${CMAKE_CURRENT_BINARY_DIR}/msql_remote)
  set_tests_properties(msqld.msql_remote PROPERTIES LABELS "msqld;msql" TIMEOUT 300)
endif()
if (MSQLD_PYTHON)
  # PostgreSQL's pg_dump (17 or later), pg_restore and pg_dumpall against
  # msqld: a dump restored into a new database dumps the same, and a temporary
  # PostgreSQL cluster's dump restores into msqld (docs/sql-pg-dump-design.md);
  # skipped without them.
  add_test(NAME msqld.pg_dump
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/pg_dump_test.py $<TARGET_FILE:msqld> ${CMAKE_CURRENT_BINARY_DIR}/pg_dump
            ${CMAKE_CURRENT_SOURCE_DIR}/pg_dump_schema.sql)
  set_tests_properties(msqld.pg_dump PROPERTIES LABELS msqld TIMEOUT 600 SKIP_RETURN_CODE 77)
endif()
if (MSQLD_PSQL AND MSQLD_PYTHON)
  add_test(NAME msqld.psql
    COMMAND ${MSQLD_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/psql_test.py $<TARGET_FILE:msqld> ${MSQLD_PSQL}
            ${CMAKE_SOURCE_DIR}/tests/msql/formats.sql ${CMAKE_SOURCE_DIR}/tests/msql/formats.expected)
  set_tests_properties(msqld.psql PROPERTIES LABELS msqld TIMEOUT 300)
endif()
