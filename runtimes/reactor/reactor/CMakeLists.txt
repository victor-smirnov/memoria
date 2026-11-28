# Copyright 2017-2025 Victor Smirnov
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


# The reactor runtime is Linux-only (decided 2026-11-26: the macOS and Windows
# implementations were removed).
file(GLOB LIB_SOURCES *.cpp linux/*.cpp posix/*.cpp)

file(GLOB HRPC_SOURCES hrpc/*.cpp)

target_sources(ReactorLib PRIVATE ${LIB_SOURCES} ${HRPC_SOURCES})

# The reactor and its HRPC transport are exception-free (docs/error-model.md);
# the compiler checks it.
set_source_files_properties(${LIB_SOURCES} ${HRPC_SOURCES} TARGET_DIRECTORY ReactorLib PROPERTIES COMPILE_OPTIONS -fno-exceptions)

# IPv4 text (ADR 0062 R12): the parser peg_gen_cpp generates from ip_address.peg.
set(REACTOR_IP_GRAMMAR ${CMAKE_CURRENT_SOURCE_DIR}/../grammars/ip_address.peg)
set(REACTOR_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/writ_gen)
add_custom_command(
    OUTPUT  ${REACTOR_GEN_DIR}/ip_address_parser.hpp ${REACTOR_GEN_DIR}/ip_address_parser.cpp
    COMMAND ${CMAKE_COMMAND} -E make_directory ${REACTOR_GEN_DIR}
    COMMAND Logos::peg_gen_cpp ${REACTOR_IP_GRAMMAR} --out-dir ${REACTOR_GEN_DIR}
    DEPENDS $<TARGET_FILE:Logos::peg_gen_cpp> ${REACTOR_IP_GRAMMAR}
    COMMENT "Generating the IPv4 parser from ip_address.peg")
# ReactorLib is created at the top level, and a custom command drives only targets
# of its own directory: the generator gets its own target.
add_custom_target(ReactorWritGen DEPENDS ${REACTOR_GEN_DIR}/ip_address_parser.hpp ${REACTOR_GEN_DIR}/ip_address_parser.cpp)
add_dependencies(ReactorLib ReactorWritGen)
target_sources(ReactorLib PRIVATE ${REACTOR_GEN_DIR}/ip_address_parser.cpp)   # ip_address_parse.cpp: by the GLOB above
target_include_directories(ReactorLib PRIVATE ${REACTOR_GEN_DIR})
set_source_files_properties(${REACTOR_GEN_DIR}/ip_address_parser.cpp TARGET_DIRECTORY ReactorLib PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-Wno-unused-variable;-Wno-unused-label;-Wno-unused-but-set-variable")
