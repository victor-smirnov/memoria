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

# The system sqlite3 (libsqlite3-dev).
find_package(SQLite3 REQUIRED)

add_library(IntrospectSqlite STATIC)

file(GLOB INTROSPECT_SQLITE_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(IntrospectSqlite PRIVATE ${INTROSPECT_SQLITE_SOURCES})
target_include_directories(IntrospectSqlite PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(IntrospectSqlite PUBLIC IntrospectCore SQLite::SQLite3)
set_target_properties(IntrospectSqlite PROPERTIES OUTPUT_NAME memoria_introspect_sqlite)
