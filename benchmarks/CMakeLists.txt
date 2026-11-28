
# Copyright 2018-2025 Victor Smirnov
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

add_executable(fibers_bench)
target_link_libraries(fibers_bench PRIVATE FibersLib)
target_sources(fibers_bench PRIVATE fibers_bench.cpp)

add_executable(heaps_bench)
target_link_libraries(heaps_bench PRIVATE Core)
target_sources(heaps_bench PRIVATE heaps_bench.cpp)

add_executable(packed_bench)
target_link_libraries(packed_bench PRIVATE Containers)
target_sources(packed_bench PRIVATE packed_bench.cpp)
set_target_properties(packed_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(reactor_bench)
target_link_libraries(reactor_bench PRIVATE ReactorLib)
target_sources(reactor_bench PRIVATE reactor_bench.cpp)

add_executable(block_read_bench)
target_link_libraries(block_read_bench PRIVATE AppInit Stores Containers)
target_sources(block_read_bench PRIVATE block_read_bench.cpp)
set_target_properties(block_read_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(hrpc_bench)
target_link_libraries(hrpc_bench PRIVATE ReactorLib RuntimeApi)
target_sources(hrpc_bench PRIVATE hrpc_bench.cpp)
# HTTP/2 and HTTP/3 with the HTTP library; the HTTP tests' certificates.
if (TARGET HRPCHttpLib)
  target_link_libraries(hrpc_bench PRIVATE HRPCHttpLib)
  target_sources(hrpc_bench PRIVATE ${CMAKE_SOURCE_DIR}/tests/http/http_test_support.cpp)
  target_compile_definitions(hrpc_bench PRIVATE MEMORIA_HRPC_BENCH_HTTP=1)
endif()
# HRPC directly over QUIC, with the same certificates.
if (TARGET HRPCQuicLib AND TARGET HRPCHttpLib)
  target_link_libraries(hrpc_bench PRIVATE HRPCQuicLib)
  target_compile_definitions(hrpc_bench PRIVATE MEMORIA_HRPC_BENCH_QUIC=1)
endif()

if (TARGET HttpLib)
  add_executable(http_bench)
  target_link_libraries(http_bench PRIVATE HttpLib)
  target_sources(http_bench PRIVATE http_bench.cpp)
endif()

add_executable(cross_cpu_bench)
target_link_libraries(cross_cpu_bench PRIVATE ReactorLib)
target_sources(cross_cpu_bench PRIVATE cross_cpu_bench.cpp)

# Cross-CPU queues (docs/reactor-queues.md). Header-only: the reactor's old
# inbox type (mpmc_queue.hpp, kept here since the reactor no longer uses it)
# and self-contained prototypes. queues_bench_ndebug is the same source with
# NDEBUG, where the inbox is AtomicQueue instead of AtomicQueue2.
add_executable(queues_bench)
target_include_directories(queues_bench PRIVATE ${CMAKE_SOURCE_DIR}/runtimes/reactor/include)
target_link_libraries(queues_bench PRIVATE Threads::Threads)
target_sources(queues_bench PRIVATE queues_bench.cpp)

add_executable(queues_bench_ndebug)
target_include_directories(queues_bench_ndebug PRIVATE ${CMAKE_SOURCE_DIR}/runtimes/reactor/include)
target_link_libraries(queues_bench_ndebug PRIVATE Threads::Threads)
target_compile_definitions(queues_bench_ndebug PRIVATE NDEBUG)
target_sources(queues_bench_ndebug PRIVATE queues_bench.cpp)

# A worker pool on reactors (docs/reactor-queues.md, kind 3): shared queues
# through the reactor's API. -DPOOL_BENCH_MESSAGE_QUEUE builds the same source
# against the MessageQueue that step 5 replaced (dev before step 5).
add_executable(pool_bench)
target_link_libraries(pool_bench PRIVATE ReactorLib)
target_sources(pool_bench PRIVATE pool_bench.cpp)
