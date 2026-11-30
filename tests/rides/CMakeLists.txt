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

# Compile-fail tests of the ride checker (docs/btfl-rides-design.md,
# "Item 2: done", "Item 3: done"): rides_errors.cpp with RIDES_ERROR=n must
# fail with the checker's message; without it, it compiles.

add_executable(rides_errors rides_errors.cpp)
target_link_libraries(rides_errors PRIVATE Containers)
target_include_directories(rides_errors PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/containers-api/include
    ${CMAKE_SOURCE_DIR}/containers/include
    ${CMAKE_SOURCE_DIR}/stores/include
    ${CMAKE_SOURCE_DIR}/stores-api/include
    $<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(rides_errors PRIVATE MMA_ICU_CXX_NS=icu)
target_compile_options(rides_errors PRIVATE -freflection)
add_test(NAME rides.errors.none COMMAND rides_errors)
set_tests_properties(rides.errors.none PROPERTIES TIMEOUT 60 LABELS "rides")

function(rides_error_test n regex)
    set(test rides.errors.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DRIDES_ERROR=${n}
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:rides_errors,INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:rides_errors,COMPILE_DEFINITIONS>,PREPEND,-D>"
            "$<TARGET_PROPERTY:rides_errors,COMPILE_OPTIONS>"
            ${CMAKE_CURRENT_SOURCE_DIR}/rides_errors.cpp
        COMMAND_EXPAND_LISTS)
    # Matched against the whole output: a file that compiles has none.
    set_tests_properties(${test} PROPERTIES TIMEOUT 180 LABELS "rides" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

rides_error_test(1 "ride 'e1': guide: max\\(stream 3, substream 1, column 0\\): unknown path: no stream 3, the layout has 1 streams")
rides_error_test(2 "ride 'e2': side accumulator 0: sum\\(stream 0, substream 2, column 0\\): branches do not index it: the leaf struct memoria::PackedDataTypeBuffer<.*UNORDERED> > has no indexes, and its branch struct is memoria::PackedEmptyStruct<memoria::BigInt, memoria::PkdSearchType::MAX>")
rides_error_test(3 "ride 'e3': guide count\\(stream 0, substream 1, symbol 1\\) >= target: ge has no lowering for COUNT; a COUNT guide reaches a rank \\(reaches\\)")
rides_error_test(4 "ride 'e4': guide max\\(stream 0, substream 1, column 0\\) >= target from a position forward: MAX structs have no start-relative search \\(.* answers find_fw_ge/gt from its first child only\\); a MAX guide starts from the root")
rides_error_test(5 "ride 'e5': guide: count\\(stream 0, substream 1, symbol 2\\): the leaf struct memoria::PkdAllocationMap<memoria::PkdAllocationMapTypes> \\(allocation map\\) has no search_bw for COUNT; the guide selects with it")
rides_error_test(6 "ride 'e6': guide any_of\\(count\\(structure, symbol 0\\), size\\(stream 1\\), target\\): its measures are in streams 2 and 1; a leaf position is in one stream")
rides_error_test(7 "ride 'e7': guide size\\(stream 0\\) > target: an uptree prefix searches nothing; its guide must be leftmost")
rides_error_test(8 "sequence 'e8', step 1: its target reads side accumulator 1 of step 0, which has 0 side accumulators")
rides_error_test(9 "sequence 'e9', step 1: it takes nothing from step 0: it starts from the root and its target is an argument; run it as a ride of its own")
