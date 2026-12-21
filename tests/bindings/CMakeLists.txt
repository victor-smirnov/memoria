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

# The language packages (docs/sql-capi-design.md, F5), label `bindings`: one
# program per language run embedded (memory, file) and through its stock
# driver against msqld and PostgreSQL, the outputs the same. The stock drivers
# come from tests/drivers/setup.sh; without them the tests are skipped.

if (NOT TARGET msqld)
  return()
endif()
find_program(BINDINGS_PYTHON python3)
if (NOT BINDINGS_PYTHON)
  return()
endif()
foreach (lang python node java)
  if (TARGET memoria_sql_${lang})
    add_test(NAME bindings.${lang}
      COMMAND ${BINDINGS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/run.py ${lang} $<TARGET_FILE:msqld> ${CMAKE_BINARY_DIR}/drivers
              ${CMAKE_BINARY_DIR}/bindings/${lang} ${CMAKE_CURRENT_BINARY_DIR}/${lang})
    set_tests_properties(bindings.${lang} PROPERTIES LABELS "bindings;msqld" TIMEOUT 600 SKIP_RETURN_CODE 77)
  endif()
endforeach()
