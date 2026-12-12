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

#include <memoria/reactor/shared_queue.hpp>
#include <memoria/reactor/message/lambda_message.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>

#include <x86intrin.h>

namespace memoria::reactor {

constinit thread_local SharedOutgoing* SharedOutgoing::current_ = nullptr;

namespace {

inline void bump(std::atomic<uint64_t>& counter, uint64_t n = 1) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}

}

double tsc_ticks_per_ns() noexcept
{
    static const double ticks_per_ns = [] {
        using Clock = std::chrono::steady_clock;
        auto t0 = Clock::now();
        uint64_t c0 = __rdtsc();
        while (Clock::now() - t0 < std::chrono::milliseconds(2)) {
            _mm_pause();
        }
        uint64_t c1 = __rdtsc();
        double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
        double v = static_cast<double>(c1 - c0) / ns;
        return v > 0 ? v : 1.0;
    }();
    return ticks_per_ns;
}

void report_shared_task_failure(const std::string& what) noexcept {
    std::fprintf(stderr, "a fire-and-forget shared-queue task failed: %s\n", what.c_str());
}

void report_one_way_failure(const std::string& what) noexcept {
    std::fprintf(stderr, "a one-way message's function (run_at_async) failed: %s\n", what.c_str());
}



Expected<std::shared_ptr<SharedQueue>> SharedQueue::make(int cpus, const SharedQueueOptions& options)
{
    if (cpus < 1) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a shared queue for {} CPUs", cpus);
    }
    if (options.batch < MIN_BATCH || options.batch > MAX_BATCH) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a shared queue's batch of {}: must be {} to {}",
                          options.batch, MIN_BATCH, MAX_BATCH);
    }
    if (!std::has_single_bit(options.capacity) || options.capacity < 2 * options.batch) {
        return make_error(ErrorCode::INVALID_ARGUMENT,
                          "a shared queue's capacity of {}: must be a power of two, at least twice the batch ({})",
                          options.capacity, options.batch);
    }
    return std::make_shared<SharedQueue>(PrivateTag{}, cpus, options);
}

SharedQueue::SharedQueue(PrivateTag, int cpus, const SharedQueueOptions& options):
    ring_(options.capacity),
    batch_(options.batch),
    cpus_(cpus),
    long_task_ticks_(UINT64_MAX),
    slots_(new CpuSlot[static_cast<size_t>(cpus)])
{
#ifndef NDEBUG
    long_task_ticks_ = static_cast<uint64_t>(static_cast<double>(options.long_task_ns) * tsc_ticks_per_ns());
#endif
}

SharedQueue::~SharedQueue() noexcept
{
    // No reactor lists any task for this queue (a list holds a reference),
    // and no call waits (its fiber holds one): what is left are fire-and-
    // forget tasks, which nobody will run.
    ring_.drain_unsynchronized([](Message* msg) {
        msg->dispose();
    });
}

Expected<void> SharedQueue::rejected() noexcept
{
    rejected_.fetch_add(1, std::memory_order_relaxed);
    return make_error(ErrorCode::CLOSED, "the shared queue is closed");
}

Expected<void> SharedQueue::submit(Message* msg, bool now) noexcept
{
    if (MMA_UNLIKELY(closed_.load(std::memory_order_relaxed))) {
        return rejected();
    }
    if (SharedOutgoing* out = SharedOutgoing::current(); MMA_LIKELY(out != nullptr)) {
        out->stage(*this, msg, now);
        return {};
    }
    return push_from_thread(msg);
}

Expected<void> SharedQueue::push_from_thread(Message* msg) noexcept
{
    for (int c = 0; c < SPINS; c++) {
        if (ring_.try_push(&msg, 1)) {
            wake_sleepers();
            return {};
        }
        if (closed_.load(std::memory_order_relaxed)) {
            return rejected();
        }
        _mm_pause();
    }

    thread_blocked_.fetch_add(1, std::memory_order_relaxed);
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    Expected<void> result{};
    while (true) {
        uint32_t epoch = epoch_.load(std::memory_order_acquire);
        if (closed_.load(std::memory_order_seq_cst)) {
            result = rejected();
            break;
        }
        if (ring_.try_push(&msg, 1)) {
            wake_sleepers();
            break;
        }
        epoch_.wait(epoch, std::memory_order_acquire);
    }
    waiters_.fetch_sub(1, std::memory_order_relaxed);
    return result;
}

void SharedQueue::wake_sleepers_slow() noexcept
{
    for (int c = 0; c < cpus_; c++) {
        CpuSlot& s = slots_[c];
        if (s.asleep.load(std::memory_order_relaxed)) {
            if (WakeWord* w = s.wake.load(std::memory_order_relaxed)) {
                w->wake_if_sleeping();
            }
        }
    }
}

void SharedQueue::wake_threads_slow() noexcept
{
    thread_wakeups_.fetch_add(1, std::memory_order_relaxed);
    epoch_.fetch_add(1, std::memory_order_release);
    epoch_.notify_all();
}

void SharedQueue::close() noexcept
{
    closed_.store(true, std::memory_order_seq_cst);
    epoch_.fetch_add(1, std::memory_order_release);
    epoch_.notify_all();
}

