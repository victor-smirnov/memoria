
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

file(GLOB LIB_SOURCES RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} hrpc_tests_common.cpp *.hpp)
file(GLOB LIB_TEST_SOURCES RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} *_test.cpp )

# The transports the client and the server run over (hrpc_test_transport.hpp):
# TCP, and with the HTTP library HTTP/2 over TLS, h2c and HTTP/3.
set(TRANSPORT_SOURCES hrpc_test_transport.cpp)
if (TARGET HRPCHttpLib)
  list(APPEND TRANSPORT_SOURCES ${CMAKE_SOURCE_DIR}/tests/http/http_test_support.cpp)
  set(HRPC_TEST_TRANSPORTS tcp h2 h2c h3)
else()
  list(FILTER LIB_TEST_SOURCES EXCLUDE REGEX "hrpc_http_test\\.cpp$")
  set(HRPC_TEST_TRANSPORTS tcp)
endif()
# HRPC directly over QUIC, with the HTTP tests' certificates.
if (TARGET HRPCQuicLib AND TARGET HRPCHttpLib)
  list(APPEND HRPC_TEST_TRANSPORTS quic)
else()
  list(FILTER LIB_TEST_SOURCES EXCLUDE REGEX "hrpc_quic(_[a-z]+)?_test\\.cpp$")
endif()


add_library(HRPCTestsLib STATIC)
target_link_libraries(HRPCTestsLib PRIVATE RuntimeApi Catch2::Catch2)
target_sources(HRPCTestsLib PRIVATE ${LIB_SOURCES})


add_executable(reactor_hrpc_tests_server)
target_link_libraries(reactor_hrpc_tests_server PRIVATE ReactorLib HRPCTestsLib)
target_sources(reactor_hrpc_tests_server PRIVATE reactor_hrpc_tests_server.cpp ${LIB_TEST_SOURCES} ${TRANSPORT_SOURCES})

add_executable(reactor_hrpc_tests_client)
target_link_libraries(reactor_hrpc_tests_client PRIVATE ReactorLib HRPCTestsLib)
target_sources(reactor_hrpc_tests_client PRIVATE reactor_hrpc_tests_client.cpp ${LIB_TEST_SOURCES} ${TRANSPORT_SOURCES})

if (TARGET HRPCHttpLib)
  foreach(program reactor_hrpc_tests_server reactor_hrpc_tests_client)
    target_link_libraries(${program} PRIVATE HRPCHttpLib)
    target_compile_definitions(${program} PRIVATE MEMORIA_HRPC_TESTS_HTTP=1)
  endforeach()
endif()
if (TARGET HRPCQuicLib AND TARGET HRPCHttpLib)
  foreach(program reactor_hrpc_tests_server reactor_hrpc_tests_client)
    target_link_libraries(${program} PRIVATE HRPCQuicLib)
    target_compile_definitions(${program} PRIVATE MEMORIA_HRPC_TESTS_QUIC=1)
  endforeach()
endif()


install(TARGETS
  reactor_hrpc_tests_server reactor_hrpc_tests_client
  EXPORT MemoriaTargets
  RUNTIME DESTINATION ${MEMORIA_TOOLS_INSTALL_DIR}
)

# The client runs against its server over each transport: hrpc.reactor over
# TCP, hrpc.reactor.h2 (TLS), hrpc.reactor.h2c, hrpc.reactor.h3 and
# hrpc.reactor.quic. The
# client's suites include the failure tests of its transport.
foreach(transport ${HRPC_TEST_TRANSPORTS})
  if (transport STREQUAL "tcp")
    set(test_name hrpc.reactor)
  else()
    set(test_name hrpc.reactor.${transport})
  endif()
  add_test(
    NAME ${test_name}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_client_server.sh
      $<TARGET_FILE:reactor_hrpc_tests_server>
      $<TARGET_FILE:reactor_hrpc_tests_client>
      ${transport}
  )
  set_tests_properties(${test_name} PROPERTIES
    TIMEOUT 120
    LABELS "hrpc;reactor"
  )
endforeach()

# HRPC over QUIC on a bad path (hrpc_quic_faults_test.cpp, hidden from the
# run above): loss, reordering, duplication, outages, path changes, on a
# port of its own so that it runs beside hrpc.reactor.quic.
if ("quic" IN_LIST HRPC_TEST_TRANSPORTS)
  add_test(
    NAME hrpc.reactor.quic.faults
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_client_server.sh
      $<TARGET_FILE:reactor_hrpc_tests_server>
      $<TARGET_FILE:reactor_hrpc_tests_client>
      quic 3150 400
  )
  set_tests_properties(hrpc.reactor.quic.faults PROPERTIES
    TIMEOUT 450
    LABELS "hrpc;reactor;faults"
    ENVIRONMENT "MEMORIA_HRPC_CATCH_ARGS=[faults]"
  )
endif()
