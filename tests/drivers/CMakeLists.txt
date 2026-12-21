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

# The stock drivers against msqld and against PostgreSQL (docs/msql-design.md,
# M-e), label `drivers`: drivers.psycopg, drivers.asyncpg, drivers.node-pg,
# drivers.pgjdbc; drivers.pg-boss, a job queue over node-postgres
# (docs/sql-pgboss-design.md, PB6). The drivers come from tests/drivers/setup.sh into the build
# directory's `drivers` (downloads: run once by hand); without them the tests
# are skipped.

if (NOT TARGET msqld)
  return()
endif()
find_program(DRIVERS_PYTHON python3)
if (NOT DRIVERS_PYTHON)
  return()
endif()
foreach (driver psycopg asyncpg node-pg pg-boss pgjdbc pgjdbc-meta)
  add_test(NAME drivers.${driver}
    COMMAND ${DRIVERS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:msqld> ${CMAKE_BINARY_DIR}/drivers ${driver}
            ${CMAKE_CURRENT_BINARY_DIR}/${driver})
  set_tests_properties(drivers.${driver} PROPERTIES LABELS "drivers;msqld" TIMEOUT 600 SKIP_RETURN_CODE 77)
endforeach()
