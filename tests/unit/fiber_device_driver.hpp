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

// An asynchronous driver on one thread, for tests of fiber concurrency
// (docs/swmr-aio-design.md, S5): start() queues a transfer and returns; a
// device fiber of the same thread completes queued transfers in a seeded
// random order, after a random number of yields, by complete_async(), as a
// ring's completions arrive on the event loop. A fiber that waits for I/O
// suspends, and the other fibers run meanwhile.

#pragma once

#include <memoria/store/device/io_queue.hpp>
#include <memoria/fibers/fibers.hpp>

#include <random>
#include <vector>

namespace memoria::tests {

class FiberDeviceDriver final: public store::IoDriver {
public:
    FiberDeviceDriver(store::BlockDevice& device, uint64_t seed, size_t depth = 32):
        device_(device), limits_(device.limits()), rng_(seed),
        fiber_({.name = "device"}, [this] { run(); })
    {
        limits_.depth = depth;
    }

    ~FiberDeviceDriver() noexcept override
    {
        stop_ = true;
        idle_.notify_all();
        (void)fiber_.join();
    }

    store::DeviceLimits limits() const noexcept override { return limits_; }

    void start(store::IoTransfer& t) override
    {
        pending_.push_back(&t);
        max_pending = std::max(max_pending, pending_.size());
        idle_.notify_all();
    }

    size_t completed{};
    size_t max_pending{};

private:
    void run()
    {
        while (true) {
            while (pending_.empty() && !stop_) {
                idle_.wait("device idle");
            }
            if (pending_.empty()) {
                return;
            }
            for (uint64_t y = rng_() % 4; y > 0; y--) {
                fibers::this_fiber::yield();
            }
            size_t i = rng_() % pending_.size();
            store::IoTransfer* t = pending_[i];
            pending_[i] = pending_.back();
            pending_.pop_back();
            completed++;
            t->complete_async(store::execute_transfer(device_, limits_, *t));
        }
    }

    store::BlockDevice& device_;
    store::DeviceLimits limits_;
    std::mt19937_64 rng_;
    std::vector<store::IoTransfer*> pending_;
    fibers::wait_list idle_;
    bool stop_{};
    fibers::fiber fiber_;
};

}
