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

# Golden snapshots of what the metaprogramming produces today (README.md
# here). Tests golden.types and golden.mbt compare the build with the files
# in this directory; the golden-update target rewrites them.

add_executable(golden_dump
    golden_dump_main.cpp
    golden_dump_cow.cpp
    golden_dump_cow_lite.cpp
    golden_dump_no_cow.cpp
    golden_dump_rides.cpp
)
target_link_libraries(golden_dump PRIVATE AppInit Stores Containers)

set(GOLDEN_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(GOLDEN_WORK ${CMAKE_CURRENT_BINARY_DIR})
set(GOLDEN_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/golden.cmake)

set(GOLDEN_DUMP_FILES typehash.txt ctrtf.txt profiles.txt layouts.txt describe.txt rides.txt)
string(REPLACE ";" "\\;" GOLDEN_DUMP_FILES_ARG "${GOLDEN_DUMP_FILES}")

# MBT's profile switches as the build passes them, one per line; the test
# chooses the output folders.
list(JOIN MBT_PROFILE_ARGS "\n" GOLDEN_MBT_ARGS_TEXT)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/mbt-args.txt "${GOLDEN_MBT_ARGS_TEXT}\n")
set(GOLDEN_MBT_COMPILER "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")

function(golden_command var mode what)
    set(${var}
        ${CMAKE_COMMAND} -DMODE=${mode} -DWHAT=${what}
            -DGOLDEN=${GOLDEN_DIR} -DWORK=${GOLDEN_WORK}/${what}-${mode}
            -DDUMP=$<TARGET_FILE:golden_dump> "-DFILES=${GOLDEN_DUMP_FILES_ARG}"
            -DMBT=${MBT_EXECUTABLE} -DARGS_FILE=${CMAKE_CURRENT_BINARY_DIR}/mbt-args.txt
            "-DCOMPILER=${GOLDEN_MBT_COMPILER}"
            -P ${GOLDEN_SCRIPT}
        PARENT_SCOPE)
endfunction()

golden_command(types_compare compare dump)
golden_command(mbt_compare compare mbt)
add_test(NAME golden.types COMMAND ${types_compare})
add_test(NAME golden.mbt COMMAND ${mbt_compare})
set_tests_properties(golden.types PROPERTIES TIMEOUT 120 LABELS "golden")
set_tests_properties(golden.mbt PROPERTIES TIMEOUT 300 LABELS "golden")

golden_command(types_update update dump)
golden_command(mbt_update update mbt)
add_custom_target(golden-update
    COMMAND ${types_update}
    COMMAND ${mbt_update}
    DEPENDS golden_dump mbt-tool
    COMMENT "Writing the golden files in ${GOLDEN_DIR}"
    VERBATIM
    USES_TERMINAL
)
