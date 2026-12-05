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

# White-box tests of the prototypes: TestFL (test_fl.hpp), a container of the
# BTFL prototype with no container API, and the prototype's operations on it.

file(GLOB PROTO_TEST_SOURCES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} *_test.cpp)

add_executable(memoria_proto_tests test_fl.cpp ${PROTO_TEST_SOURCES})
set_target_properties(memoria_proto_tests PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
target_link_libraries(memoria_proto_tests PRIVATE AppInit Stores Containers Catch2::Catch2WithMain)

include(Catch)
catch_discover_tests(memoria_proto_tests
  PROPERTIES LABELS "proto" TIMEOUT 900
)
