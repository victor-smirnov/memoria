
# Copyright 2016-2025 Victor Smirnov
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

add_library(Core STATIC)

file(GLOB_RECURSE LIB_SOURCES CONFIGURE_DEPENDS lib/*.cpp lib/*.hpp lib/platforms/posix/*.cpp)

target_include_directories(Core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/include>
)

set_target_properties(Core PROPERTIES OUTPUT_NAME memoria_core)

target_link_libraries(Core PUBLIC fmt::fmt)
# std::stacktrace lives in libstdc++exp (libstdc++ 14 and later).
target_link_libraries(Core PUBLIC stdc++exp)
target_link_libraries(Core PUBLIC ICU::i18n ICU::uc ICU::data)
# io_uring (core/io/io_ring.hpp, docs/swmr-aio-design.md S5).
find_library(MEMORIA_LIBURING NAMES liburing.a uring REQUIRED)
target_link_libraries(Core PUBLIC ${MEMORIA_LIBURING})


target_compile_definitions(Core PUBLIC  -DMMA_ICU_CXX_NS=icu)
target_compile_definitions(Core PRIVATE -DMEMORIA_SRC=${CMAKE_SOURCE_DIR})
target_compile_definitions(Core PUBLIC  -DBOOST_CONFIG_SUPPRESS_OUTDATED_MESSAGE)

target_compile_features(Core PUBLIC cxx_std_23)
target_compile_options(Core PUBLIC -pthread)
option(MEMORIA_NATIVE_ARCH "Compile for the host CPU (-march=native)" ON)
if (MEMORIA_NATIVE_ARCH)
  # Kept out of the installed package: consumers choose their own target CPU.
  target_compile_options(Core PUBLIC $<BUILD_INTERFACE:-march=native>)
endif()
target_compile_options(Core PUBLIC -fstrict-aliasing -Wstrict-aliasing=2)


if (USE_ASAN)
    target_compile_options(Core PUBLIC -fsanitize=address -fsanitize-address-use-after-scope)
    target_link_options(Core PUBLIC -fsanitize=address)
endif()

if (USE_USAN)
    # With the vptr check: step 3 of docs/metaprogramming-design.md removed
    # the two casts it reported (the read-only parts' self() and the master
    # snapshot in MemoryStoreBase's constructor).
    target_compile_options(Core PUBLIC -fsanitize=undefined)
    target_link_options(Core PUBLIC -fsanitize=undefined)
endif()

if (USE_TSAN)
    target_compile_options(Core PUBLIC -fsanitize=thread)
    target_link_options(Core PUBLIC -fsanitize=thread)
endif()

file(GLOB_RECURSE LIB_HEADERS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "include/*.*" )

target_sources(
  Core
  PRIVATE ${LIB_SOURCES}
  PRIVATE ${LIB_HEADERS}
)

# The CPU heaps (docs/memory-design.md) are exception-free; the compiler checks it.
# malloc.cpp, the replacement of malloc and operator new, is built with
# exceptions: operator new throws std::bad_alloc when it can't allocate. It is
# built without builtins, so that the compiler does not turn the code of
# malloc() into a call of malloc().
file(GLOB MEMORY_SOURCES lib/memory/*.cpp)
list(REMOVE_ITEM MEMORY_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/lib/memory/malloc.cpp)
set_source_files_properties(${MEMORY_SOURCES} PROPERTIES COMPILE_OPTIONS -fno-exceptions)
set_source_files_properties(lib/memory/malloc.cpp PROPERTIES COMPILE_OPTIONS -fno-builtin)

# The malloc / operator new replacement (docs/memory-design.md, "Replacing
# malloc"). The sanitizers replace malloc themselves, so it is off under them.
option(MEMORIA_REPLACE_MALLOC "Replace malloc and operator new with the CPU heaps" ON)
if (MEMORIA_REPLACE_MALLOC AND (USE_ASAN OR USE_TSAN))
    message(STATUS "MEMORIA_REPLACE_MALLOC is off: the sanitizers replace malloc")
    set(MEMORIA_REPLACE_MALLOC OFF CACHE BOOL "Replace malloc and operator new with the CPU heaps" FORCE)
endif()
if (MEMORIA_REPLACE_MALLOC)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/lib/memory/heaps.cpp lib/memory/malloc.cpp
        PROPERTIES COMPILE_DEFINITIONS MEMORIA_REPLACE_MALLOC=1)
    # Core is a static archive: the linker takes malloc.cpp's object only if
    # something asks for one of its symbols. Every program that links Core
    # asks for its anchor, so the replacement is always in.
    target_link_options(Core INTERFACE "LINKER:--undefined=memoria_malloc_replacement")
else()
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/lib/memory/heaps.cpp lib/memory/malloc.cpp
        PROPERTIES COMPILE_DEFINITIONS MEMORIA_REPLACE_MALLOC=0)
endif()
message(STATUS "MEMORIA_REPLACE_MALLOC: ${MEMORIA_REPLACE_MALLOC}")

# Core's Writ/C++ part (ADR 0062 R11g, R12).
include(${CMAKE_CURRENT_SOURCE_DIR}/CoreWrit.cmake)

install(TARGETS Core EXPORT MemoriaTargets)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}
)
