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

#include <memoria/quic/resumption.hpp>

namespace memoria::quic {

std::shared_ptr<QuicResumptionStore> QuicResumptionStore::make(Limits limits)
{
    if (limits.servers == 0) {
        limits.servers = 1;
    }
    if (limits.tickets == 0) {
        limits.tickets = 1;
    }
    return std::shared_ptr<QuicResumptionStore>(new QuicResumptionStore(limits));
}

std::string QuicResumptionStore::key(std::string_view server_name, uint16_t port, std::string_view certificate_id)
{
    std::string k(server_name);
    k += '\0';
    k += std::to_string(port);
    k += '\0';
    k += certificate_id;
    return k;
}

QuicResumptionStore::Entry& QuicResumptionStore::entry(const std::string& key)
{
    auto it = entries_.find(key);
    if (it != entries_.end()) {
        touch(it->second);
        return it->second;
    }
    while (entries_.size() >= limits_.servers && !order_.empty()) {
        entries_.erase(order_.back());
        order_.pop_back();
    }
    order_.push_front(key);
    Entry& e = entries_[key];
    e.order = order_.begin();
    return e;
}

void QuicResumptionStore::touch(Entry& e)
{
    order_.splice(order_.begin(), order_, e.order);
}

std::optional<QuicResumptionStore::Ticket> QuicResumptionStore::take_ticket(const std::string& key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    Entry& e = it->second;
    touch(e);
    auto now = std::chrono::system_clock::now();
    while (!e.tickets.empty())
    {
        Ticket t = std::move(e.tickets.back());
        e.tickets.pop_back();
        if (t.expires > now) {
            stats_.tickets_taken++;
            return t;
        }
        stats_.tickets_expired++;
    }
    return std::nullopt;
}

void QuicResumptionStore::add_ticket(const std::string& key, Ticket ticket)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& e = entry(key);
    e.tickets.push_back(std::move(ticket));
    while (e.tickets.size() > limits_.tickets) {
        e.tickets.pop_front();
    }
    stats_.tickets_added++;
}

std::optional<std::vector<uint8_t>> QuicResumptionStore::take_token(const std::string& key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end() || !it->second.token) {
        return std::nullopt;
    }
    touch(it->second);
    std::optional<std::vector<uint8_t>> token = std::move(it->second.token);
    it->second.token.reset();
    stats_.tokens_taken++;
    return token;
}

void QuicResumptionStore::set_token(const std::string& key, std::vector<uint8_t> token)
{
    std::lock_guard<std::mutex> lock(mutex_);
    entry(key).token = std::move(token);
    stats_.tokens_added++;
}

std::size_t QuicResumptionStore::tickets(const std::string& key) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    return it == entries_.end() ? 0 : it->second.tickets.size();
}

bool QuicResumptionStore::has_token(const std::string& key) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(key);
    return it != entries_.end() && it->second.token.has_value();
}

void QuicResumptionStore::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    order_.clear();
}

QuicResumptionStore::Stats QuicResumptionStore::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}