bool SharedQueue::push_list(CpuSlot& s) noexcept
{
    while (s.head) {
        Message* chunk[PUSH_CHUNK];
        size_t n = 0;
        Message* rest = s.head;
        while (rest && n < PUSH_CHUNK) {
            chunk[n++] = rest;
            rest = rest->next_out_;
        }
        size_t k = ring_.try_push(chunk, n);
        if (k > 0) {
            wake_sleepers();
        }
        // The pushed messages belong to the consumers now (they may already
        // run and reuse next_out_): the new head was found before the push.
        s.head = k == n ? rest : chunk[k];
        s.length -= k;
        if (!s.head) {
            s.tail = nullptr;
        }
        s.staged.store(s.length, std::memory_order_release);
        if (k < n) {
            bump(s.full_pushes);
            s.blocked = true;
            return false;
        }
    }
    return true;
}

bool SharedQueue::idle() const noexcept
{
    uint64_t staged = 0;
    for (int c = 0; c < cpus_; c++) {
        staged += slots_[c].staged.load(std::memory_order_acquire);
    }
    if (staged) {
        return false;
    }
    // A task is pushed before it leaves a list and completes after it is
    // taken. If no task was pushed between the two reads of the tail, the
    // completed tasks are of positions below it, and equal counts mean all
    // of them ran.
    uint64_t pushed = ring_.pushed();
    uint64_t completed = 0;
    for (int c = 0; c < cpus_; c++) {
        completed += slots_[c].completed.load(std::memory_order_acquire);
    }
    return completed == pushed && ring_.pushed() == pushed;
}

SharedQueueStats SharedQueue::stats() const noexcept
{
    SharedQueueStats st;
    st.capacity = ring_.capacity();
    st.batch = batch_;
    st.size = ring_.size();
    st.pushed = ring_.pushed();
    st.taken = ring_.popped();
    for (int c = 0; c < cpus_; c++) {
        const CpuSlot& s = slots_[c];
        st.completed += s.completed.load(std::memory_order_relaxed);
        st.batches += s.batches.load(std::memory_order_relaxed);
        st.staged += s.staged.load(std::memory_order_relaxed);
        st.max_staged = std::max(st.max_staged, s.max_staged.load(std::memory_order_relaxed));
        st.full_pushes += s.full_pushes.load(std::memory_order_relaxed);
        st.dropped += s.dropped.load(std::memory_order_relaxed);
        st.long_tasks += s.long_tasks.load(std::memory_order_relaxed);
    }
    st.thread_blocked = thread_blocked_.load(std::memory_order_relaxed);
    st.thread_wakeups = thread_wakeups_.load(std::memory_order_relaxed);
    st.rejected = rejected_.load(std::memory_order_relaxed);
    st.subscribers = subscribers_.load(std::memory_order_relaxed);
    st.closed = closed_.load(std::memory_order_relaxed);
    return st;
}

void SharedQueue::report_long_task(int cpu, Message& msg, uint64_t ticks) noexcept
{
    CpuSlot& s = slots_[cpu];
    bump(s.long_tasks);
    if (!s.long_reported) {
        // Once per CPU and queue; the rest are counted (stats().long_tasks).
        s.long_reported = true;
        double us = static_cast<double>(ticks) / tsc_ticks_per_ns() / 1000.0;
        std::string what = msg.describe();
        std::fprintf(stderr,
                     "a shared-queue task ran %.0f us on CPU %d, longer than the queue's limit; "
                     "tasks must not block: %s\n", us, cpu, what.c_str());
    }
}


void SharedOutgoing::stage(SharedQueue& q, Message* msg, bool now) noexcept
{
    SharedQueue::CpuSlot& s = q.slots_[cpu_];
    msg->next_out_ = nullptr;
    if (s.tail) {
        s.tail->next_out_ = msg;
    }
    else {
        s.head = msg;
    }
    s.tail = msg;
    s.length++;
    s.staged.store(s.length, std::memory_order_relaxed);
    if (MMA_UNLIKELY(s.length > s.max_staged.load(std::memory_order_relaxed))) {
        s.max_staged.store(s.length, std::memory_order_relaxed);
    }
    if (MMA_UNLIKELY(!s.listed)) {
        s.listed = true;
        listed_.push_back(q.shared_from_this());
    }
    if (!s.blocked && (now || s.length >= q.batch_)) {
        q.push_list(s);
    }
}

void SharedOutgoing::flush() noexcept
{
    for (size_t c = 0; c < listed_.size();) {
        SharedQueue& q = *listed_[c];
        SharedQueue::CpuSlot& s = q.slots_[cpu_];
        s.blocked = false;
        if (s.head) {
            q.push_list(s);
        }
        if (!s.head) {
            s.listed = false;
            listed_[c] = std::move(listed_.back());
            listed_.pop_back();
        }
        else {
            c++;
        }
    }
}

uint64_t SharedOutgoing::drop_all() noexcept
{
    uint64_t dropped = 0;
    for (SharedQueuePtr& q : listed_) {
        SharedQueue::CpuSlot& s = q->slots_[cpu_];
        uint64_t n = 0;
        for (Message* m = s.head; m;) {
            Message* next = m->next_out_;
            m->dispose();
            m = next;
            n++;
        }
        s.head = s.tail = nullptr;
        s.length = 0;
        s.listed = false;
        s.blocked = false;
        s.staged.store(0, std::memory_order_release);
        bump(s.dropped, n);
        dropped += n;
    }
    listed_.clear();
    return dropped;
}

uint64_t SharedOutgoing::pending() const noexcept
{
    uint64_t n = 0;
    for (const SharedQueuePtr& q : listed_) {
        n += q->slots_[cpu_].length;
    }
    return n;
}

}
