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

file(GLOB RUNNER_SOURCES *.cpp *.hpp)

file(GLOB_RECURSE RUNNER_HEADERS include/*.hpp)

find_package(ftxui CONFIG REQUIRED)

add_library(TestsRunnerLib STATIC)
set_target_properties(TestsRunnerLib PROPERTIES OUTPUT_NAME memoria_tests_runner_lib)

target_link_libraries(TestsRunnerLib PUBLIC Core ReactorLib Boost::program_options ftxui::dom ftxui::screen ftxui::component)
target_include_directories(TestsRunnerLib PUBLIC include)

target_sources(
  TestsRunnerLib
  PRIVATE ${RUNNER_SOURCES}
  PRIVATE ${RUNNER_HEADERS}
)
