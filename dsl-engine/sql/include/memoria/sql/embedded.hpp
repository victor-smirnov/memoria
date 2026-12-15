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

// The reactors of the SQL engine's embedded entry points: the C API (and the
// language packages over it) and msql's local mode (docs/session-store-design.md,
// 7.3.7, SS6e). A database opened there gets a home reactor; every call on it
// runs on that reactor, in a fiber, while the calling thread waits.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

namespace memoria::reactor { class Reactor; }
namespace memoria::fibers { class FiberContext; }

namespace memoria::sql::embedded {

// A call running on a home reactor, as its fiber sees it.
class Call {
public:
    // From the call's fiber: `fn` run on the calling thread (a COPY stream's
    // callback is the application's: Python's needs the GIL, Node's its
    // isolate); the fiber waits for it. A call made on the home itself
    // (the caller is that reactor) runs `fn` in place.
    void on_caller(std::function_ref<void()> fn) noexcept;

private:
    friend bool run(int, std::function_ref<void(Call&)>) noexcept;

    enum : uint32_t { RUNNING, CALLBACK, DONE };
    std::atomic<uint32_t> state_{RUNNING};
    std::function_ref<void()>* callback_{};
    fibers::FiberContext* fiber_{};
    int cpu_{-1};
    bool in_place_{};
};

// The home of a database opened now (round robin over the reactors); starts
// the reactors at the first. -1: none (a process forked after they started,
// or stopped at exit).
int place() noexcept;

// `fn` on reactor `home`, in a fiber; the calling thread waits for its end
// (a fiber of a reactor waits as a fiber). False: no reactors (fn not run).
bool run(int home, std::function_ref<void(Call&)> fn) noexcept;

// The reactors (MSQL_REACTORS, default min(4, the hardware's threads)); 0
// before they start.
int reactors() noexcept;

}
