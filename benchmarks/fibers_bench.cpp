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

// Costs of the basic memoria::fibers operations on one thread.

#include <memoria/fibers/fibers.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace memoria::fibers;
using memoria::value_or_terminate;

namespace {

template <typename Fn>
void measure(const char* name, long ops, Fn&& fn)
{
    auto t0 = std::chrono::steady_clock::now();
    fn();
    auto t1 = std::chrono::steady_clock::now();

    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    std::printf("%-32s %10ld ops %10.1f ns/op\n", name, ops, ns / static_cast<double>(ops));
}

}

int main()
{
    constexpr long yields = 10'000'000;
    measure("yield, two fibers (per switch)", 2 * yields, [] {
        auto body = [] {
            for (long c = 0; c < yields; c++) {
                this_fiber::yield();
            }
        };
        fiber a(body), b(body);
        value_or_terminate(a.join());
        value_or_terminate(b.join());
    });

    constexpr long spawns = 1'000'000;
    measure("create, run and join a fiber", spawns, [] {
        for (long c = 0; c < spawns; c++) {
            value_or_terminate(fiber([]{}).join());
        }
    });

    measure("spawn and join, Expected<long> result", spawns, [] {
        long sum{};
        for (long c = 0; c < spawns; c++) {
            sum += value_or_terminate(spawn([c]() -> memoria::Expected<long> {return c;}).join());
        }
        if (sum != spawns * (spawns - 1) / 2) {
            std::abort();
        }
    });

    constexpr long handoffs = 1'000'000;
    measure("mutex handoff between 4 fibers", handoffs, [] {
        mutex mtx;
        long counter{};
        std::vector<fiber> workers;
        for (int c = 0; c < 4; c++) {
            workers.emplace_back([&] {
                for (long d = 0; d < handoffs / 4; d++) {
                    std::lock_guard<mutex> lock(mtx);
                    ++counter;
                    this_fiber::yield();
                }
            });
        }
        for (auto& ff: workers) {
            value_or_terminate(ff.join());
        }
    });

    auto stats = Scheduler::current().stats();
    std::printf(
        "switches %llu, stacks mapped %llu, reused %llu\n",
        static_cast<unsigned long long>(stats.switches),
        static_cast<unsigned long long>(stats.stacks.allocated),
        static_cast<unsigned long long>(stats.stacks.reused)
    );

    return 0;
}
