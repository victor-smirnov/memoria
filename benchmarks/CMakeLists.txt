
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

# The cost of a block's seal (docs/merkle-design.md, section 3).
add_executable(block_hash_bench)
target_link_libraries(block_hash_bench PRIVATE Core)
target_sources(block_hash_bench PRIVATE block_hash_bench.cpp)
set_target_properties(block_hash_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(block_read_bench)
target_link_libraries(block_read_bench PRIVATE AppInit Stores Containers)
target_sources(block_read_bench PRIVATE block_read_bench.cpp)
set_target_properties(block_read_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# The memory store's commits (docs/merkle-design.md 2.6, the M1 probe).
add_executable(memory_commit_bench)
target_link_libraries(memory_commit_bench PRIVATE AppInit Stores Containers)
target_sources(memory_commit_bench PRIVATE memory_commit_bench.cpp)
set_target_properties(memory_commit_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# The SWMR store's I/O costs on a real disk (docs/swmr-aio-design.md, S6).
add_executable(swmr_io_bench)
target_link_libraries(swmr_io_bench PRIVATE AppInit Stores Containers)
target_sources(swmr_io_bench PRIVATE swmr_io_bench.cpp)
set_target_properties(swmr_io_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(session_spill_bench)
target_link_libraries(session_spill_bench PRIVATE AppInit Stores Containers)
target_sources(session_spill_bench PRIVATE session_spill_bench.cpp)
set_target_properties(session_spill_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

add_executable(io_queue_bench)
target_link_libraries(io_queue_bench PRIVATE Stores)
target_sources(io_queue_bench PRIVATE io_queue_bench.cpp)
set_target_properties(io_queue_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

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

# A worker pool on reactors (docs/reactor-queues.md, kind 3): shared queues
# through the reactor's API. -DPOOL_BENCH_MESSAGE_QUEUE builds the same source
# against the MessageQueue that step 5 replaced (dev before step 5).
add_executable(pool_bench)
target_link_libraries(pool_bench PRIVATE ReactorLib)
target_sources(pool_bench PRIVATE pool_bench.cpp)

# Frames against chunks (docs/ctr-api-design.md, section 11, step F4).
add_executable(frames_bench)
target_link_libraries(frames_bench PRIVATE AppInit Stores Containers)
target_sources(frames_bench PRIVATE frames_bench.cpp)
set_target_properties(frames_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# The write side of frames (docs/ctr-api-design.md, section 11, step F5).
add_executable(frames_write_bench)
target_link_libraries(frames_write_bench PRIVATE AppInit Stores Containers)
target_sources(frames_write_bench PRIVATE frames_write_bench.cpp)
set_target_properties(frames_write_bench PROPERTIES COMPILE_FLAGS "${MEMORIA_COMPILE_FLAGS}")

# Batches as Writ documents against Q2's words (docs/sql-engine-design.md, 5.4).
add_executable(batch_bench)
target_link_libraries(batch_bench PRIVATE MemoriaEE)
target_sources(batch_bench PRIVATE batch_bench.cpp)

add_executable(sql_bench)
target_link_libraries(sql_bench PRIVATE MemoriaSql)
target_sources(sql_bench PRIVATE sql_bench.cpp)

add_executable(datalog_bench)
target_link_libraries(datalog_bench PRIVATE MemoriaSql)
target_sources(datalog_bench PRIVATE datalog_bench.cpp)

# The CEP benchmark (docs/sql-engine-design.md, 8.2, I6): alerts.dl stepped per
# event; the Drools side is cep/drools.
add_executable(cep_bench)
target_link_libraries(cep_bench PRIVATE MemoriaSql)
target_sources(cep_bench PRIVATE cep_bench.cpp)
target_compile_definitions(cep_bench PRIVATE MEMORIA_CEP_RULES="${CMAKE_CURRENT_SOURCE_DIR}/cep/alerts.dl")

add_executable(writ_upsert_bench)
target_link_libraries(writ_upsert_bench PRIVATE AppInit Stores Containers)
target_sources(writ_upsert_bench PRIVATE writ_upsert_bench.cpp)
