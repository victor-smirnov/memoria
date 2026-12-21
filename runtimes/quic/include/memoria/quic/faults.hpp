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

// Fault injection for tests (docs/hrpc-quic.md, "Tests", step 9): a filter
// on the datagrams of a client connection or of a server endpoint that drops,
// delays, reorders and duplicates them by rule, and that moves a client to a
// new path (NAT rebinding, active migration) at a chosen datagram.
//
//   auto faults = std::make_shared<FaultInjector>(FaultInjector::seed_from_env());
//   faults->add(FaultRule::loss(0.05, FaultDirection::BOTH));
//   client_config.faults = faults;          // QuicClientConfig, or QuicConfig for an endpoint
//
// Without an injector in the configuration (the default) the packet paths
// test one null pointer per datagram and nothing else runs. The injector and
// the connections that use it belong to one reactor thread.

#include <memoria/reactor/socket.hpp>
#include <memoria/reactor/udp_socket.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <vector>

namespace memoria::quic {

// Relative to the side that has the injector: what it sends, what reaches it.
enum class FaultDirection: uint8_t {
    SEND    = 1,
    RECEIVE = 2,
    BOTH    = 3,
};

enum class FaultAction: uint8_t {
    DROP,           // the datagram is lost
    DELAY,          // held for `delay`, then passed on; later ones may overtake it
    REORDER,        // held until `count` are held or the oldest has waited `delay`, then passed on newest first
    DUPLICATE,      // passed on, and a copy after `delay` (0: at once)
    REBIND,         // a client's: after this datagram is sent, a NAT rebinding (a new port, the same connection ID)
    MIGRATE,        // a client's: after this datagram is sent, an active migration (a new port and connection ID)
};

struct FaultRule {
    using Clock = std::chrono::steady_clock;

    FaultAction action{FaultAction::DROP};
    FaultDirection direction{FaultDirection::BOTH};
    // Of each datagram the rule matches, drawn from the injector's seed.
    double probability{1.0};
    // The datagrams it matches, by their number in their direction (counted
    // from 0 by the injector, every datagram that passes it): [first, last).
    uint64_t first{0};
    uint64_t last{UINT64_MAX};
    // And by time: [from, until).
    Clock::time_point from{};
    Clock::time_point until{Clock::time_point::max()};
    std::chrono::milliseconds delay{10};
    uint32_t count{4};

    // `rate` of the datagrams lost.
    static FaultRule loss(double rate, FaultDirection direction) {
        return FaultRule{.action = FaultAction::DROP, .direction = direction, .probability = rate};
    }
    // Every datagram lost for `length` from now.
    static FaultRule outage(std::chrono::milliseconds length, FaultDirection direction) {
        return FaultRule{.action = FaultAction::DROP, .direction = direction, .until = Clock::now() + length};
    }
};

struct FaultCounters {
    uint64_t seen{};
    uint64_t dropped{};
    uint64_t delayed{};
    uint64_t reordered{};
    uint64_t duplicated{};
};

struct FaultStats {
    FaultCounters send;
    FaultCounters receive;
    uint64_t path_changes{};
};

class FaultInjector {
public:
    using Clock = std::chrono::steady_clock;

    // What happens to one datagram.
    struct Verdict {
        bool drop{false};
        bool reorder{false};
        uint32_t reorder_count{0};
        std::chrono::milliseconds reorder_wait{};
        std::chrono::milliseconds delay{};          // 0: none
        bool duplicate{false};
        std::chrono::milliseconds copy_delay{};
        std::optional<FaultAction> path_change;     // REBIND or MIGRATE
    };

private:
    struct Entry {
        uint32_t id;
        FaultRule rule;
    };

    uint64_t seed_;
    std::mt19937_64 random_;
    std::vector<Entry> rules_;
    uint32_t next_id_{1};
    FaultStats stats_;

public:
    explicit FaultInjector(uint64_t seed) noexcept: seed_(seed), random_(seed) {}

    // The value of the environment variable `variable` (decimal or 0x...),
    // or a seed from the system's random source if it is not set.
    static uint64_t seed_from_env(const char* variable = "MEMORIA_QUIC_FAULT_SEED");

    uint64_t seed() const noexcept {return seed_;}

    // Rules apply in the order they were added; the first DROP that fires
    // drops the datagram and no later rule draws for it. Returns the rule's ID.
    uint32_t add(const FaultRule& rule);
    void remove(uint32_t id) noexcept;
    void clear() noexcept {rules_.clear();}
    std::size_t rules() const noexcept {return rules_.size();}

    // A path change after the next datagram sent (a client's).
    uint32_t change_path(bool nat_rebinding);

    const FaultStats& stats() const noexcept {return stats_;}
    // Datagrams seen in `direction` so far (SEND or RECEIVE).
    uint64_t seen(FaultDirection direction) const noexcept {
        return direction == FaultDirection::SEND ? stats_.send.seen : stats_.receive.seen;
    }

    // For the connections: the fate of the next datagram in `direction`
    // (SEND or RECEIVE), counted.
    Verdict judge(FaultDirection direction, Clock::time_point now);
    void count_path_change() noexcept {stats_.path_changes++;}
};


// The datagrams an injector holds back for one connection or endpoint, and a
// fiber that passes them on when their time comes. Its owner gives every
// datagram to pass(), which delivers it at once, drops it or holds it;
// `deliver` sends or reads it (in the caller's fiber for a datagram passed on
// at once, in the line's fiber for a held one).
class FaultLine {
public:
    using Clock = std::chrono::steady_clock;

    struct Datagram {
        FaultDirection direction{FaultDirection::SEND};
        std::vector<uint8_t> data;
        reactor::SocketAddress local;
        reactor::SocketAddress peer;
        reactor::Ecn ecn{reactor::Ecn::NOT_ECT};
    };
    using Deliver = std::function<void(FaultDirection, std::span<const uint8_t>, const reactor::SocketAddress& local,
                                       const reactor::SocketAddress& peer, reactor::Ecn)>;

private:
    struct Held {
        Clock::time_point due;
        Datagram datagram;
    };

    std::shared_ptr<FaultInjector> injector_;
    Deliver deliver_;
    std::deque<Held> held_;                 // DELAY and DUPLICATE copies, by time
    std::vector<Datagram> reorder_[2];      // per direction
    Clock::time_point reorder_due_[2]{Clock::time_point::max(), Clock::time_point::max()};

    fibers::mutex mutex_;
    fibers::condition_variable cv_;
    fibers::fiber fiber_;
    bool stopped_{false};

public:
    FaultLine(std::shared_ptr<FaultInjector> injector, Deliver deliver);
    ~FaultLine() noexcept;
    FaultLine(const FaultLine&) = delete;
    FaultLine& operator=(const FaultLine&) = delete;

    FaultInjector& injector() noexcept {return *injector_;}

    // One datagram; a path change the injector asks for after it (SEND).
    std::optional<FaultAction> pass(FaultDirection direction, std::span<const uint8_t> data,
                                    const reactor::SocketAddress& local, const reactor::SocketAddress& peer,
                                    reactor::Ecn ecn);

    // Drops what is held and ends the fiber.
    void stop() noexcept;

private:
    void hold(Clock::time_point due, Datagram&& datagram);
    void flush_reorder(int side);
    void run();
};

}
