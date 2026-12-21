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

# Copies FIXTURE to WORK, runs KB on WORK with each line of COMMANDS (its
# arguments, separated by spaces; '#' lines are comments), and compares the
# transcript (each command, its stdout and stderr, its exit status) with
# EXPECTED. With UPDATE=1 it writes EXPECTED instead. A date and a commit are
# fixed, so stamps are reproducible.

file(REMOVE_RECURSE ${WORK})
file(COPY ${FIXTURE}/ DESTINATION ${WORK})

file(STRINGS ${COMMANDS} lines)
set(transcript "")
foreach(line IN LISTS lines)
  if (line STREQUAL "" OR line MATCHES "^#")
    continue()
  endif()
  separate_arguments(args UNIX_COMMAND "${line}")
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E env KB_TODAY=2026-01-02 KB_HEAD=abcdef012 ${KB} --root ${WORK} ${args}
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    RESULT_VARIABLE rc
  )
  string(APPEND transcript "$ kb ${line}\n${out}${err}[exit ${rc}]\n\n")
endforeach()

if (UPDATE)
  file(WRITE ${EXPECTED} "${transcript}")
  return()
endif()
file(READ ${EXPECTED} expected)
if (NOT transcript STREQUAL expected)
  message(FATAL_ERROR "the transcript differs from ${EXPECTED}\n--- expected\n${expected}\n--- actual\n${transcript}")
endif()
