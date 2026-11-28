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

# The store-level introspection relations (docs/datascope-design.md, step 3): the
# store registry and the relations over it. Added after the stores, so it gets
# their profile definitions.

add_library(IntrospectStore STATIC)

file(GLOB INTROSPECT_STORE_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(IntrospectStore PRIVATE ${INTROSPECT_STORE_SOURCES})
target_include_directories(IntrospectStore PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
set_target_properties(IntrospectStore PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
target_link_libraries(IntrospectStore PUBLIC IntrospectCore Stores AppInit)
set_target_properties(IntrospectStore PROPERTIES OUTPUT_NAME memoria_introspect_store)
