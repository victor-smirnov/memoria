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

# msql against psql (docs/msql-design.md, M5): each *.sql run by msql, its
# stdout compared with psql's (*.expected, written by psql-oracle.sh); label
# `msql`. The *.msql scripts are msql's own (meta-commands psql answers
# otherwise): their expected outputs are msql's, reviewed.

file(GLOB MSQL_TEST_SCRIPTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.sql ${CMAKE_CURRENT_SOURCE_DIR}/*.msql)
foreach(file ${MSQL_TEST_SCRIPTS})
  get_filename_component(name ${file} NAME_WE)
  get_filename_component(ext ${file} EXT)
  string(REPLACE "." "" ext ${ext})
  add_test(NAME msql.${ext}.${name}
    COMMAND ${CMAKE_COMMAND}
      -DMSQL=$<TARGET_FILE:msql>
      -DSCRIPT=${file}
      -DWORKDIR=${CMAKE_CURRENT_BINARY_DIR}/${name}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/run.cmake)
  set_tests_properties(msql.${ext}.${name} PROPERTIES LABELS msql TIMEOUT 300)
endforeach()

# msql on a terminal: a pseudo-terminal driven by Python (pty_session.py).
find_program(MSQL_PYTHON python3)
if (MSQL_PYTHON)
  add_test(NAME msql.terminal
    COMMAND ${MSQL_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/pty_session.py $<TARGET_FILE:msql> ${CMAKE_CURRENT_BINARY_DIR}/terminal)
  set_tests_properties(msql.terminal PROPERTIES LABELS msql TIMEOUT 120)
endif()
