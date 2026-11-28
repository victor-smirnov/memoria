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

# The metaprogramming spikes (docs/metaprogramming-prototype.md). The hybrid
# profile spike (no reflection) builds with any compiler; the reflection
# spikes need GCC 16 with -freflection and are built only by it (the gcc-dev
# preset). Each program checks its claims with static_assert, so building it
# is the test; running it prints what it computed. The error demos are
# tests too: each compiles a file with -DSPIKE_ERROR=N, must fail, and its
# diagnostic must contain the expected sentence.

set(META_SPIKE_INCLUDES
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/containers-api/include
    ${CMAKE_SOURCE_DIR}/containers/include
)

function(meta_spike name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE Core)
    target_include_directories(${name} PRIVATE ${META_SPIKE_INCLUDES}
        $<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>)
    set_target_properties(${name} PROPERTIES CXX_STANDARD 26)
    target_compile_options(${name} PRIVATE ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 60 LABELS "spike")
endfunction()

# A test that compiles `source` with -DSPIKE_ERROR=`n` and expects the
# compile to fail with `regex` in its output.
function(meta_spike_error_test target source n regex)
    set(test ${target}_error_${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DSPIKE_ERROR=${n}
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:${target},INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:${target},COMPILE_DEFINITIONS>,PREPEND,-D>"
            "$<TARGET_PROPERTY:${target},COMPILE_OPTIONS>"
            ${CMAKE_CURRENT_SOURCE_DIR}/${source}
        COMMAND_EXPAND_LISTS)
    set_tests_properties(${test} PROPERTIES TIMEOUT 120 LABELS "spike" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

meta_spike(meta_profile_hybrid_spike hybrid/profile_hybrid_spike.cpp)
target_compile_definitions(meta_profile_hybrid_spike PRIVATE MMA_ICU_CXX_NS=icu)
meta_spike_error_test(meta_profile_hybrid_spike hybrid/profile_hybrid_spike.cpp 1 "did you mean 'block_id'")

if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16)
    meta_spike(meta_profile_reflection_spike reflection/profile_spike.cpp -freflection)
    meta_spike(meta_map_layout_spike reflection/map_layout_spike.cpp -freflection)
    meta_spike(meta_parts_spike reflection/parts_spike.cpp -freflection)
    foreach(t meta_profile_reflection_spike meta_map_layout_spike)
        target_compile_definitions(${t} PRIVATE MMA_ICU_CXX_NS=icu)
    endforeach()

    meta_spike_error_test(meta_profile_reflection_spike reflection/profile_spike.cpp 1 "did you mean 'block_id'")
    meta_spike_error_test(meta_profile_reflection_spike reflection/profile_spike.cpp 2 "no slot 'interfac' in 'store'")
    meta_spike_error_test(meta_profile_reflection_spike reflection/profile_spike.cpp 4 "missing slots: block_id, store.interface")
    meta_spike_error_test(meta_map_layout_spike reflection/map_layout_spike.cpp 1 "must have SUM search type")
    meta_spike_error_test(meta_parts_spike reflection/parts_spike.cpp 1 "defined by two parts: FindPart and FastFindPart")
else()
    message(STATUS "Meta spikes: the reflection spikes need GCC 16 (-freflection); only the hybrid one is built")
endif()
