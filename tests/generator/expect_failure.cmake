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

# Runs a program that must fail with a message (cmake -P):
#
#   -DPROGRAM=<exe> "-DARGS=<a;b>" "-DEXPECT=<the message, literally>"
#
# The test fails if the program exits with 0 or its standard error does not
# contain EXPECT.

cmake_minimum_required(VERSION 3.22)

execute_process(COMMAND "${PROGRAM}" ${ARGS}
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err INPUT_FILE /dev/null)

if (rc EQUAL 0)
  message(FATAL_ERROR "${PROGRAM} ${ARGS} succeeded; it must fail with:\n${EXPECT}\nOutput:\n${out}")
endif()
string(FIND "${err}" "${EXPECT}" at)
if (at EQUAL -1)
  message(FATAL_ERROR "${PROGRAM} ${ARGS} failed (${rc}) without the expected message.\n"
    "Expected:\n${EXPECT}\nStandard error:\n${err}")
endif()
message(STATUS "failed as expected (${rc}): ${err}")
