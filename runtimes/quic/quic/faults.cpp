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

#include <memoria/quic/faults.hpp>

#include <algorithm>
#include <cstdlib>
#include <string>

namespace memoria::quic {

uint64_t FaultInjector::seed_from_env(const char* variable)
{
    if (const char* text = std::getenv(variable); text && *text) {
        return std::strtoull(text, nullptr, 0);
    }
    std::random_device device;
    return (static_cast<uint64_t>(device()) << 32) ^ device();
}

uint32_t FaultInjector::add(const FaultRule& rule)
{
    uint32_t id = next_id_++;
    rules_.push_back(Entry{id, rule});
    return id;
}

void FaultInjector::remove(uint32_t id) noexcept
{
    std::erase_if(rules_, [id](const Entry& e) { return e.id == id; });
}

uint32_t FaultInjector::change_path(bool nat_rebinding)
{
    uint64_t next = stats_.send.seen;
    return add(FaultRule{
        .action = nat_rebinding ? FaultAction::REBIND : FaultAction::MIGRATE,
        .direction = FaultDirection::SEND,
        .first = next,
        .last = next + 1,
    });
}

FaultInjector::Verdict FaultInjector::judge(FaultDirection direction, Clock::time_point now)
{
    FaultCounters& counters = direction == FaultDirection::SEND ? stats_.send : stats_.receive;
    uint64_t number = counters.seen++;
    Verdict v;
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    for (const Entry& e: rules_)
    {
        const FaultRule& r = e.rule;
        if ((static_cast<uint8_t>(r.direction) & static_cast<uint8_t>(direction)) == 0 ||
            number < r.first || number >= r.last || now < r.from || now >= r.until)
        {
            continue;
        }
        if (r.probability < 1.0 && uniform(random_) >= r.probability) {
            continue;
        }
        switch (r.action)
        {
            case FaultAction::DROP:
                v = Verdict{};
                v.drop = true;
                counters.dropped++;
                return v;
            case FaultAction::DELAY:
                v.delay = std::max(v.delay, r.delay);
                break;
            case FaultAction::REORDER:
                v.reorder = true;
                v.reorder_count = std::max<uint32_t>(r.count, 2);
                v.reorder_wait = r.delay;
                break;
            case FaultAction::DUPLICATE:
                v.duplicate = true;
                v.copy_delay = r.delay;
                break;
            case FaultAction::REBIND:
            case FaultAction::MIGRATE:
                if (direction == FaultDirection::SEND) {
                    v.path_change = r.action;
                }
                break;
        }
    }
    if (v.delay.count() > 0) {
        counters.delayed++;
        v.reorder = false;      // a delay is a reordering of its own
    }
    if (v.reorder) {
        counters.reordered++;
    }
    if (v.duplicate) {
        counters.duplicated++;
    }
    return v;
}


FaultLine::FaultLine(std::shared_ptr<FaultInjector> injector, Deliver deliver):
    injector_(std::move(injector)),
    deliver_(std::move(deliver))
{
    fiber_ = fibers::fiber(fibers::attributes{"quic faults"}, [this] { run(); });
}

FaultLine::~FaultLine() noexcept {
    stop();
}

void FaultLine::stop() noexcept
{
    if (!stopped_) {
        stopped_ = true;
        held_.clear();
        reorder_[0].clear();
        reorder_[1].clear();
        cv_.notify_all();
    }
    if (fiber_.joinable()) {
        (void)fiber_.join();
    }
}

std::optional<FaultAction> FaultLine::pass(FaultDirection direction, std::span<const uint8_t> data,
                                           const reactor::SocketAddress& local, const reactor::SocketAddress& peer,
                                           reactor::Ecn ecn)
{
    if (stopped_) {
        return std::nullopt;
    }
    auto now = Clock::now();
    FaultInjector::Verdict v = injector_->judge(direction, now);
    if (v.drop) {
        return std::nullopt;
    }
    auto copy = [&] {
        return Datagram{direction, std::vector<uint8_t>(data.begin(), data.end()), local, peer, ecn};
    };
    if (v.duplicate) {
        if (v.copy_delay.count() > 0) {
            hold(now + v.copy_delay, copy());
        }
        else {
            deliver_(direction, data, local, peer, ecn);
        }
    }
    if (v.delay.count() > 0) {
        hold(now + v.delay, copy());
    }
    else if (v.reorder)
    {
        int side = direction == FaultDirection::SEND ? 0 : 1;
        if (reorder_[side].empty()) {
            reorder_due_[side] = now + v.reorder_wait;
        }
        reorder_[side].push_back(copy());
        if (reorder_[side].size() >= v.reorder_count) {
            flush_reorder(side);
        }
        else {
            cv_.notify_all();
        }
    }
    else {
        deliver_(direction, data, local, peer, ecn);
    }
    return v.path_change;
}

void FaultLine::hold(Clock::time_point due, Datagram&& datagram)
{
    auto at = std::upper_bound(held_.begin(), held_.end(), due, [](Clock::time_point t, const Held& h) {
        return t < h.due;
    });
    held_.insert(at, Held{due, std::move(datagram)});
    cv_.notify_all();
}

void FaultLine::flush_reorder(int side)
{
    std::vector<Datagram> batch = std::move(reorder_[side]);
    reorder_[side].clear();
    reorder_due_[side] = Clock::time_point::max();
    for (auto it = batch.rbegin(); it != batch.rend() && !stopped_; ++it) {
        deliver_(it->direction, it->data, it->local, it->peer, it->ecn);
    }
}

void FaultLine::run()
{
    while (!stopped_)
    {
        auto now = Clock::now();
        auto next = std::min(reorder_due_[0], reorder_due_[1]);
        if (!held_.empty()) {
            next = std::min(next, held_.front().due);
        }
        if (next > now)
        {
            std::unique_lock<fibers::mutex> lock(mutex_);
            if (next == Clock::time_point::max()) {
                cv_.wait(lock);
            }
            else {
                cv_.wait_until(lock, next);
            }
            continue;
        }
        for (int side = 0; side < 2; side++) {
            if (reorder_due_[side] <= now) {
                flush_reorder(side);
            }
        }
        while (!held_.empty() && held_.front().due <= now && !stopped_)
        {
            Held h = std::move(held_.front());
            held_.pop_front();
            deliver_(h.datagram.direction, h.datagram.data, h.datagram.local, h.datagram.peer, h.datagram.ecn);
        }
    }
}

}
