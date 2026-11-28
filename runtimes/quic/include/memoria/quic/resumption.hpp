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

// What a QUIC client keeps of a server for its next connection to it
// (docs/hrpc-quic.md, "0-RTT and session tickets", as built in step 12): the
// server's TLS session tickets, each with the server's transport parameters
// of its connection (what 0-RTT will need; resumption alone does not use
// them), and the address validation token of the server's NEW_TOKEN frame.
//
//   auto store = QuicResumptionStore::make();
//   config.resumption = store;          // QuicClientConfig, every connection
//
// A connection takes one ticket and the token for its server when it starts
// and adds what the server sends. Tickets are used once (RFC 8446, C.4), and
// so is a token (RFC 9000, 8.1.3): a server sends new ones on every
// connection. Entries are kept by server name, port and the client's own
// certificate (TlsContext::certificate_id()): a ticket resumes the identity
// it was made with, so a client context with another certificate, or none,
// does not get it. The store may be shared by connections on any thread.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::quic {

struct QuicResumptionLimits {
    // Servers kept; past it the one used least recently goes.
    std::size_t servers{256};
    // Tickets kept per server (OpenSSL's servers send two per connection);
    // past it the oldest goes.
    std::size_t tickets{4};
};

class QuicResumptionStore {
public:
    using Limits = QuicResumptionLimits;

    struct Ticket {
        std::vector<uint8_t> session;               // i2d_SSL_SESSION()
        std::vector<uint8_t> transport_params;      // ngtcp2_conn_encode_0rtt_transport_params()
        std::chrono::system_clock::time_point expires;
    };

    struct Stats {
        uint64_t tickets_added{};
        uint64_t tickets_taken{};
        uint64_t tickets_expired{};     // dropped unused at their lifetime's end
        uint64_t tokens_added{};
        uint64_t tokens_taken{};
    };

    static std::shared_ptr<QuicResumptionStore> make(Limits limits = {});

    // The key of a server: its name (SNI), its port, this side's
    // certificate id ("" for none).
    static std::string key(std::string_view server_name, uint16_t port, std::string_view certificate_id);

    // A ticket for `key` that has not expired, the newest first; none if
    // there is none. It leaves the store.
    std::optional<Ticket> take_ticket(const std::string& key);
    void add_ticket(const std::string& key, Ticket ticket);

    // The token for `key`; it leaves the store. set_token() replaces it.
    std::optional<std::vector<uint8_t>> take_token(const std::string& key);
    void set_token(const std::string& key, std::vector<uint8_t> token);

    // What the store holds for `key` (tests).
    std::size_t tickets(const std::string& key) const;
    bool has_token(const std::string& key) const;

    void clear();
    Stats stats() const;

private:
    struct Entry {
        std::deque<Ticket> tickets;
        std::optional<std::vector<uint8_t>> token;
        std::list<std::string>::iterator order;
    };

    explicit QuicResumptionStore(Limits limits) noexcept: limits_(limits) {}
    Entry& entry(const std::string& key);
    void touch(Entry& e);

    Limits limits_;
    mutable std::mutex mutex_;          // held without a fiber switch
    std::unordered_map<std::string, Entry> entries_;
    std::list<std::string> order_;      // the most recently used first
    Stats stats_;
};

}
