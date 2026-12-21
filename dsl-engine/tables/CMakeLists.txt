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

# The table model of the SQL engine (docs/sql-engine-design.md, section 3):
# column types, headers, rows, relations, adapters and their laws. The adapters
# of containers are header-only (ctr_relation.hpp).

add_library(MemoriaTables STATIC)

file(GLOB MEMORIA_TABLES_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(MemoriaTables PRIVATE ${MEMORIA_TABLES_SOURCES})
target_include_directories(MemoriaTables PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(MemoriaTables PUBLIC Core IntrospectCore Logos::writ)
set_target_properties(MemoriaTables PROPERTIES OUTPUT_NAME memoria_tables)
