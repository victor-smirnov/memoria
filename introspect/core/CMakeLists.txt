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

add_library(IntrospectCore STATIC)

file(GLOB INTROSPECT_CORE_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(IntrospectCore PRIVATE ${INTROSPECT_CORE_SOURCES})
target_include_directories(IntrospectCore PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(IntrospectCore PUBLIC Core)
set_target_properties(IntrospectCore PROPERTIES OUTPUT_NAME memoria_introspect_core)
