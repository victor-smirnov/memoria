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

# The core IR, its analysis and the interpreter of the SQL engine
# (docs/sql-engine-design.md, 5.2).

add_library(MemoriaEE STATIC)

file(GLOB MEMORIA_EE_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(MemoriaEE PRIVATE ${MEMORIA_EE_SOURCES})
target_include_directories(MemoriaEE PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(MemoriaEE PUBLIC Core MemoriaTables)
set_target_properties(MemoriaEE PROPERTIES OUTPUT_NAME memoria_ee)
