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

# --expect sees a tuple whose text is empty: it passes with the empty line and
# fails without it (M-R20).
set(dir ${CMAKE_CURRENT_SOURCE_DIR}/expect_empty)
add_test(NAME datalog.expect.empty_line COMMAND mdatalog ${dir}/empty.dl -F ${dir} --expect ${dir})
add_test(NAME datalog.expect.empty_line_missing COMMAND mdatalog ${dir}/empty.dl -F ${dir} --expect ${dir}/missing)
set_tests_properties(datalog.expect.empty_line datalog.expect.empty_line_missing PROPERTIES LABELS datalog TIMEOUT 60)
set_tests_properties(datalog.expect.empty_line_missing PROPERTIES WILL_FAIL TRUE)

# V7 (docs/sql-engine-design.md, 5.2.1): random programs against Soufflé and the
# DBSP law on each, a short run; long runs by hand (dldiff.py --seeds A:B).
find_program(DLDIFF_PYTHON python3)
find_program(DLDIFF_SOUFFLE souffle)
if(DLDIFF_PYTHON AND DLDIFF_SOUFFLE)
  add_test(NAME dldiff
           COMMAND ${DLDIFF_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/dldiff.py --mdatalog $<TARGET_FILE:mdatalog>
                   --souffle ${DLDIFF_SOUFFLE} --seeds 1:200)
  set_tests_properties(dldiff PROPERTIES LABELS "datalog;dldiff" TIMEOUT 900)
endif()
