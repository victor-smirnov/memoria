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

# Core's Writ/C++ part, included by core/CMakeLists.txt and mbt/CMakeLists.txt
# (which builds its own Core) after the Core target is defined:
#   - datatype declarations and their registration with Writ (ADR 0062 R11g).
# UID64 / UID256 text is read by hand in lib/uid_parse.cpp.

set(CORE_WRIT_SRC ${CMAKE_CURRENT_LIST_DIR})
target_sources(Core PRIVATE
    ${CORE_WRIT_SRC}/writ/datatype_catalog.cpp
    ${CORE_WRIT_SRC}/writ/datatype_ops.cpp
    ${CORE_WRIT_SRC}/writ/type_declaration.cpp
    ${CORE_WRIT_SRC}/writ/writ_datatypes.cpp
    ${CORE_WRIT_SRC}/writ/writ_documents.cpp
    ${CORE_WRIT_SRC}/writ/writ_keys.cpp)
target_link_libraries(Core PUBLIC Logos::writ)
