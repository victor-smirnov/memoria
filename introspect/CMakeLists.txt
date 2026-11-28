# Copyright 2026 Victor Smirnov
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

# Datascope's introspection layers (docs/datascope-design.md): the engine-neutral
# relation model and the SQLite adapter over it. Both depend only on Core. The
# store relations (store/) depend on the stores and are added by the top-level
# CMakeLists.txt after them.

add_subdirectory(core)
add_subdirectory(sqlite)
