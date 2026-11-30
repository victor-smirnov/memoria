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

# Runs one golden check (tests/golden/README.md) as `cmake -P`:
#
#   -DWHAT=dump  -DDUMP=<golden_dump> -DFILES=<a;b>   the type dump
#   -DWHAT=mbt   -DMBT=<mbt> -DARGS_FILE=<file> -DCOMPILER=<id version>
#                                                      MBT's outputs and --explain
#
# and -DGOLDEN=<dir in the source tree> -DWORK=<scratch dir in the build>
# -DMODE=compare|update. compare fails on the first difference; update
# writes the golden files. Lines starting with '#' are not compared.

cmake_minimum_required(VERSION 3.22)

foreach(v WHAT GOLDEN WORK MODE)
  if (NOT DEFINED ${v})
    message(FATAL_ERROR "golden.cmake: ${v} is not set")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# Compares or updates one file; `actual` is a path under WORK.
function(golden_file name actual)
  set(golden "${GOLDEN}/${name}")
  if (MODE STREQUAL "update")
    get_filename_component(dir "${golden}" DIRECTORY)
    file(MAKE_DIRECTORY "${dir}")
    file(COPY_FILE "${actual}" "${golden}")
    message(STATUS "golden: wrote ${golden}")
    return()
  endif()

  if (NOT EXISTS "${golden}")
    message(FATAL_ERROR "golden: ${golden} does not exist; run the golden-update target")
  endif()
  file(READ "${golden}" g)
  file(READ "${actual}" a)
  string(REGEX REPLACE "(^|\n)#[^\n]*" "\\1" g "${g}")
  string(REGEX REPLACE "(^|\n)#[^\n]*" "\\1" a "${a}")
  if (g STREQUAL a)
    message(STATUS "golden: ${name} equal")
    return()
  endif()

  file(WRITE "${actual}.golden-data" "${g}")
  file(WRITE "${actual}.actual-data" "${a}")
  # The diff goes to the test's output as it is; ctest shows it on failure.
  execute_process(COMMAND diff -u --label golden/${name} --label actual/${name}
    "${actual}.golden-data" "${actual}.actual-data")
  message(FATAL_ERROR "golden: ${name} differs (diff above; comment lines are not compared)\n"
    "golden file: ${golden}\nactual file: ${actual}\n"
    "If the change is intended, run: cmake --build --preset <preset> --target golden-update")
endfunction()


if (WHAT STREQUAL "dump")
  execute_process(COMMAND "${DUMP}" "${WORK}" RESULT_VARIABLE rc INPUT_FILE /dev/null)
  if (NOT rc EQUAL 0)
    message(FATAL_ERROR "golden: ${DUMP} failed: ${rc}")
  endif()
  foreach(f ${FILES})
    golden_file(${f} "${WORK}/${f}")
  endforeach()

elseif (WHAT STREQUAL "mbt")
  # The build's MBT arguments (the profile switches), with outputs under WORK.
  file(STRINGS "${ARGS_FILE}" args)
  set(out "${WORK}/out")
  set(list_file "${out}/generated/instances.cmake")

  execute_process(COMMAND "${MBT}" --output "${out}" --cmake "${list_file}" ${args}
    RESULT_VARIABLE rc OUTPUT_VARIABLE log ERROR_VARIABLE log INPUT_FILE /dev/null)
  if (NOT rc EQUAL 0)
    message(FATAL_ERROR "golden: mbt failed: ${rc}\n${log}")
  endif()

  # Every file MBT wrote, with its text; absolute output paths become @BUILD@.
  file(GLOB_RECURSE outputs RELATIVE "${out}" "${out}/*")
  list(SORT outputs)
  set(text "# MBT built by ${COMPILER}. Every file of a run, sorted by path, each after a line '=== <path>'.\n")
  foreach(f ${outputs})
    file(READ "${out}/${f}" t)
    string(REPLACE "${out}" "@BUILD@" t "${t}")
    string(APPEND text "=== ${f}\n${t}")
  endforeach()
  file(WRITE "${WORK}/outputs.txt" "${text}")

  # mbt --explain of a core instance and of a rule-made one.
  set(explain "# mbt --explain, MBT built by ${COMPILER}.\n")
  foreach(f MapBigIntVarchar_CowProfile_.cpp MapUID256CowBlockIDUID64_CowLiteProfile_.cpp)
    execute_process(COMMAND "${MBT}" ${args} --explain ${f}
      RESULT_VARIABLE rc OUTPUT_VARIABLE e ERROR_VARIABLE e INPUT_FILE /dev/null)
    if (NOT rc EQUAL 0)
      message(FATAL_ERROR "golden: mbt --explain ${f} failed: ${rc}\n${e}")
    endif()
    string(APPEND explain "${e}")
  endforeach()
  file(WRITE "${WORK}/explain.txt" "${explain}")

  golden_file(mbt/outputs.txt "${WORK}/outputs.txt")
  golden_file(mbt/explain.txt "${WORK}/explain.txt")

else()
  message(FATAL_ERROR "golden.cmake: unknown WHAT '${WHAT}'")
endif()
