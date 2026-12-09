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

#add_library(Stores STATIC)

if ("NoCowProfile" IN_LIST MEMORIA_ENABLED_PROFILES)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LMDB REQUIRED IMPORTED_TARGET lmdb)

    file (GLOB LMDB_SOURCES lmdb/*.cpp lmdb/*.c)
    file (GLOB_RECURSE LMDB_HEADERS lmdb/*.hpp lmdb/*.h)

    target_link_libraries(Stores PRIVATE PkgConfig::LMDB)
endif()

if ("CowProfile" IN_LIST MEMORIA_ENABLED_PROFILES)
    file (GLOB_RECURSE MEMORY_COW_THREADS_SOURCES memory_cow_threads/*.cpp)
    file (GLOB_RECURSE MEMORY_COW_THREADS_HEADERS memory_cow_threads/*.hpp)
    target_include_directories(Stores PRIVATE memory_cow_threads)

    file (GLOB_RECURSE SWMR_FILE_SOURCES swmr_file/*.cpp)
    file (GLOB_RECURSE SWMR_FILE_HEADERS swmr_file/*.hpp)
    target_include_directories(Stores PRIVATE swmr_file)
endif()

if ("CowLiteProfile" IN_LIST MEMORIA_ENABLED_PROFILES)
  file (GLOB_RECURSE SWMR_LITE_FILE_SOURCES swmr_lite_file/*.cpp)
  file (GLOB_RECURSE SWMR_LITE_FILE_HEADERS swmr_lite_file/*.hpp)
  target_include_directories(Stores PRIVATE swmr_lite_file)

  file (GLOB_RECURSE SWMR_LITE_RAW_SOURCES swmr_lite_raw/*.cpp)
  file (GLOB_RECURSE SWMR_LITE_RAW_HEADERS swmr_lite_raw/*.hpp)
  target_include_directories(Stores PRIVATE swmr_lite_raw)
endif()

file (GLOB_RECURSE COMMON_SOURCES CONFIGURE_DEPENDS common/*.cpp)
file (GLOB_RECURSE COMMON_HEADERS common/*.hpp)

file (GLOB_RECURSE STORE_HEADERS include/*.hpp)

set_target_properties(Stores PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS} -DMEMORIA_SRC=${CMAKE_SOURCE_DIR}")
set_target_properties(Stores PROPERTIES OUTPUT_NAME memoria_stores)
target_link_libraries(Stores PUBLIC StoresApi Containers FibersLib)
# Superblock metadata is a Writ document (ADR 0062 R11e).
target_link_libraries(Stores PUBLIC Logos::writ)
target_include_directories(Stores PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/stores/include>
)



file (GLOB LIB_SOURCES *.cpp)
file (GLOB LIB_HEADERS *.hpp)

target_sources(
    Stores
    PRIVATE ${STORE_HEADERS}
    PRIVATE
        ${LIB_SOURCES} ${LIB_HEADERS}
        ${LMDB_SOURCES} ${LMDB_HEADERS}
        ${MEMORY_COW_THREADS_SOURCES} ${MEMORY_COW_THREADS_HEADERS}
        ${SWMR_FILE_SOURCES} ${SWMR_FILE_HEADERS}
        ${SWMR_LITE_FILE_SOURCES} ${SWMR_LITE_FILE_HEADERS}
        ${SWMR_LITE_RAW_SOURCES} ${SWMR_LITE_RAW_HEADERS}
        ${COMMON_SOURCES} ${COMMON_HEADERS}
)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/stores
)

install(TARGETS
  Stores EXPORT MemoriaTargets
)


