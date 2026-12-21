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

# Builds a fixture store with MAKE_STORE (kind KIND) at STORE, runs DATASCOPE with
# ARGS and stdin from INPUT, both with @STORE@ replaced by the store's path, and
# compares stdout with EXPECTED (-DUPDATE=1 rewrites it). The store is removed afterwards, also on failure.

file(REMOVE ${STORE} ${STORE}-lock)
# A SQL database (SQL_SCRIPT): made by msql running the script on it.
if (DEFINED SQL_SCRIPT)
  set(make_cmd ${MAKE_STORE} --db ${STORE} -v ON_ERROR_STOP=1 -f ${SQL_SCRIPT})
else()
  set(make_cmd ${MAKE_STORE} ${KIND} ${STORE})
endif()
execute_process(
  COMMAND ${make_cmd}
  OUTPUT_QUIET
  RESULT_VARIABLE rc
  ERROR_VARIABLE errors
)
if (NOT rc EQUAL 0)
  file(REMOVE ${STORE} ${STORE}-lock)
  message(FATAL_ERROR "the fixture store was not built (${rc}):\n${errors}")
endif()

file(READ ${INPUT} input)
string(REPLACE "@STORE@" "${STORE}" input "${input}")
set(input_file ${STORE}.input)
file(WRITE ${input_file} "${input}")

set(args)
foreach(a IN LISTS ARGS)
  string(REPLACE "@STORE@" "${STORE}" a "${a}")
  list(APPEND args "${a}")
endforeach()

execute_process(
  COMMAND ${DATASCOPE} ${args}
  INPUT_FILE ${input_file}
  OUTPUT_VARIABLE actual
  ERROR_VARIABLE errors
  RESULT_VARIABLE rc
)
file(REMOVE ${STORE} ${STORE}-lock ${input_file})

if (NOT rc EQUAL 0)
  message(FATAL_ERROR "datascope exited with ${rc}\nstdout:\n${actual}\nstderr:\n${errors}")
endif()
if (UPDATE)
  # cmake -DUPDATE=1 ... rewrites EXPECTED from this run (ctest -V shows the command).
  string(REPLACE "${STORE}" "@STORE@" actual "${actual}")
  file(WRITE ${EXPECTED} "${actual}")
  return()
endif()
file(READ ${EXPECTED} expected)
string(REPLACE "@STORE@" "${STORE}" expected "${expected}")
if (NOT actual STREQUAL expected)
  message(FATAL_ERROR "output differs from ${EXPECTED}\n--- expected\n${expected}\n--- actual\n${actual}\n--- stderr\n${errors}")
endif()
