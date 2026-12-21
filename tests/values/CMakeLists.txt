# Values through every client (docs/sql-testing-plan.md, V4), label `values`:
# tests/values/run.py writes matrix.tsv's values through each client there is
# (psql, msql, psycopg, asyncpg, node-postgres, pgjdbc, the C API, the Python,
# Node and Java packages) against msqld or embedded, and compares the lines
# with the same client's (or its stock driver's) against a temporary PostgreSQL
# cluster; a difference not listed in expected.txt fails, as one listed that is
# now the same. The drivers come from tests/drivers/setup.sh; without
# PostgreSQL's server the test is skipped.

if (NOT TARGET msqld)
  return()
endif()
find_program(VALUES_PYTHON python3)
if (NOT VALUES_PYTHON)
  return()
endif()
add_test(NAME values.matrix
  COMMAND ${VALUES_PYTHON} -I ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:msqld> ${CMAKE_BINARY_DIR}
          ${CMAKE_CURRENT_BINARY_DIR}/work --report ${CMAKE_CURRENT_BINARY_DIR}/report.md)
set_tests_properties(values.matrix PROPERTIES LABELS "values;msqld" TIMEOUT 900 SKIP_RETURN_CODE 77)
