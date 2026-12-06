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

# PostgreSQL's wire protocol 3.0 and SCRAM-SHA-256 (docs/msql-design.md, M4, M6):
# msqld's and msql's. OpenSSL as runtimes/http found it (one library in a
# program that links both), else the system's.

if (MEMORIA_HTTP_FOUND AND MEMORIA_OPENSSL_FOUND)
  # pkg-config's cache of runtimes/http's check: the libraries by their full paths.
  set(PGWIRE_OPENSSL_LIBS)
  foreach(lib ${MEMORIA_OPENSSL_LIBRARIES})
    find_library(PGWIRE_OPENSSL_${lib} ${lib} PATHS ${MEMORIA_OPENSSL_LIBRARY_DIRS} NO_DEFAULT_PATH)
    list(APPEND PGWIRE_OPENSSL_LIBS ${PGWIRE_OPENSSL_${lib}})
  endforeach()
  set(PGWIRE_OPENSSL_INCLUDES ${MEMORIA_OPENSSL_INCLUDE_DIRS})
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(MEMORIA_PGWIRE_OPENSSL openssl>=3.0)
  if (NOT MEMORIA_PGWIRE_OPENSSL_FOUND)
    message(STATUS "pgwire: OpenSSL (libssl-dev) not found; msql's remote connections and msqld are not built")
    return()
  endif()
  set(PGWIRE_OPENSSL_LIBS ${MEMORIA_PGWIRE_OPENSSL_LINK_LIBRARIES})
  set(PGWIRE_OPENSSL_INCLUDES ${MEMORIA_PGWIRE_OPENSSL_INCLUDE_DIRS})
endif()

add_library(MemoriaPgWire STATIC)
set_target_properties(MemoriaPgWire PROPERTIES OUTPUT_NAME memoria_pgwire)
file(GLOB PGWIRE_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
file(GLOB_RECURSE PGWIRE_HEADERS CONFIGURE_DEPENDS include/*.hpp)
target_sources(MemoriaPgWire PRIVATE ${PGWIRE_HEADERS} ${PGWIRE_SOURCES})
target_include_directories(MemoriaPgWire PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/${MEMORIA_INCLUDES_INSTALL_DIR}/dsl-engine/pgwire/include>
)
target_include_directories(MemoriaPgWire SYSTEM PRIVATE ${PGWIRE_OPENSSL_INCLUDES})
target_link_libraries(MemoriaPgWire PUBLIC ${PGWIRE_OPENSSL_LIBS})
