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

# The Datalog corpus (souffle/README.md): a test per directory.

file(GLOB MEMORIA_DATALOG_CASES CONFIGURE_DEPENDS LIST_DIRECTORIES true ${CMAKE_CURRENT_SOURCE_DIR}/souffle/*)
foreach(dir ${MEMORIA_DATALOG_CASES})
  if(NOT IS_DIRECTORY ${dir})
    continue()
  endif()
  get_filename_component(name ${dir} NAME)
  set(facts ${dir})
  if(IS_DIRECTORY ${dir}/facts)
    set(facts ${dir}/facts)
  endif()
  add_test(NAME datalog.souffle.${name}
           COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --expect ${dir})
  set_tests_properties(datalog.souffle.${name} PROPERTIES LABELS datalog TIMEOUT 300)
  # The incremental mode's law on the program (docs/sql-engine-design.md, 8.2, I5).
  add_test(NAME datalog-dbsp.souffle.${name} COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --dbsp-check 1)
  set_tests_properties(datalog-dbsp.souffle.${name} PROPERTIES LABELS datalog-dbsp TIMEOUT 300)
  if(MEMORIA_SQL_JIT)
    # The same program with every rule compiled (docs/sql-engine-design.md, 9.1, J6).
    add_test(NAME datalog-jit.souffle.${name}
             COMMAND mdatalog ${dir}/${name}.dl -F ${facts} --expect ${dir})
    set_tests_properties(datalog-jit.souffle.${name} PROPERTIES LABELS datalog-jit TIMEOUT 300
                         ENVIRONMENT MEMORIA_SQL_JIT=on)
  endif()
endforeach()
