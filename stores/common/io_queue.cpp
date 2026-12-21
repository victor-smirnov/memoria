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

#include <memoria/store/device/io_queue.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <algorithm>
#include <chrono>

namespace memoria::store {

namespace {

// R1's last step: the request is complete, the fiber waiting for it woken
// (made ready; it runs at this thread's next scheduling point).
void set_complete(IoRequest& r) noexcept
{
    r.q_complete_ = true;
    if (fibers::FiberContext* waiter = std::exchange(r.q_waiter_, nullptr)) {
        fibers::Scheduler::current().resume(waiter);
    }
}

void call_done(IoRequest& r, Expected<void>&& status) noexcept
{
    if (r.done) {
        r.done(r, std::move(status));
    }
}

// The status of a part of a merged transfer: the transfer's, or an error of
// its code for every part but the first (errors are not copied).
Expected<void> part_status(const Expected<void>& status, const IoRequest& part, uint64_t from, uint64_t to)
{
    if (status) {
        return {};
    }
    return make_error(error_code(status.error()), "[{}, {}) is a part of the transfer of [{}, {}), which failed: {}",
                      part.pos, part.end(), from, to, status.error().message());
}

bool is_ordering(const IoRequest& r) noexcept {
    return r.op == IoOp::FLUSH || (r.op == IoOp::WRITE && (r.flags & IO_PREFLUSH));
}

void check_request(const IoRequest& r)
{
    const bool bufferless = r.op == IoOp::FLUSH || r.op == IoOp::DISCARD;
    if (bufferless ? !r.buffer.empty() : r.buffer.empty()) {
        panic("io queue: a {} request at {} with {} bytes: FLUSH and DISCARD carry none, READ and WRITE some",
              r.op == IoOp::FLUSH ? "FLUSH" : r.op == IoOp::DISCARD ? "DISCARD" : "READ/WRITE", r.pos,
              r.buffer.size());
    }
    if ((r.op == IoOp::DISCARD) != (r.length != 0)) {
        panic("io queue: a request at {} with length {}: a DISCARD has one, other requests none", r.pos, r.length);
    }
    if (r.op != IoOp::WRITE && (r.flags & (IO_PREFLUSH | IO_FUA))) {
        panic("io queue: a {} at {} with PREFLUSH or FUA: only writes take them",
              r.op == IoOp::FLUSH ? "FLUSH" : r.op == IoOp::DISCARD ? "DISCARD" : "READ", r.pos);
    }
    if (static_cast<size_t>(r.cls) >= IO_CLASSES) {
        panic("io queue: a request at {} of class {}: there are {} classes", r.pos, static_cast<int>(r.cls), IO_CLASSES);
    }
}

size_t read_reserve_of(const DeviceLimits& limits, const IoSchedulerParams& params)
{
    if (limits.depth == 0) {
        panic("io queue: a driver of depth 0 runs nothing");
    }
    size_t reserve = params.read_reserve == SIZE_MAX ? limits.depth / 4 : params.read_reserve;
    if (reserve >= limits.depth) {
        panic("io queue: a read reserve of {} tags leaves writes none of the depth {}", reserve, limits.depth);
    }
    return reserve;
}

void close_one(std::map<uint64_t, size_t>& open, uint64_t epoch) noexcept
{
    auto it = open.find(epoch);
    if (--it->second == 0) {
        open.erase(it);
    }
}

}

// ---------------------------------------------------------------- drivers

uint64_t IoDriver::now_ns() const noexcept
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void IoTransfer::complete(Expected<void>&& status) noexcept
{
    queue_->finish(*this, std::move(status));
}

void IoTransfer::complete_async(Expected<void>&& status) noexcept
{
    IoQueue* queue = queue_;
    queue->finish(*this, std::move(status));
    queue->dispatch_noexcept();
}

Expected<void> execute_transfer(BlockDevice& device_, const DeviceLimits& limits_, const IoTransfer& t)
{
    Expected<void> status;
    if (t.op == IoOp::FLUSH) {
        status = device_.barrier();
    }
    else if (t.op == IoOp::DISCARD) {
        status = device_.discard(t.pos, t.bytes);
    }
    else if (t.op == IoOp::READ) {
        if (t.parts.size() == 1) {
            std::span<uint8_t> seg = t.parts[0]->buffer;
            status = device_.readv(t.pos, std::span<const std::span<uint8_t>>(&seg, 1));
        }
        else {
            std::vector<std::span<uint8_t>> segs;
            segs.reserve(t.parts.size());
            for (IoRequest* r: t.parts) {
                segs.push_back(r->buffer);
            }
            status = device_.readv(t.pos, segs);
        }
    }
    else {
        if (t.flags & IO_PREFLUSH) {
            status = device_.barrier();
        }
        if (status) {
            const bool fua = t.flags & IO_FUA;
            const bool native = fua && limits_.native_fua;
            if (t.parts.size() == 1) {
                std::span<const uint8_t> seg = t.parts[0]->buffer;
                status = device_.writev(t.pos, std::span<const std::span<const uint8_t>>(&seg, 1), native);
            }
            else {
                std::vector<std::span<const uint8_t>> segs;
                segs.reserve(t.parts.size());
                for (IoRequest* r: t.parts) {
                    segs.push_back(r->buffer);
                }
                status = device_.writev(t.pos, segs, native);
            }
            if (status && fua && !native) {
                status = device_.barrier();
            }
        }
    }
    return status;
}

void SyncDriver::start(IoTransfer& t)
{
    t.complete(execute_transfer(device_, limits_, t));
}

// ---------------------------------------------------------------- IoQueue

IoQueue::IoQueue(IoDriver& driver, IoSchedulerParams params):
    driver_(driver), limits_(driver.limits()), params_(params), reserve_(read_reserve_of(limits_, params_))
{}

IoQueue::IoQueue(BlockDevice& device, IoSchedulerParams params):
    own_driver_(std::make_unique<SyncDriver>(device)), driver_(*own_driver_), limits_(driver_.limits()),
    params_(params), reserve_(read_reserve_of(limits_, params_))
{}

IoQueue::~IoQueue() noexcept
{
    if (queued_ || in_flight_) {
        panic("io queue: destroyed with {} requests queued and {} transfers in flight", queued_, in_flight_);
    }
}

IoRequest* IoQueue::enter_locked(IoRequest& r, uint64_t now)
{
    if (r.cls == IoClass::READAHEAD && queued_ >= params_.readahead_max_queued) {
        stats_.refused++;
        return &r;
    }

    r.q_complete_ = false;
    r.q_waiter_ = nullptr;
    r.q_deadline_ = now + params_.expire_ns[static_cast<size_t>(r.cls)];
    r.q_ordering_ = is_ordering(r);
    r.q_epoch_ = epoch_;
    if (r.op != IoOp::READ) {
        if (r.q_ordering_) {
            orders_open_[epoch_]++;
            epoch_++;
        }
        else {
            writes_open_[epoch_]++;
        }
    }

    ClassQueue& q = classes_[static_cast<size_t>(r.cls)];
    if (r.op == IoOp::FLUSH) {
        q.flushes.push_back(&r);
    }
    else {
        r.q_at_ = q.by_pos.emplace(r.pos, &r);
        stats_.requests++;
    }
    r.q_prev_ = q.tail;
    r.q_next_ = nullptr;
    if (q.tail) {
        q.tail->q_next_ = &r;
    }
    else {
        q.head = &r;
    }
    q.tail = &r;
    queued_++;
    return nullptr;
}

void IoQueue::remove_locked(IoRequest& r)
{
    ClassQueue& q = classes_[static_cast<size_t>(r.cls)];
    (r.q_prev_ ? r.q_prev_->q_next_ : q.head) = r.q_next_;
    (r.q_next_ ? r.q_next_->q_prev_ : q.tail) = r.q_prev_;
    r.q_prev_ = r.q_next_ = nullptr;
    if (r.op == IoOp::FLUSH) {
        q.flushes.erase(std::find(q.flushes.begin(), q.flushes.end(), &r));
    }
    else {
        q.by_pos.erase(r.q_at_);
    }
    queued_--;
}

bool IoQueue::dispatchable_locked(const IoRequest& r) const
{
    if (r.op == IoOp::READ) {
        return true;
    }
    if (!r.q_ordering_) {
        // No ordering request of an earlier epoch is open.
        return orders_open_.empty() || orders_open_.begin()->first >= r.q_epoch_;
    }
    // An ordering request: every write of its epoch and before has completed,
    // and every earlier ordering request.
    if (!writes_open_.empty() && writes_open_.begin()->first <= r.q_epoch_) {
        return false;
    }
    return orders_open_.begin()->first == r.q_epoch_;
}

IoRequest* IoQueue::sweep_locked(ClassQueue& q) const
{
    auto from = q.by_pos.lower_bound(q.last_pos);
    for (auto it = from; it != q.by_pos.end(); ++it) {
        if (dispatchable_locked(*it->second)) {
            return it->second;
        }
    }
    for (auto it = q.by_pos.begin(); it != from; ++it) {
        if (dispatchable_locked(*it->second)) {
            return it->second;
        }
    }
    return nullptr;
}

std::unique_ptr<IoTransfer> IoQueue::pick_locked(uint64_t now)
{
    if (in_flight_ >= limits_.depth || queued_ == 0) {
        return nullptr;
    }
    // Writes and flushes take at most depth - reserve tags, counted among
    // themselves: reads in flight do not take them (counted with reads, an
    // expired write backlog held every read: S1).
    const bool write_tag = writes_in_flight_ < limits_.depth - reserve_;

    // A passed deadline first: the earliest, of the dispatchable requests.
    IoRequest* expired = nullptr;
    for (ClassQueue& q: classes_) {
        for (IoRequest* r = q.head; r && r->q_deadline_ <= now; r = r->q_next_) {
            if (dispatchable_locked(*r)) {
                if (!expired || r->q_deadline_ < expired->q_deadline_) {
                    expired = r;
                }
                break;
            }
        }
    }

    // An expired write without a tag waits for a write's to free (reads
    // take the other tags meanwhile: they do not hold the writes' ones).
    IoRequest* first = nullptr;
    if (expired && (expired->op == IoOp::READ || write_tag)) {
        first = expired;
        stats_.expired++;
    }
    if (!first) {
        for (ClassQueue& q: classes_) {
            if (!q.flushes.empty() && write_tag && dispatchable_locked(*q.flushes.front())) {
                first = q.flushes.front();
                break;
            }
            IoRequest* r = sweep_locked(q);
            if (!r || (r->op != IoOp::READ && !write_tag)) {
                continue;
            }
            first = r;
            break;
        }
    }
    if (!first) {
        return nullptr;
    }

    std::unique_ptr<IoTransfer> t;
    if (free_transfers_.empty()) {
        t = std::make_unique<IoTransfer>();
    }
    else {
        t = std::move(free_transfers_.back());
        free_transfers_.pop_back();
        t->parts.clear();
    }
    t->op = first->op;
    t->cls = first->cls;
    t->flags = first->flags;
    t->pos = first->pos;
    t->bytes = first->op == IoOp::DISCARD ? first->length : first->buffer.size();
    t->queue_ = this;
    t->parts.push_back(first);

    ClassQueue& q = classes_[static_cast<size_t>(first->cls)];
    if ((first->op == IoOp::READ || first->op == IoOp::WRITE) && first->flags == IO_NONE) {
        uint64_t end = first->end();
        for (auto it = std::next(first->q_at_); it != q.by_pos.end() && it->first == end; ++it) {
            IoRequest* n = it->second;
            if (n->op != first->op || n->flags != IO_NONE || t->parts.size() >= limits_.max_segments ||
                t->bytes + n->buffer.size() > limits_.max_bytes || !dispatchable_locked(*n)) {
                break;
            }
            t->parts.push_back(n);
            t->bytes += n->buffer.size();
            end = n->end();
        }
    }
    for (IoRequest* r: t->parts) {
        remove_locked(*r);
    }
    if (first->op != IoOp::FLUSH) {
        q.last_pos = t->pos + t->bytes;
    }

    in_flight_++;
    if (t->op != IoOp::READ) {
        writes_in_flight_++;
    }
    stats_.max_in_flight = std::max<uint64_t>(stats_.max_in_flight, in_flight_);
    stats_.merged += t->parts.size() - 1;
    if (t->op == IoOp::READ) {
        stats_.reads++;
        stats_.bytes_read += t->bytes;
    }
    else if (t->op == IoOp::WRITE) {
        stats_.writes++;
        stats_.bytes_written += t->bytes;
        stats_.barriers += (t->flags & IO_PREFLUSH) != 0;
        if (t->flags & IO_FUA) {
            (limits_.native_fua ? stats_.fua_writes : stats_.barriers)++;
        }
    }
    else if (t->op == IoOp::DISCARD) {
        stats_.discards++;
        stats_.bytes_discarded += t->bytes;
    }
    else {
        stats_.barriers++;
    }
    return t;
}

void IoQueue::dispatch()
{
    bool started = false;
    while (true) {
        std::unique_ptr<IoTransfer> t;
        {
            const uint64_t now = driver_.now_ns();
            t = pick_locked(now);
        }
        if (!t) {
            break;
        }
        // Owned by the driver until it completes it (finish() takes it back).
        driver_.start(*t.release());
        started = true;
    }
    if (started) {
        driver_.flush_starts();
    }
}

void IoQueue::finish(IoTransfer& t, Expected<void>&& status) noexcept
{
    {
        in_flight_--;
        if (t.op != IoOp::READ) {
            writes_in_flight_--;
        }
        for (IoRequest* r: t.parts) {
            if (r->op != IoOp::READ) {
                close_one(r->q_ordering_ ? orders_open_ : writes_open_, r->q_epoch_);
            }
        }
    }

    const uint64_t end = t.pos + t.bytes;
    for (size_t c = t.parts.size(); c-- > 1;) {
        call_done(*t.parts[c], part_status(status, *t.parts[c], t.pos, end));
    }
    call_done(*t.parts.front(), std::move(status));

    {
        // A woken waiter runs only at the next scheduling point, after this.
        for (IoRequest* r: t.parts) {
            set_complete(*r);
        }
        free_transfers_.emplace_back(&t);
        completions_.notify_all();
    }
}

void IoQueue::refuse(IoRequest& r) noexcept
{
    call_done(r, make_error(ErrorCode::REFUSED, "io queue: readahead of [{}, {}) refused: {} requests queued",
                            r.pos, r.end(), params_.readahead_max_queued));
    {
        set_complete(r);
        completions_.notify_all();
    }
}

void IoQueue::submit(IoRequest& request)
{
    check_request(request);
    IoRequest* refused;
    {
        const uint64_t now = driver_.now_ns();
        refused = enter_locked(request, now);
    }
    if (refused) {
        refuse(*refused);
    }
    else {
        dispatch();
    }
}

void IoQueue::wait(IoRequest& request)
{
    while (!request.q_complete_) {
        if (driver_.waiter_reaps() && driver_.reap(true)) {
            dispatch();
            continue;
        }
        // The fiber (or the thread's main context) is resumed by the one that
        // completes the request: a completion on this thread's event loop.
        fibers::Scheduler& scheduler = fibers::Scheduler::current();
        if (request.q_waiter_) {
            panic("io queue: the request at {} has a waiter already", request.pos);
        }
        request.q_waiter_ = scheduler.running();
        scheduler.suspend("io request");
    }
}

void IoQueue::wait_some()
{
    if (driver_.waiter_reaps()) {
        if (driver_.reap(true)) {
            dispatch();
        }
        else {
            // Nothing in flight: what the caller waits for is another
            // fiber's step (a loader made ready by an earlier reap, which
            // changes the entry's state when it runs). A context that reaps
            // never waits for a completion nobody would reap: it lets the
            // others run (IQ12).
            fibers::this_fiber::yield();
        }
        return;
    }
    completions_.wait("io completion");
}

void IoQueue::dispatch_noexcept() noexcept
{
    dispatch();
}

void IoQueue::poll(bool wait)
{
    driver_.reap(wait);
    dispatch();
}

size_t IoQueue::queued() const
{
    return queued_;
}

size_t IoQueue::in_flight() const
{
    return in_flight_;
}

IoQueueStats IoQueue::stats() const
{
    return stats_;
}

// ---------------------------------------------------------------- Plug

void IoQueue::Plug::submit()
{
    for (IoRequest* r: enter_all()) {
        queue_.wait(*r);
    }
}

void IoQueue::Plug::start()
{
    (void)enter_all();
}

std::vector<IoRequest*> IoQueue::Plug::enter_all()
{
    std::vector<IoRequest*> requests;
    requests.swap(requests_);
    if (requests.empty()) {
        return requests;
    }

    // R2: the stretches between ordering points hold no overlapping requests.
    std::vector<IoRequest*> stretch;
    auto check_stretch = [&] {
        std::sort(stretch.begin(), stretch.end(), [](const IoRequest* a, const IoRequest* b) { return a->pos < b->pos; });
        for (size_t c = 1; c < stretch.size(); c++) {
            if (stretch[c]->pos < stretch[c - 1]->end()) {
                panic("io queue: requests [{}, {}) and [{}, {}) of one plug overlap: their order is undefined (R2)",
                      stretch[c - 1]->pos, stretch[c - 1]->end(), stretch[c]->pos, stretch[c]->end());
            }
        }
        stretch.clear();
    };
    for (IoRequest* r: requests) {
        check_request(*r);
        if (is_ordering(*r)) {
            check_stretch();
        }
        if (r->op != IoOp::FLUSH) {
            stretch.push_back(r);
        }
    }
    check_stretch();

    std::vector<IoRequest*> refused;
    {
        const uint64_t now = queue_.driver_.now_ns();
        for (IoRequest* r: requests) {
            if (IoRequest* x = queue_.enter_locked(*r, now)) {
                refused.push_back(x);
            }
        }
    }
    for (IoRequest* r: refused) {
        queue_.refuse(*r);
    }
    queue_.dispatch();
    return requests;
}

IoQueue::Plug::~Plug() noexcept
{
    if (!requests_.empty()) {
        submit();
    }
}

// ---------------------------------------------------------------- helpers

namespace {

void store_status(IoRequest& r, Expected<void>&& status) noexcept {
    *static_cast<Expected<void>*>(r.context) = std::move(status);
}

}

Expected<void> IoQueue::read(uint64_t pos, std::span<uint8_t> out, IoClass cls)
{
    Expected<void> status;
    IoRequest r{.op = IoOp::READ, .cls = cls, .pos = pos, .buffer = out, .done = store_status, .context = &status};
    submit(r);
    wait(r);
    return status;
}

Expected<void> IoQueue::write(uint64_t pos, std::span<const uint8_t> in, IoClass cls, uint8_t flags)
{
    Expected<void> status;
    IoRequest r{.op = IoOp::WRITE, .cls = cls, .flags = flags, .pos = pos,
                .buffer = {const_cast<uint8_t*>(in.data()), in.size()}, .done = store_status, .context = &status};
    submit(r);
    wait(r);
    return status;
}

Expected<void> IoQueue::discard(uint64_t pos, uint64_t length, IoClass cls)
{
    Expected<void> status;
    IoRequest r{.op = IoOp::DISCARD, .cls = cls, .pos = pos, .length = length, .done = store_status, .context = &status};
    submit(r);
    wait(r);
    return status;
}

Expected<void> IoQueue::flush(IoClass cls)
{
    Expected<void> status;
    IoRequest r{.op = IoOp::FLUSH, .cls = cls, .done = store_status, .context = &status};
    submit(r);
    wait(r);
    return status;
}

}
