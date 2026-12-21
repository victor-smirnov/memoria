// Copyright 2026 Victor Smirnov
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

#include <memoria/core/memory/cpu_owned_ptr.hpp>

#include <atomic>

namespace memoria::memory {

namespace {
std::atomic<CpuTaskSender> cpu_task_sender{nullptr};
}

CpuTaskSender set_cpu_task_sender(CpuTaskSender sender) noexcept {
    return cpu_task_sender.exchange(sender, std::memory_order_acq_rel);
}

bool send_cpu_task(int cpu, CpuTask task, void* arg) noexcept
{
    CpuTaskSender sender = cpu_task_sender.load(std::memory_order_acquire);
    return sender && sender(cpu, task, arg);
}

}
