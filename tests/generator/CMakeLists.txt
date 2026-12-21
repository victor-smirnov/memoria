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

# The error paths of the container registry (memoria/generator). The
# compile-time ones: generator_errors.cpp compiles as it is (test
# generator.errors.none runs it); each generator.errors.N test compiles it
# with -DGENERATOR_ERROR=N, must fail, and the diagnostic must contain the
# message. tests/unit/generator_test.cpp checks the same messages at run
# time.

add_executable(generator_errors generator_errors.cpp)
target_link_libraries(generator_errors PRIVATE Containers)
target_compile_options(generator_errors PRIVATE -freflection)
add_test(NAME generator.errors.none COMMAND generator_errors)
set_tests_properties(generator.errors.none PROPERTIES TIMEOUT 60 LABELS "generator")

function(generator_error_test n regex)
    set(test generator.errors.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DGENERATOR_ERROR=${n}
            # The usage requirements of Containers, transitively.
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:Containers,INTERFACE_INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:Containers,INTERFACE_COMPILE_DEFINITIONS>,PREPEND,-D>"
            -freflection
            ${CMAKE_CURRENT_SOURCE_DIR}/generator_errors.cpp
        COMMAND_EXPAND_LISTS)
    # The regex is matched against the whole output, so a test also fails if
    # the file compiles: then there is no output.
    set_tests_properties(${test} PROPERTIES TIMEOUT 120 LABELS "generator" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

generator_error_test(1 "the container registry is not valid:\ncore_instances\\[1\\], 'memoria::generator_errors::NotAContainer': not a container of a registered kind \\(kinds: memoria::Map, memoria::Set, memoria::Vector, memoria::Multimap, memoria::AllocationMap, memoria::Sequence; the kinds are in memoria/generator/registry.hpp\\)")
generator_error_test(2 "two instances make MapUID256UID256_DupProfile_.cpp: core_instances\\[9\\], 'memoria::Map<memoria::UID256, memoria::UID256>', and profile 'DupProfile', service_containers\\[0\\], 'memoria::Map<memoria::UID256, memoria::UID256>'")
generator_error_test(3 "the profile switches are not valid:\nMEMORIA_DISABLED_PROFILES: profile 'NoCowProfil' is not in the profile registry; did you mean 'NoCowProfile'\\? \\(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp\\)")

# The run-time error paths of MBT: its command line names profiles and files.
function(mbt_error_test name expect)
    set(test generator.mbt.${name})
    add_test(NAME ${test}
        COMMAND ${CMAKE_COMMAND} -DPROGRAM=${MBT_EXECUTABLE} "-DARGS=${ARGN}" "-DEXPECT=${expect}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_failure.cmake)
    set_tests_properties(${test} PROPERTIES TIMEOUT 60 LABELS "generator")
endfunction()

mbt_error_test(unknown_profile
    "mbt: profile 'CowProfil' is not in the profile registry; did you mean 'CowProfile'? (registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp)"
    --disable CowProfil --explain MapBigIntVarchar_CowProfile_)
mbt_error_test(disabled_profile
    "mbt: MapBigIntVarchar_NoCowProfile_.cpp is an instance of profile 'NoCowProfile', which is disabled (MEMORIA_DISABLED_PROFILES, mbt --disable NoCowProfile)"
    --disable NoCowProfile --explain MapBigIntVarchar_NoCowProfile_)
mbt_error_test(unknown_file
    "mbt: no instance makes a file named 'MapBigIntVarchar_CowProfil_.cpp'"
    --explain MapBigIntVarchar_CowProfil_.cpp)
mbt_error_test(no_output
    "mbt: --output and --cmake are needed")
