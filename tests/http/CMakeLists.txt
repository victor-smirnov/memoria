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

# The HTTP library's tests (docs/http-design.md, "Tests"). Each test runs in
# its own process with its own reactors: `http_tests NAME`. The list below
# must name every HTTP_TEST; `http_tests --list` prints them.

add_executable(http_tests
  http_test_main.cpp
  http_test_support.cpp
  tls_test.cpp
  h1_test.cpp
  h2_test.cpp
  h3_test.cpp
  server_test.cpp
  session_test.cpp
  quic_test.cpp
)
target_link_libraries(http_tests PRIVATE HttpLib)

set(HTTP_TESTS
  tls_handshake_data_close_notify
  tls_end_without_close_notify
  tls_untrusted_certificate
  tls_wrong_host_name
  tls_alpn_mismatch
  tls_sni_selects_certificate
  tls_certificate_files
  tls_error_queue_interleaving
  tls_bulk_transfer_allocations
  h1_round_trips
  h1_pipelining
  h1_mr7_client_head_limit
  h1_mr7_client_request_injection
  h1_one_byte_at_a_time
  h1_chunked_both_ways
  h1_unread_body
  h1_expect_continue
  h1_connection_close_and_http10
  h1_malformed_requests
  h1_limits
  h1_timeouts
  h1_handler_errors
  h1_over_tls
  h1_fallback_route
  h2_round_trips
  h2_over_tls
  h2_alpn_fallback
  h2c_prior_knowledge
  h2_concurrent_streams
  h2_large_bodies
  h2_reset_returns_window
  h2_mr7_connection_window_returned
  h2_mr7_infinite_timeouts
  h2_mr20_body_cut_after_early_response
  h2_mr20_stream_outlives_client
  h2_trailers
  h2_rst_cancels_handler
  h2_goaway_drain
  h2_timeouts
  h2_protocol_errors
  h2_limits
  h2_rapid_reset
  h2_continuation_flood
  h2_settings_flood
  h2_ping_flood
  h2_hpack_bomb
  h2_zero_window_stall
  h2_fairness_budget
  h2_handler_stack
  h2_curl_interop
  h3_round_trips
  h3_mr7_connection_window_returned
  h3_mr20_body_cut_after_early_response
  h3_mr20_stream_outlives_client
  h3_many_streams
  h3_large_bodies
  h3_trailers
  h3_reset_cancels_handler
  h3_retry
  h3_version_negotiation
  h3_stateless_reset
  h3_idle_timeout
  h3_graceful_stop
  h3_connection_migration
  h3_wrong_cpu_forwarding
  h3_initial_flood
  h3_connection_limit
  h3_amplification_limit
  h3_stream_reset_flood
  h3_ping_flood
  h3_qpack_bomb
  h3_gso_gro_off
  h3_alt_svc
  h3_curl_interop
  server_fairness_budget
  server_reuseport_spreads_connections
  server_graceful_stop
  session_h2_routes
  session_h3_routes
  session_h2_keepalive
  session_drain_on_stop
  quic_alpn_dispatch
  quic_unknown_alpn
  quic_two_endpoints
  reactor_mr14_shutdown_ready_fiber
)

foreach(name ${HTTP_TESTS})
  add_test(NAME http.${name} COMMAND http_tests ${name})
  set_tests_properties(http.${name} PROPERTIES TIMEOUT 120 LABELS "http")
endforeach()

# Disabled (2026-12-05, the user's request): its count of budget yields depends
# on how far the client runs ahead of the server, and fails on a loaded machine
# (6 yields against the 10 it asks). Run by hand: `http_tests h2_fairness_budget`.
set_tests_properties(http.h2_fairness_budget PROPERTIES DISABLED TRUE)

# The list above and the tests in the sources are the same.
add_test(NAME http.all_listed
  COMMAND ${CMAKE_COMMAND} -DHTTP_TESTS_BIN=$<TARGET_FILE:http_tests> "-DHTTP_TESTS=${HTTP_TESTS}"
          -P ${CMAKE_CURRENT_SOURCE_DIR}/check_listed.cmake)
set_tests_properties(http.all_listed PROPERTIES TIMEOUT 30 LABELS "http")

# The server as an origin of the HTTP Garden (docs/http-design.md); not a test.
add_executable(http_garden_origin http_garden_origin.cpp)
target_link_libraries(http_garden_origin PRIVATE HttpLib)
