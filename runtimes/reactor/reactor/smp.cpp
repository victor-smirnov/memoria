
// Copyright 2017 Victor Smirnov
// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <memoria/reactor/linux/linux_smp.hpp>

#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>

namespace memoria {
namespace reactor {

namespace {

// Set once, before the reactor threads start: true while membarrier is not
// registered, so senders fence themselves.
std::atomic<bool> fence_in_senders{true};

}

void register_process_barrier() noexcept
{
    if (!fence_in_senders.load(std::memory_order_relaxed)) {
        return;
    }
    long ok = syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0);
    if (ok == 0) {
        fence_in_senders.store(false, std::memory_order_relaxed);
    }
}

void process_barrier() noexcept
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!fence_in_senders.load(std::memory_order_relaxed)) {
        if (syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) != 0) {
            // Registered, so this does not fail; if it did, senders would
            // need their fence back, which they cannot get atomically.
            std::abort();
        }
    }
}

bool senders_fence() noexcept {
    return fence_in_senders.load(std::memory_order_relaxed);
}

}}
