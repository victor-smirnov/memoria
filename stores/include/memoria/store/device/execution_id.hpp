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

#pragma once

#include <memoria/fibers/fiber.hpp>

#include <thread>

namespace memoria::store {

// Who runs: the thread and, on a thread with a scheduler, the fiber. A
// writer's mutations are its owner's (docs/write-transactions.md, W3).
struct ExecutionId {
    std::thread::id thread{};
    fibers::FiberId fiber{};

    static ExecutionId current() noexcept {
        return ExecutionId{std::this_thread::get_id(), fibers::this_fiber::get_id()};
    }

    bool operator==(const ExecutionId&) const noexcept = default;
};

}
