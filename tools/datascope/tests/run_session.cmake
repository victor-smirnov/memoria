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

# Runs DATASCOPE with ARGS (a list), stdin from INPUT, and compares its stdout with
# the file EXPECTED. cmake -P script, so the test needs no shell.

execute_process(
  COMMAND ${DATASCOPE} ${ARGS}
  INPUT_FILE ${INPUT}
  OUTPUT_VARIABLE actual
  ERROR_VARIABLE errors
  RESULT_VARIABLE rc
)
if (NOT rc EQUAL 0)
  message(FATAL_ERROR "datascope exited with ${rc}\nstderr:\n${errors}")
endif()
file(READ ${EXPECTED} expected)
if (NOT actual STREQUAL expected)
  message(FATAL_ERROR "output differs from ${EXPECTED}\n--- expected\n${expected}\n--- actual\n${actual}\n--- stderr\n${errors}")
endif()
