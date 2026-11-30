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

# The B-tree container factory (containers/include/memoria/prototypes/bt/
# factory, docs/metaprogramming-design.md). The algorithms of its stages run
# at run time in tests/unit/factory_test.cpp; here are the tests that need the
# compiler.

add_executable(factory_layout_check layout_check.cpp)
set_target_properties(factory_layout_check PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
target_link_libraries(factory_layout_check PRIVATE Stores Containers)
add_test(NAME factory.layout.check COMMAND factory_layout_check)
set_tests_properties(factory.layout.check PROPERTIES TIMEOUT 60 LABELS "factory")

# The error paths: factory_errors.cpp compiles as it is (factory.errors.none
# runs it); each factory.errors.N test compiles it with -DFACTORY_ERROR=N,
# must fail, and the diagnostic must contain the message.
add_executable(factory_errors factory_errors.cpp)
target_link_libraries(factory_errors PRIVATE Containers)
# Given here and not only through Containers, so that the compile-only tests
# below, which read these target properties, get them too.
target_include_directories(factory_errors PRIVATE
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/containers-api/include
    ${CMAKE_SOURCE_DIR}/containers/include
    $<TARGET_PROPERTY:Logos::writ,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(factory_errors PRIVATE MMA_ICU_CXX_NS=icu)
target_compile_options(factory_errors PRIVATE -freflection)
add_test(NAME factory.errors.none COMMAND factory_errors)
set_tests_properties(factory.errors.none PROPERTIES TIMEOUT 60 LABELS "factory")

function(factory_error_test n regex)
    set(test factory.errors.${n})
    add_test(NAME ${test}
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only -DFACTORY_ERROR=${n}
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:factory_errors,INCLUDE_DIRECTORIES>,PREPEND,-I>"
            "$<LIST:TRANSFORM,$<TARGET_PROPERTY:factory_errors,COMPILE_DEFINITIONS>,PREPEND,-D>"
            "$<TARGET_PROPERTY:factory_errors,COMPILE_OPTIONS>"
            ${CMAKE_CURRENT_SOURCE_DIR}/factory_errors.cpp
        COMMAND_EXPAND_LISTS)
    # The regex is matched against the whole output, so a test also fails if
    # the file compiles: then there is no output.
    set_tests_properties(${test} PROPERTIES TIMEOUT 180 LABELS "factory" PASS_REGULAR_EXPRESSION "${regex}")
endfunction()

factory_error_test(1 "NoStreamSize: stream 0, group 0: the first packed struct of a stream must have SUM search type, memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > has MAX; prepend StreamSize \\(PackedSizedStruct\\)")
factory_error_test(2 "MixedGroup: stream 0, group 0: packed structs of one group must have the same search type, memoria::PackedSizedStruct<long int, 1, memoria::PkdSearchType::SUM> has SUM and memoria::PackedDataTypeBuffer<.*> has MAX")
factory_error_test(3 "NotPacked: stream 0, group 1: long int is not a packed struct \\(no PackedStructTraits\\)")
factory_error_test(4 "no ContainerSpec for memoria::factory_errors::NoSpec; a container is described by a specialization of memoria::bt::factory::ctr_spec")
factory_error_test(5 "container 'memoria::Map<memoria::BigInt, memoria::Varchar>': no parameter 'kye'; did you mean 'key'\\? \\(parameters: key, value\\)")
factory_error_test(6 "NotATemplate: stream 0: the branch struct factory memoria::factory_errors::KeyStruct .* is not a class template")

# The assembly (factory/assembly.hpp): two parts with one member, a read part
# that calls a write part's member (the read-only container has none), a
# part without its annotation, a part member named as an interface function
# no adaptor forwards, an override across access levels, a context whose
# profile is not registered.
factory_error_test(7 "memoria::Map<memoria::UBigInt, memoria::UBigInt>: member 'ctr_map_find' is defined by two parts, memoria::map::CtrRApiPart and memoria::factory_errors::DuplicatePart")
factory_error_test(8 "const class memoria::bt::ReadCtr<memoria::bt::Ctx<memoria::CowProfileT<>, memoria::Map<memoria::BigInt, memoria::Varchar> > >[^ ]* has no member named [^ ]*ctr_update_map_entry")
factory_error_test(9 "memoria::Map<memoria::UBigInt, memoria::UBigInt>: part memoria::factory_errors::UnannotatedPart has no bt::part_info annotation")
factory_error_test(10 "memoria::Map<memoria::UBigInt, memoria::UBigInt>: part memoria::factory_errors::UnforwardedPart defines 'first_entry', a virtual function of the container's interface, which no adaptor overrides")
factory_error_test(11 "part memoria::factory_errors::CrossOverridePart \\(write\\) overrides memoria::map::CtrRApiPart \\(read\\); a part can override only a part of its own access level")
factory_error_test(12 "'int' is not a registered profile \\(registered: CowProfile, CowLiteProfile, NoCowProfile; the registry is memoria/profiles/all.hpp\\)")
# A substream path outside the layout table.
factory_error_test(13 "leaf path IntList<0, 5>: stream 0 has 3 leaf structs, no substream 5")
