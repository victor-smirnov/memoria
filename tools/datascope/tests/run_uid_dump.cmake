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

# A block UID quoted from one process resolves the same node in another: builds a
# memory store fixture at STORE with MAKE_STORE, reads a leaf's block_uid with one
# DATASCOPE run, dumps the node by that UID in two more runs, and checks that both
# dumps name the UID and are the same text. The store is removed afterwards.

file(REMOVE ${STORE})
execute_process(COMMAND ${MAKE_STORE} memory ${STORE} RESULT_VARIABLE rc ERROR_VARIABLE errors)
if (NOT rc EQUAL 0)
  file(REMOVE ${STORE})
  message(FATAL_ERROR "the fixture store was not built (${rc}):\n${errors}")
endif()

execute_process(
  COMMAND ${DATASCOPE} open s=${STORE} -f csv -e "SELECT block_uid, block_id FROM nodes WHERE store_id = 's' AND is_leaf = 1 ORDER BY block_uid LIMIT 1"
  OUTPUT_VARIABLE rows ERROR_VARIABLE errors RESULT_VARIABLE rc)
if (NOT rc EQUAL 0)
  file(REMOVE ${STORE})
  message(FATAL_ERROR "the query failed (${rc}):\n${errors}")
endif()
string(REGEX MATCH "\n([^,\n]+),([^\n]+)" m "${rows}")
set(uid "${CMAKE_MATCH_1}")
set(first_id "${CMAKE_MATCH_2}")
if (uid STREQUAL "")
  file(REMOVE ${STORE})
  message(FATAL_ERROR "no block_uid in:\n${rows}")
endif()

foreach(run a b)
  execute_process(COMMAND ${DATASCOPE} dump ${STORE} ${uid}
    OUTPUT_VARIABLE dump_${run} ERROR_VARIABLE errors RESULT_VARIABLE rc)
  if (NOT rc EQUAL 0)
    file(REMOVE ${STORE})
    message(FATAL_ERROR "datascope dump ${uid} failed (${rc}):\n${errors}")
  endif()
endforeach()
file(REMOVE ${STORE})

# The first line names the block id of this run and the UID; the dump after it is
# the same in both runs.
foreach(run a b)
  string(FIND "${dump_${run}}" "\n" eol)
  string(SUBSTRING "${dump_${run}}" 0 ${eol} head_${run})
  string(SUBSTRING "${dump_${run}}" ${eol} -1 body_${run})
  string(FIND "${head_${run}}" "(uid ${uid})" at)
  if (at EQUAL -1)
    message(FATAL_ERROR "the dump does not name the UID ${uid}:\n${head_${run}}")
  endif()
endforeach()
if (NOT body_a STREQUAL body_b)
  message(FATAL_ERROR "two dumps of ${uid} differ\n--- first\n${dump_a}\n--- second\n${dump_b}")
endif()
string(FIND "${body_a}" "LEAF" at)
if (at EQUAL -1)
  message(FATAL_ERROR "the dump is not a node dump:\n${dump_a}")
endif()
string(FIND "${body_a}" " REFERENCES " at)
if (NOT at EQUAL -1)
  message(FATAL_ERROR "a memory store dump shows REFERENCES:\n${dump_a}")
endif()
message(STATUS "uid ${uid}: block ${first_id} in the query run; ${head_a}; ${head_b}")
