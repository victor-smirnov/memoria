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

# External libraries Core depends on. They come from Ubuntu packages:
#
#   libboost-all-dev libfmt-dev libicu-dev
#
# Used by the top-level build and by the standalone MBT build.

set(Boost_USE_STATIC_LIBS ON)

find_package(Boost 1.83 CONFIG REQUIRED
  COMPONENTS
    program_options
    serialization
)

find_package(fmt CONFIG REQUIRED)
find_package(ICU 70 REQUIRED COMPONENTS i18n uc data)
