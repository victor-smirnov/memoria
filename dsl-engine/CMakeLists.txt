
# Copyright 2023 Victor Smirnov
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

set_target_properties(DSLEngine PROPERTIES OUTPUT_NAME dsl_engine)

target_link_libraries(DSLEngine PUBLIC Core)
target_link_libraries(DSLEngine PUBLIC Logos::writ)

target_include_directories(DSLEngine PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/dsl-engine/include>
)

file(GLOB CTR_SOURCES lib/*.cpp)
file(GLOB_RECURSE PUBLIC_CTR_HEADERS include/*.*)

target_sources(DSLEngine
  PRIVATE ${PUBLIC_CTR_HEADERS}
  PRIVATE ${CTR_SOURCES}
)

install(
  DIRECTORY include DESTINATION ${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/dsl-engine
)

install(TARGETS DSLEngine EXPORT MemoriaTargets)

add_subdirectory(tables)
add_subdirectory(ee)
add_subdirectory(sql)
add_subdirectory(bindings)

# mdatalog: a Datalog program run as `souffle` runs it (-F facts, -D outputs).
add_executable(mdatalog tools/mdatalog.cpp)
target_link_libraries(mdatalog PRIVATE MemoriaSql)

# msql: the SQL engine's shell.
# docs/msql-design.md.
file(GLOB MSQL_SOURCES CONFIGURE_DEPENDS msql/*.cpp)
add_executable(msql ${MSQL_SOURCES})
target_link_libraries(msql PRIVATE MemoriaSqlEmbedded MemoriaSqlFunctions)

# sqllogictest: SQLite's test format against the engine; with libpq, the
# PostgreSQL oracle that writes the expectations (tests/sql/pg-oracle.sh).
# pgwire and msqld (docs/msql-design.md, M3, M6): msqld runs on the reactor
# with runtimes/http's TCP and TLS streams, and pgwire must use the OpenSSL
# runtimes found. dsl-engine is configured before runtimes: these are made
# after runtimes, by the top-level CMakeLists.txt.
function(memoria_msqld_target)
  add_subdirectory(${CMAKE_CURRENT_FUNCTION_LIST_DIR}/pgwire ${CMAKE_BINARY_DIR}/dsl-engine/pgwire)
  if (TARGET MemoriaPgWire)
    # msql's remote connections (msql/remote.cpp).
    target_link_libraries(msql PRIVATE MemoriaPgWire)
    target_compile_definitions(msql PRIVATE MSQL_REMOTE)
  endif()
  if (TARGET MemoriaPgWire AND TARGET HttpLib)
    file(GLOB MSQLD_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/msqld/*.cpp)
    add_executable(msqld ${MSQLD_SOURCES})
    target_link_libraries(msqld PRIVATE MemoriaSql MemoriaSqlFunctions MemoriaPgWire HttpLib)
    set_target_properties(msqld PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/dsl-engine)
  else()
    message(STATUS "msqld: not built (needs OpenSSL for pgwire and the HTTP library's streams)")
  endif()
endfunction()

add_executable(sqllogictest tools/sqllogictest.cpp)
target_link_libraries(sqllogictest PRIVATE MemoriaSql)
find_library(MEMORIA_LIBPQ pq)
find_path(MEMORIA_LIBPQ_INCLUDE libpq-fe.h PATH_SUFFIXES postgresql)
if(MEMORIA_LIBPQ AND MEMORIA_LIBPQ_INCLUDE)
  target_compile_definitions(sqllogictest PRIVATE MEMORIA_SLT_WITH_LIBPQ)
  target_include_directories(sqllogictest PRIVATE ${MEMORIA_LIBPQ_INCLUDE})
  target_link_libraries(sqllogictest PRIVATE ${MEMORIA_LIBPQ})
endif()
