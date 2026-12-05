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

# The error paths of the profile descriptions (containers-api/include/
# memoria/profiles). profile_errors.cpp compiles as it is (test
# profiles.errors.none runs it); each profiles.errors.N test compiles it with
# -DPROFILE_ERROR=N, must fail, and the diagnostic must contain the message.

add_executable(profile_errors profile_errors.cpp)
target_link_libraries(profile_errors PRIVATE ContainersApi)
# Given here and not only through ContainersApi, so that the compile-only
# tests below, which read these target properties, get them too.
target_include_directories(profile_errors PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/containers-api/include
    ${CMAKE_SOURCE_DIR}/containers/include
    $<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(profile_errors PRIVATE MMA_ICU_CXX_NS=icu)
target_compile_options(profile_errors PRIVATE -freflection)
add_test(NAME profiles.errors.none COMMAND profile_errors)
set_tests_properties(profiles.errors.none PROPERTIES TIMEOUT 60 LABELS "profiles")

function(profile_error_test n regex)
    set(test profiles.errors.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DPROFILE_ERROR=${n}
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:profile_errors,INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:profile_errors,COMPILE_DEFINITIONS>,PREPEND,-D>"
            "$<TARGET_PROPERTY:profile_errors,COMPILE_OPTIONS>"
            ${CMAKE_CURRENT_SOURCE_DIR}/profile_errors.cpp
        COMMAND_EXPAND_LISTS)
    # The regex is matched against the whole output, so a test also fails if
    # the file compiles: then there is no output.
    set_tests_properties(${test} PROPERTIES TIMEOUT 120 LABELS "profiles" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

profile_error_test(1 "profile 'CowLiteProfile', path 'blokc_id': no slot 'blokc_id'; did you mean 'block_id'\\? \\(slots: name, type_hash, tag, api, cow, block_guid, block_id, block, store, implementation, service_containers\\)")
profile_error_test(2 "profile 'CowLiteProfile', path 'store.interfac': no slot 'interfac' in 'store'; did you mean 'interface'\\?")
profile_error_test(3 "profile 'CowProfile', path 'api.ctr_idd': no slot 'ctr_idd' in 'api'; did you mean 'ctr_id'\\?")
profile_error_test(4 "'memoria::profile_errors::NotAProfile' is not a registered profile \\(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp\\)")
profile_error_test(5 "'memoria::profile_errors::NotAProfile' is not a registered API profile \\(registered: CoreApiProfile;")
profile_error_test(6 "profile 'CowLiteProfile', path 'cow': the slot holds a value, not a type; use profile_value")
profile_error_test(7 "profile 'CowLiteProfile', path 'block_id': the slot holds a type, not a value; use profile_type")
profile_error_test(8 "profile 'Broken' is incomplete; missing slots: block_guid")
profile_error_test(9 "profile 'Broken': slot 'block' is derived as AbstractPage<block_id, api.snapshot_id>, but 'block_id' is not set")
profile_error_test(10 "profile 'Broken': slot 'store.interface' must hold a template, it holds memoria::ICowStore<memoria::CowLiteProfileT<> >")
profile_error_test(11 "profile 'Stray' refers to API profile 'CoreApiProfile', which is not in the registry \\(it is another description with the name of a registered one\\)")
profile_error_test(12 "profile 'CowProfile' has API profile 'CoreApiProfile', not 'OtherApiProfile'")
profile_error_test(13 "two profiles are named 'CowProfile'")
profile_error_test(14 "profile 'Broken', service_containers\\[0\\] \\(memoria::Map<memoria::UID256, block_idd>\\): profile 'Broken', path 'block_idd': no slot 'block_idd'; did you mean 'block_id'\\?")
profile_error_test(15 "API profile 'Repeated': binding 1 repeats binding 0: int to memoria::BigInt")
profile_error_test(16 "the API profile does not take this type as a value of the datatype")
