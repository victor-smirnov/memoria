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

# msql -X -f SCRIPT in WORKDIR (made empty): its stdout against the script's
# .expected. -DUPDATE=1 writes the .expected from this run (the .msql scripts';
# the .sql scripts' are psql's: tests/msql/psql-oracle.sh).

file(REMOVE_RECURSE ${WORKDIR})
file(MAKE_DIRECTORY ${WORKDIR})
string(REGEX REPLACE "\\.(sql|msql)$" ".expected" expected_file ${SCRIPT})
execute_process(
  COMMAND ${MSQL} -X -f ${SCRIPT}
  WORKING_DIRECTORY ${WORKDIR}
  OUTPUT_VARIABLE actual
  ERROR_VARIABLE errors
  RESULT_VARIABLE rc
)
file(REMOVE_RECURSE ${WORKDIR})
if (NOT rc EQUAL 0)
  message(FATAL_ERROR "msql exited with ${rc}\nstdout:\n${actual}\nstderr:\n${errors}")
endif()
if (UPDATE)
  file(WRITE ${expected_file} "${actual}")
  return()
endif()
file(READ ${expected_file} expected)
if (NOT actual STREQUAL expected)
  file(WRITE ${WORKDIR}.actual "${actual}")
  message(FATAL_ERROR "msql's output differs from ${expected_file} (the actual: ${WORKDIR}.actual)\n--- stderr\n${errors}")
endif()
