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

# kb: the solutions knowledge base's tool (docs/solutions-kb-design.md).
# KbLib holds everything but main().

add_library(KbLib STATIC)
file(GLOB KB_LIB_SOURCES CONFIGURE_DEPENDS lib/*.cpp)
target_sources(KbLib PRIVATE ${KB_LIB_SOURCES})
target_include_directories(KbLib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(KbLib PUBLIC Core)
set_target_properties(KbLib PROPERTIES OUTPUT_NAME memoria_kb)

add_executable(kb main.cpp)
target_link_libraries(kb PRIVATE KbLib)

install(TARGETS kb DESTINATION ${MEMORIA_TOOLS_INSTALL_DIR})

if (BUILD_TESTS)
  enable_testing()
  # The repository's own knowledge base against its code.
  add_test(NAME kb.check COMMAND kb --root ${CMAKE_SOURCE_DIR} check)
  set_tests_properties(kb.check PROPERTIES TIMEOUT 60 LABELS "kb")

  # Fixture trees: each is copied to the build tree, the commands of
  # tests/<name>.cmd run on the copy in order, and their output is compared
  # with tests/<name>.expected.
  file(GLOB KB_FIXTURE_CMDS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cmd)
  foreach(cmd ${KB_FIXTURE_CMDS})
    get_filename_component(name ${cmd} NAME_WE)
    add_test(NAME kb.fixture.${name}
      COMMAND ${CMAKE_COMMAND}
        -DKB=$<TARGET_FILE:kb>
        -DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/${name}
        -DWORK=${CMAKE_CURRENT_BINARY_DIR}/fixtures/${name}
        -DCOMMANDS=${cmd}
        -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/${name}.expected
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_fixture.cmake)
    set_tests_properties(kb.fixture.${name} PROPERTIES TIMEOUT 60 LABELS "kb")
  endforeach()
endif()
