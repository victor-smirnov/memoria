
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

#pragma once

#include <memoria/core/tools/perror.hpp>
#include <memoria/reactor/inbox.hpp>
#include <memoria/reactor/message.hpp>

#include <vector>
#include <memory>
#include <tuple>
#include <type_traits>

namespace memoria {
namespace reactor {

// The queues between the CPUs (inbox.hpp): the SPSC matrix of the reactors,
// one queue per CPU for threads that are not reactors, and the CPUs' wake
// words.
template <typename MyType>
class SmpBase: public std::enable_shared_from_this<MyType> {

    using Base = std::enable_shared_from_this<MyType>;

    using Base::shared_from_this;

    int cpu_num_;

    // [receiver * cpu_num_ + sender]: a receiver's rings are adjacent.
    std::unique_ptr<SpscRing[]> rings_;
    std::vector<std::unique_ptr<ThreadInbox>> inboxes_;
    std::unique_ptr<WakeWord[]> wake_;

public:
    SmpBase(int cpu_num):
        cpu_num_(cpu_num)
    {
        if (cpu_num > 0)
        {
            register_process_barrier();
            rings_.reset(new SpscRing[static_cast<size_t>(cpu_num) * static_cast<size_t>(cpu_num)]);
            wake_.reset(new WakeWord[static_cast<size_t>(cpu_num)]);
            for (int c = 0; c < cpu_num; c++) {
                inboxes_.push_back(std::make_unique<ThreadInbox>());
            }
        }
        else {
            // Application checks --threads before it makes the Smp.
            panic("an Smp of {} CPUs", cpu_num);
        }
    }

    // Sends `msg` to `cpu`. On a reactor thread in its event loop it goes
    // over the matrix and never waits: a message that does not fit waits in
    // the reactor's overflow list. Any other thread uses `cpu`'s queue for
    // threads that are not reactors, and waits while that queue is at its
    // limit (docs/reactor-queues.md).
    bool submit_to(int cpu, Message* msg)
    {
        BOOST_ASSERT_MSG(cpu >= 0 && cpu < cpu_num_, "Invalid cpu number");
        if (Outgoing* outgoing = Outgoing::current(); MMA_LIKELY(outgoing != nullptr)) {
            outgoing->send(cpu, msg);
        }
        else {
            inboxes_[cpu]->send(msg);
            wake_[cpu].wake_if_sleeping();
        }
        return true;
    }

    InboxStats inbox_stats(int cpu) const
    {
        BOOST_ASSERT_MSG(cpu >= 0 && cpu < cpu_num_, "Invalid cpu number");
        InboxStats stats = inboxes_[cpu]->stats();
        stats.sleep_wakeups = wake_[cpu].wakeups();
        return stats;
    }

    SpscRing* rings() const {return rings_.get();}
    WakeWord* wake_words() const {return wake_.get();}
    WakeWord& wake_word(int cpu) const {return wake_[cpu];}
    ThreadInbox* inbox(int cpu) const {return inboxes_[cpu].get();}

    int cpu_num() const {return cpu_num_;}

    // After every reactor's event loop has ended: frees the batches of
    // remote frees left in the rings (sent to a CPU that stopped before it
    // took them). The messages left there are not run, as before.
    void free_batches_left()
    {
        const size_t n = static_cast<size_t>(cpu_num_) * static_cast<size_t>(cpu_num_);
        for (size_t r = 0; r < n; r++) {
            SpscRing& ring = rings_[r];
            uint64_t tail = ring.tail.load(std::memory_order_acquire);
            uint64_t head = ring.head.load(std::memory_order_relaxed);
            for (uint64_t h = head; h != tail; h++) {
                RingItem item = ring.slots[h & SpscRing::MASK];
                if (item & FREE_BATCH_TAG) {
                    ring.slots[h & SpscRing::MASK] = 0;
                    memory::free_remote_batch(reinterpret_cast<void*>(item & ~FREE_BATCH_TAG));
                }
            }
        }
    }

    friend class Application;
    friend class Reactor;

protected:

    std::shared_ptr<MyType> self() {
        return shared_from_this();
    }
};

}}
