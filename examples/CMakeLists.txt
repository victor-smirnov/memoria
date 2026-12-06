
# Copyright 2016-2025 Victor Smirnov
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


set(MEMORIA_SANDBOX_CLASSIC swmr_store simple_set ingest_map point_ops)

# ingest_map and point_ops are benchmarks; as tests they check what they
# wrote. Under a sanitizer, beside the rest of ctest, the default sizes
# (10M and 1M rows) take more than the timeout, so they run a tenth of them.
set(MEMORIA_EXAMPLE_ARGS_ingest_map)
set(MEMORIA_EXAMPLE_ARGS_point_ops)
if (USE_ASAN OR USE_TSAN)
  set(MEMORIA_EXAMPLE_ARGS_ingest_map 1000000)
  set(MEMORIA_EXAMPLE_ARGS_point_ops 100000)
endif()


FOREACH(MEMORIA_TARGET ${MEMORIA_SANDBOX_CLASSIC})
  add_executable(${MEMORIA_TARGET} ${MEMORIA_TARGET}.cpp)
  set_target_properties(${MEMORIA_TARGET} PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")
  set_target_properties(${MEMORIA_TARGET} PROPERTIES LINK_FLAGS "${MEMORIA_LINK_FLAGS}")
  target_link_libraries(${MEMORIA_TARGET} AppInit Stores Containers)

  if (BUILD_TESTS)
    # Each example test gets its own working directory. swmr_store and
    # simple_set write fixed file names (file.mma2, file.mma2-lock,
    # set-data.mma) into the current directory, so a shared directory makes
    # parallel ctest runs collide on those files.
    set(MEMORIA_EXAMPLE_WORKDIR ${CMAKE_CURRENT_BINARY_DIR}/test-run/${MEMORIA_TARGET})
    file(MAKE_DIRECTORY ${MEMORIA_EXAMPLE_WORKDIR})
    add_test(
      NAME example.${MEMORIA_TARGET}
      COMMAND ${MEMORIA_TARGET} ${MEMORIA_EXAMPLE_ARGS_${MEMORIA_TARGET}}
      WORKING_DIRECTORY ${MEMORIA_EXAMPLE_WORKDIR}
    )
    set_tests_properties(example.${MEMORIA_TARGET} PROPERTIES TIMEOUT 300 LABELS "examples")
  endif()

  install(TARGETS
    ${MEMORIA_TARGET}
    EXPORT MemoriaTargets
    RUNTIME DESTINATION ${MEMORIA_TOOLS_INSTALL_DIR}
  )
ENDFOREACH(MEMORIA_TARGET)


# The psql demo (examples/sql/psql-demo): msqld with PostgreSQL's psql, its
# transcript compared with expected.txt. It needs psql.
if (BUILD_TESTS AND TARGET msqld)
  find_program(MEMORIA_DEMO_PSQL psql)
  if (MEMORIA_DEMO_PSQL)
    add_test(NAME example.psql_demo
      COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/sql/psql-demo/demo.sh --msqld $<TARGET_FILE:msqld> --psql ${MEMORIA_DEMO_PSQL}
              --dir ${CMAKE_CURRENT_BINARY_DIR}/psql-demo --expect ${CMAKE_CURRENT_SOURCE_DIR}/sql/psql-demo/expected.txt)
    set_tests_properties(example.psql_demo PROPERTIES LABELS examples TIMEOUT 120)
  endif()
endif()
