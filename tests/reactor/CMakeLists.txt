
# Copyright 2016 Victor Smirnov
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

add_subdirectory(lib)
add_subdirectory(tests)



# The CPU heaps on the reactors (docs/memory-design.md): cross-CPU frees and
# the CPU-owned pointer on four reactor CPUs.
add_executable(reactor_memory_test memory/reactor_memory_test.cpp)
target_link_libraries(reactor_memory_test PRIVATE ReactorLib)
add_test(NAME reactor_memory_test COMMAND reactor_memory_test --threads 4)
set_tests_properties(reactor_memory_test PROPERTIES TIMEOUT 300 LABELS "unit")

# The reactor's queues (docs/reactor-queues.md): reactors flooding each other
# past a ring's capacity, a worker on a full queue for other threads, the
# wake-up of a sleeping CPU, reactors and other threads sending to one CPU.
# Each scenario is its own test, with a watchdog inside and a timeout here.
add_executable(reactor_queues_test queues/reactor_queues_test.cpp)
target_link_libraries(reactor_queues_test PRIVATE ReactorLib)
# "wake" drives the wake word by hand and counts its wake-ups: the event
# loop's own idle sleep is off there (--idle-spin -1). "idle" is the event
# loop's sleep and everything that ends it.
foreach(scenario pair fanin ring4 ring8 requests requests8 pool wake mixed idle undelivered busy)
  set(idle_args)
  if (scenario STREQUAL "wake")
    set(idle_args --idle-spin -1)
  endif()
  add_test(NAME reactor_queues_test_${scenario}
           COMMAND reactor_queues_test --threads 8 ${idle_args} --scenario ${scenario})
  set_tests_properties(reactor_queues_test_${scenario} PROPERTIES TIMEOUT 120 LABELS "unit")
endforeach()

# Shared queues (docs/reactor-queues.md, kind 3): the batch-claim ring on
# plain threads, then a worker pool of reactors that subscribe to a queue.
add_executable(batch_ring_test queues/batch_ring_test.cpp)
target_link_libraries(batch_ring_test PRIVATE ReactorLib)
add_test(NAME batch_ring_test COMMAND batch_ring_test)
set_tests_properties(batch_ring_test PROPERTIES TIMEOUT 300 LABELS "unit")

add_executable(reactor_shared_queue_test queues/reactor_shared_queue_test.cpp)
target_link_libraries(reactor_shared_queue_test PRIVATE ReactorLib)
foreach(scenario pool4 pool8 overflow subscribe close calls memory long)
  add_test(NAME reactor_shared_queue_test_${scenario}
           COMMAND reactor_shared_queue_test --threads 12 --scenario ${scenario})
  set_tests_properties(reactor_shared_queue_test_${scenario} PROPERTIES TIMEOUT 180 LABELS "unit")
endforeach()
