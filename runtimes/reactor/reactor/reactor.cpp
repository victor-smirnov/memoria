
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

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/core/tools/time.hpp>
#include <memoria/core/memory/heaps.hpp>

#include <algorithm>
#include <memory>
#include <chrono>

#include <x86intrin.h>

namespace memoria {
namespace reactor {

thread_local Reactor* Reactor::local_engine_ = nullptr;    

constinit thread_local Outgoing* Outgoing::current_ = nullptr;

bool has_engine() {
    return Reactor::local_engine_ != nullptr;
}


Reactor& engine() 
{
	if (Reactor::local_engine_ == nullptr) {
		std::cout << "No reactor" << std::endl;
	}

    BOOST_ASSERT_MSG(Reactor::local_engine_ != nullptr, "Reactor hasn't been initialized");
    
    return *Reactor::local_engine_;
}

void Reactor::start()
{
    if (own_thread_)
    {
        worker_ = std::thread([this](){
            local_engine_ = this;
            event_loop(app().iopoll_timeout());
        });
    }
    else {
        local_engine_ = this;
    }
}

void Reactor::event_loop (uint64_t iopoll_timeout)
{
    // The thread's memory, malloc included, comes from its CPU's heap
    // (docs/memory-design.md).
    memory::bind_thread(cpu_, memory::Routing::MALLOC);
    accepting_.store(true, std::memory_order_release);
    // From here on this thread's sends go over the matrix and never wait,
    // and its frees of other CPUs' blocks travel there in batches.
    Outgoing::install(&outgoing_);
    SharedOutgoing::install(&shared_out_);
    memory::start_remote_batches(&Reactor::send_free_batch, this);

    scheduler_ = std::make_unique<fibers::Scheduler>(fibers::SchedulerOptions{
        .default_stack_size = FIBER_STACK_SIZE,
        .stack_cache_size = 8
    });
    running_ = true;
    
    CallDuration fiber_stat;
    CallDuration yield_stat;
    CallDuration finish_stat;
        
    auto process_fn = [&](Message* msg) {
        if (msg->is_return())
        {
            withTime(finish_stat, [&]{
                msg->finish();
            });
        }
        else if (msg->is_run_in_fiber()) {
            withTime(fiber_stat, [&]{
                fibers::fiber ff(fibers::launch::dispatch, [&, msg](){
                    msg->process();
                    if (!msg->is_one_way())
                    {
                        smp_->submit_to(msg->cpu(), msg);
                    }
                    else {
                        msg->dispose();
                    }
                });

                ff.detach();
            });
        }
        else {
            msg->process();
            if (!msg->is_one_way())
            {
                smp_->submit_to(msg->cpu(), msg);
            }
            else {
                msg->dispose();
            }
        }
    };

    bool restart_iocontext{};

    uint64_t io_poll_batch = 32;
    while(running_)
    {
        // Blocks of this CPU that threads other than reactors freed (the
        // reactors' frees arrive in batches with the messages).
        memory::drain_remote_frees();

        if (++io_poll_cnt_ >= io_poll_batch)
        {
            io_poll_cnt_ = 0;

            bool use_long_timeout{};

//            if (this->idle_ticks() >= io_poll_batch)
//            {
//                auto duration = this->idle_duration();
//                if (duration > 10)
//                {
//                    use_long_timeout = true;
//                }
//            }

            io_poller_.poll(use_long_timeout ? iopoll_timeout : 0);
            
            while (ring_buffer_.available())
            {
                this->reset_idle_ticks();
                auto msg = ring_buffer_.pop_back();
                if (msg) {
                    process_fn(msg);
                }
            }
        }

        if (MMA_UNLIKELY(event_loop_tasks_.size() > 0))
        {
            for (auto& task : event_loop_tasks_) {
                task();
            }

            event_loop_tasks_.clear();
        }
        
        // The matrix (every ring's published items) and the queue from
        // threads that are not reactors. The replies to each ring's
        // messages are published before the next ring is read.
        incoming_.receive(process_fn, [this] { outgoing_.publish_all(); });

        // Shared queues: at most one batch from each.
        if (!subscriptions_.empty()) {
            take_shared_tasks();
        }

        auto acct0 = scheduler_->stats().switches;

        withTime(yield_stat, [&]{
            scheduler_->yield();
        });

        auto acct1 = scheduler_->stats().switches;

        if (acct1 - acct0 <= service_fibers_) {
            this->inc_idle_ticks();
        }
        else {
            this->reset_idle_ticks();
        }

        // The end of the iteration: the lists for shared queues and the
        // overflow lists of the matrix are retried (once per iteration, not
        // on every send), the batched remote frees go out, and everything
        // written this iteration is published.
        shared_out_.flush();
        outgoing_.flush();
    }

    // Tasks for shared queues that do not fit now are dropped: the
    // reactors are stopping. This CPU takes no more tasks.
    shared_out_.flush();
    uint64_t shared_dropped = shared_out_.drop_all();
    SharedOutgoing::install(nullptr);
    for (SharedQueuePtr& q : subscriptions_) {
        q->subscribers_.fetch_sub(1, std::memory_order_acq_rel);
    }
    subscriptions_.clear();

    // Messages sent to this CPU from now on would not run; CPU tasks are
    // done by their senders instead (memory::CpuOwnedPtr).
    accepting_.store(false, std::memory_order_release);
    smp_->inbox(cpu_)->close();

    // Frees of other CPUs' blocks go through the owners' queues from here
    // on, the ones still batched included.
    memory::stop_remote_batches();

    // The overflow lists go out to the CPUs whose event loops still run (the
    // shutdown messages of the others may be among them). Those for CPUs
    // that stopped would never run, as messages left in their rings; they
    // are dropped.
    outgoing_.flush();
    while (outgoing_.pending() > 0)
    {
        outgoing_.drop_if([](int cpu) { return !app().accepting(cpu); });
        if (outgoing_.pending() > 0) {
            std::this_thread::yield();
        }
        outgoing_.flush();
    }
    Outgoing::install(nullptr);

    (void)stdout_stream().close();   // the console streams close without failing
    (void)stderr_stream().close();
    
    if (app().is_debug()) 
    {
        SBuf buf;
        OutgoingStats out = outgoing_.stats();
        buf << "Event Loop finished for " << cpu_ << " yields: " << yield_stat << ", new fibers: " << (fiber_stat) << ", finishes: " << finish_stat
            << ", sent: " << out.sent << ", overflowed: " << out.overflowed << ", max overflow: " << out.max_overflow
            << ", flushes: " << out.flushes << ", dropped: " << out.dropped
            << ", shared tasks dropped: " << shared_dropped << "\n";
    
        std::cout << buf.str();
    }
    
    thread_pool_.stop_workers();

    // Fibers still blocked here are reported and leaked by the scheduler.
    scheduler_.reset();

    // Frees queued to this CPU from now on are done by the freeing threads
    // (docs/memory-design.md, "Shutdown").
    memory::bind_thread(-1);
}

bool Reactor::subscribe_here(const SharedQueuePtr& queue)
{
    if (subscribed(*queue)) {
        return false;
    }
    auto pending = std::find(unsubscribed_.begin(), unsubscribed_.end(), queue.get());
    if (pending != unsubscribed_.end()) {
        // Unsubscribed during this walk and subscribed again: it stays.
        unsubscribed_.erase(pending);
        return true;
    }
    subscriptions_.push_back(queue);
    queue->subscribers_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

bool Reactor::unsubscribe_here(const SharedQueue& queue)
{
    if (!subscribed(queue)) {
        return false;
    }
    if (taking_shared_) {
        // A task of the walk below did it: the queue goes after the walk.
        unsubscribed_.push_back(&queue);
        return true;
    }
    for (size_t c = 0; c < subscriptions_.size(); c++) {
        if (subscriptions_[c].get() == &queue) {
            subscriptions_[c]->subscribers_.fetch_sub(1, std::memory_order_acq_rel);
            subscriptions_.erase(subscriptions_.begin() + static_cast<ptrdiff_t>(c));
            break;
        }
    }
    return true;
}

bool Reactor::subscribed(const SharedQueue& queue) const
{
    for (const SharedQueuePtr& q : subscriptions_) {
        if (q.get() == &queue) {
            return std::find(unsubscribed_.begin(), unsubscribed_.end(), &queue) == unsubscribed_.end();
        }
    }
    return false;
}

void Reactor::take_shared_tasks()
{
    taking_shared_ = true;
    // By index: a task may subscribe this CPU to another queue, which grows
    // the vector; the queues themselves do not move.
    for (size_t c = 0; c < subscriptions_.size(); c++) {
        SharedQueue* q = subscriptions_[c].get();
        q->take(cpu_, [this, q](Message* msg) { run_shared_task(*q, msg); });
    }
    taking_shared_ = false;
    if (MMA_UNLIKELY(!unsubscribed_.empty())) {
        std::vector<const SharedQueue*> gone = std::move(unsubscribed_);
        unsubscribed_.clear();
        for (const SharedQueue* q : gone) {
            unsubscribe_here(*q);
        }
    }
}

void Reactor::run_shared_task(SharedQueue& queue, Message* msg) noexcept
{
#ifndef NDEBUG
    in_shared_task_ = true;
    uint64_t t0 = __rdtsc();
#endif
    msg->process();
#ifndef NDEBUG
    uint64_t ticks = __rdtsc() - t0;
    in_shared_task_ = false;
    if (MMA_UNLIKELY(ticks > queue.long_task_ticks())) {
        queue.report_long_task(cpu_, *msg, ticks);
    }
#else
    (void)queue;
#endif
    if (msg->is_one_way()) {
        msg->dispose();
    }
    else {
        // A call: the result goes back to the submitter's CPU over the matrix.
        smp_->submit_to(msg->cpu(), msg);
    }
}

bool Reactor::send_free_batch(void* reactor, int owner, void* batch) noexcept
{
    auto* self = static_cast<Reactor*>(reactor);
    // A CPU whose event loop has ended takes no more batches; its blocks are
    // freed as other threads free them. A batch put into the ring of a CPU
    // that stops before taking it is freed after all reactors stop
    // (SmpBase::free_batches_left()).
    if (MMA_UNLIKELY(owner >= self->cpu_num() || !app().accepting(owner))) {
        memory::free_remote_batch(batch);
        return true;
    }
    return self->outgoing_.send_free_batch(owner, batch);
}


int32_t current_cpu() {
    return engine().cpu();
}

int32_t number_of_cpus() {
    return engine().cpu_num();
}

}}
