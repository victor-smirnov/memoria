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

// The server side of QUIC on ngtcp2 (docs/http-design.md, "HTTP/3";
// docs/hrpc-quic.md, "Refactor").
//
// Packets in: the endpoint's receiver fiber (or the fiber of a packet another
// CPU forwarded) calls QuicServerConnection::on_packet(), which runs
// ngtcp2_conn_read_pkt; ngtcp2's callbacks go to the connection and its
// application, which record, post fibers and notify. Packets out: the
// connection's fiber runs ngtcp2_conn_write_aggregate_pkt (GSO buffers, the
// application's streams through write_pkt) and waits on a condition variable
// until something is kicked or ngtcp2's expiry passes.
//
// The application comes from the endpoint's registry when TLS selects its
// ALPN, inside the ClientHello's processing: its transport parameters replace
// the default application's there, before the handshake keys (and so the
// server's transport parameters) exist.

#include <memoria/quic/endpoint.hpp>

#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <cstring>

namespace memoria::quic {

namespace {

using namespace std::chrono_literals;

// Packets the receiver takes before it yields (docs/http-design.md,
// "Findings for all protocols": a fiber that never blocks holds the thread).
constexpr std::size_t PACKET_BUDGET = 64;
constexpr std::size_t RECEIVE_BATCH = 16;
// RFC 9001, 8.1.
constexpr uint8_t NO_APPLICATION_PROTOCOL = 120;

ngtcp2_path path_of(const reactor::SocketAddress& local, const reactor::SocketAddress& remote) noexcept
{
    ngtcp2_path path{};
    path.local.addr = const_cast<sockaddr*>(local.sockaddr_ptr());
    path.local.addrlen = local.length();
    path.remote.addr = const_cast<sockaddr*>(remote.sockaddr_ptr());
    path.remote.addrlen = remote.length();
    return path;
}

bool is_peer_gone(const Error& error) noexcept
{
    return has_error_code(error, ErrorCode::END_OF_FILE) || has_error_code(error, ErrorCode::CLOSED);
}

}

QuicStats& QuicStats::operator+=(const QuicStats& o) noexcept
{
    connections += o.connections;
    live_connections += o.live_connections;
    tls_failures += o.tls_failures;
    io_errors += o.io_errors;
    timeouts += o.timeouts;
    budget_yields += o.budget_yields;
    resets_received += o.resets_received;
    error_closes += o.error_closes;
    idle_closes += o.idle_closes;
    retries += o.retries;
    invalid_tokens += o.invalid_tokens;
    new_tokens_sent += o.new_tokens_sent;
    new_tokens_taken += o.new_tokens_taken;
    resumed_handshakes += o.resumed_handshakes;
    refused += o.refused;
    version_negotiations += o.version_negotiations;
    stateless_resets += o.stateless_resets;
    forwarded += o.forwarded;
    forwarded_in += o.forwarded_in;
    dropped += o.dropped;
    migrations += o.migrations;
    packets_received += o.packets_received;
    packets_sent += o.packets_sent;
    gso_buffers += o.gso_buffers;
    unknown_alpn += o.unknown_alpn;
    max_session_bytes = std::max(max_session_bytes, o.max_session_bytes);
    max_handshakes = std::max(max_handshakes, o.max_handshakes);
    return *this;
}


// ---------------------------------------------------------------- QuicEndpoint

QuicEndpoint::QuicEndpoint(QuicHost& host, QuicConfig config, QuicRegistry registry, std::shared_ptr<QuicRouter> router,
                           std::unique_ptr<CidCipher> cipher, reactor::UdpSocket socket):
    host_(host),
    config_(std::move(config)),
    registry_(std::move(registry)),
    router_(std::move(router)),
    cipher_(std::move(cipher)),
    socket_(std::move(socket)),
    local_(socket_.local_address()),
    cpu_(reactor::engine().cpu()),
    resets_(config_.stateless_reset_burst, config_.stateless_reset_rate)
{}

QuicEndpoint::~QuicEndpoint() noexcept {
    close();
}

Expected<std::unique_ptr<QuicEndpoint>> QuicEndpoint::start(QuicHost& host, QuicConfig config, QuicRegistry registry,
                                                            std::shared_ptr<QuicRouter> router)
{
    if (!config.tls || !config.tls->is_server()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} on {}:{}: the TLS context must be a server context for QUIC",
                          config.protocol, config.address, config.port);
    }
    if (registry.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} on {}:{}: no QUIC application is registered",
                          config.protocol, config.address, config.port);
    }
    for (auto& e: registry.entries())
    {
        const auto& offered = config.tls->alpn();
        if (std::find(offered.begin(), offered.end(), e.info.alpn) == offered.end()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} on {}:{}: the TLS context does not offer the ALPN '{}' of a "
                              "registered application", config.protocol, config.address, config.port, e.info.alpn);
        }
    }
    // Auto-tuning stops at the smallest ceiling of the port's applications
    // (QuicApplicationInfo::max_stream_window).
    for (auto& e: registry.entries()) {
        config.max_stream_window = window_ceiling(config.max_stream_window, e.info.max_stream_window);
        config.max_connection_window = window_ceiling(config.max_connection_window, e.info.max_connection_window);
    }
    int cpu = reactor::engine().cpu();
    if (!router || router->cpus() <= cpu) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the QUIC router has no slot for CPU {}", cpu);
    }
    if (router->endpoint(cpu)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the QUIC router has an endpoint on CPU {} already: "
                          "a port needs a router of its own", cpu);
    }
    reactor::UdpSocketOptions options;
    options.reuse_port = config.reuse_port;
    options.gro = config.gro;
    options.gso = config.gso;
    options.ecn = true;
    options.receive_buffer = config.receive_buffer;
    options.send_buffer = config.send_buffer;
    MEMORIA_TRY_CONTEXT(auto socket, reactor::UdpSocket::create(config.address, config.port, options),
                        "starting {} on {}:{}", config.protocol, config.address, config.port);
    LOGOS_TRY(auto cipher, CidCipher::make(*router));

    std::unique_ptr<QuicEndpoint> ep(new QuicEndpoint(host, std::move(config), std::move(registry), router,
                                                      std::move(cipher), std::move(socket)));
    router->set_endpoint(ep->cpu_, ep.get());
    QuicEndpoint* e = ep.get();
    if (e->config_.faults) {
        e->faults_ = std::make_unique<FaultLine>(e->config_.faults,
            [e](FaultDirection d, std::span<const uint8_t> data, const reactor::SocketAddress&,
                const reactor::SocketAddress& peer, reactor::Ecn ecn) {
                if (e->closed_) {
                    return;
                }
                if (d == FaultDirection::RECEIVE) {
                    e->on_packet(data, peer, ecn, false);
                    return;
                }
                reactor::SendDatagram dg{.data = data, .peer = &peer, .ecn = ecn};
                (void)e->socket_.send_all(std::span(&dg, 1));
            });
    }
    ep->receiver_ = fibers::fiber(fibers::attributes{"quic receiver"}, [e] { e->receive_loop(); });
    return ep;
}

void QuicEndpoint::close() noexcept
{
    if (closed_) {
        return;
    }
    closed_ = true;
    if (router_ && router_->endpoint(cpu_) == this) {
        router_->set_endpoint(cpu_, nullptr);
    }
    (void)socket_.close();          // wakes the receiver, and any fiber in send()
    if (receiver_.joinable()) {
        (void)receiver_.join();
    }
    if (faults_) {
        faults_->stop();
    }
    std::unique_lock<fibers::mutex> lock(mutex_);
    forwarded_done_.wait(lock, [this] { return forwarded_running_ == 0; });
}

void QuicEndpoint::link(QuicServerConnection* c) noexcept
{
    c->prev_ = nullptr;
    c->next_ = first_;
    if (first_) {
        first_->prev_ = c;
    }
    first_ = c;
}

void QuicEndpoint::unlink(QuicServerConnection* c) noexcept
{
    if (c->prev_) {
        c->prev_->next_ = c->next_;
    }
    else if (first_ == c) {
        first_ = c->next_;
    }
    if (c->next_) {
        c->next_->prev_ = c->prev_;
    }
    c->prev_ = c->next_ = nullptr;
}

void QuicEndpoint::check_deadlines(Clock::time_point now) noexcept
{
    for (QuicServerConnection* c = first_; c; c = c->next_) {
        c->check_deadlines(now);
    }
}

void QuicEndpoint::drain_connections() noexcept
{
    for (QuicServerConnection* c = first_; c; c = c->next_) {
        c->drain();
    }
}

void QuicEndpoint::abort_connections() noexcept
{
    for (QuicServerConnection* c = first_; c; c = c->next_) {
        c->abort();
    }
}

void QuicEndpoint::receive_loop()
{
    std::size_t buffer = config_.gro ? 65536 : 4096;
    std::vector<uint8_t> storage(RECEIVE_BATCH * buffer);
    std::vector<reactor::RecvDatagram> datagrams(RECEIVE_BATCH);
    for (std::size_t c = 0; c < RECEIVE_BATCH; c++) {
        datagrams[c].buffer = std::span<uint8_t>(storage.data() + c * buffer, buffer);
    }

    std::size_t budget = 0;
    uint64_t switches = switch_count();
    while (true)
    {
        auto n = socket_.receive(datagrams);
        if (!n) {
            if (closed_ || socket_.is_closed()) {
                return;
            }
            stats_.io_errors++;
            host_.report(n.error());
            fibers::this_fiber::sleep_for(1ms);
            continue;
        }
        if (*n == 0) {
            return;         // closed
        }
        if (switch_count() != switches) {
            budget = 0;
        }
        for (std::size_t c = 0; c < *n; c++)
        {
            const reactor::RecvDatagram& dg = datagrams[c];
            if (dg.truncated) {
                stats_.dropped++;
                continue;
            }
            for_each_segment(dg, [&](std::span<const uint8_t> packet) {
                if (faults_) [[unlikely]] {
                    (void)faults_->pass(FaultDirection::RECEIVE, packet, local_, dg.peer, dg.ecn);
                }
                else {
                    on_packet(packet, dg.peer, dg.ecn, false);
                }
                budget++;
            });
        }
        if (config_.yield_after_bytes && budget >= PACKET_BUDGET) {
            stats_.budget_yields++;
            fibers::this_fiber::yield();
            budget = 0;
        }
        switches = switch_count();
    }
}

void QuicEndpoint::on_packet(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn, bool forwarded)
{
    stats_.packets_received++;
    if (data.empty()) {
        stats_.dropped++;
        return;
    }
    ngtcp2_version_cid vc;
    int rv = ngtcp2_pkt_decode_version_cid(&vc, data.data(), data.size(), QUIC_CID_LEN);
    if (rv == NGTCP2_ERR_VERSION_NEGOTIATION) {
        send_version_negotiation(vc, peer);
        return;
    }
    if (rv != 0) {
        stats_.dropped++;
        return;
    }

    auto it = by_cid_.find(CidKey(vc.dcid, vc.dcidlen));
    if (it != by_cid_.end()) {
        it->second->on_packet(data, peer, ecn);
        return;
    }
    if (!forwarded)
    {
        // A connection of another CPU: the kernel's REUSEPORT hash sent the
        // client's new address (a NAT rebinding, a migration) here.
        int owner = cipher_->owner(vc.dcid, vc.dcidlen);
        if (owner >= 0 && owner != cpu_) {
            forward(owner, data, peer, ecn);
            return;
        }
    }
    on_unknown(data, peer, ecn, vc);
}

void QuicEndpoint::on_unknown(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn,
                              const ngtcp2_version_cid& vc)
{
    if (!(data[0] & 0x80))
    {
        // A short header for no connection: the client still thinks it
        // has one (this server lost it: a restart, an idle timeout).
        if (data.size() >= QUIC_CID_LEN + 22) {
            send_stateless_reset(data.size(), vc.dcid, vc.dcidlen, peer);
        }
        else {
            stats_.dropped++;
        }
        return;
    }

    ngtcp2_pkt_hd hd;
    if (ngtcp2_accept(&hd, data.data(), data.size()) != 0) {
        // Not an Initial that may start a connection (too short, 0-RTT, a
        // Handshake packet of a connection that is gone).
        stats_.dropped++;
        return;
    }
    if (!accepting_ || connections_ >= config_.max_connections) {
        stats_.refused++;
        send_stateless_close(hd, peer, NGTCP2_CONNECTION_REFUSED);
        return;
    }

    ngtcp2_cid odcid{};
    bool validated = false;
    bool retried = false;
    ngtcp2_token_type token_type = NGTCP2_TOKEN_TYPE_UNKNOWN;
    if (hd.tokenlen > 0 && hd.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_REGULAR)
    {
        // A NEW_TOKEN token of an earlier connection (RFC 9000, 8.1.3): it
        // validates the client's address; one that fails counts as none,
        // so a client under load gets a Retry instead.
        int verified;
        {
            SslCall call(nullptr);
            verified = ngtcp2_crypto_verify_regular_token(
                hd.token, hd.tokenlen, router_->new_token_secret().data(), router_->new_token_secret().size(),
                peer.sockaddr_ptr(), peer.length(), to_quic_duration(config_.new_token_lifetime), quic_system_now());
        }
        if (verified == 0 && config_.new_token_lifetime.count() > 0) {
            validated = true;
            token_type = NGTCP2_TOKEN_TYPE_NEW_TOKEN;
            stats_.new_tokens_taken++;
        }
        else {
            stats_.invalid_tokens++;
        }
    }
    else if (hd.tokenlen > 0 && hd.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2)
    {
        int verified;
        {
            SslCall call(nullptr);
            verified = ngtcp2_crypto_verify_retry_token2(&odcid, hd.token, hd.tokenlen, router_->token_secret().data(),
                                                         router_->token_secret().size(), hd.version,
                                                         peer.sockaddr_ptr(), peer.length(), &hd.dcid,
                                                         10 * NGTCP2_SECONDS, quic_system_now());
        }
        if (verified == 0) {
            validated = true;
            retried = true;
            token_type = NGTCP2_TOKEN_TYPE_RETRY;
        }
        else if (verified != NGTCP2_CRYPTO_ERR_UNREADABLE_TOKEN) {
            // Forged, expired, or for another address (RFC 9000, 8.1.3).
            stats_.invalid_tokens++;
            send_stateless_close(hd, peer, NGTCP2_INVALID_TOKEN);
            return;
        }
    }
    if (!validated)
    {
        // A token this server did not make, or one that failed, counts as
        // none.
        hd.token = nullptr;
        hd.tokenlen = 0;
        bool retry = config_.retry == QuicConfig::Retry::ALWAYS ||
                     (config_.retry == QuicConfig::Retry::UNDER_LOAD && handshakes_ >= config_.retry_above_handshakes);
        if (retry) {
            send_retry(hd, peer, data.size() * 3);
            return;
        }
    }

    auto connection = std::make_unique<QuicServerConnection>(*this, peer);
    if (auto init = connection->init(hd, retried ? &odcid : nullptr, token_type); !init) {
        stats_.io_errors++;
        host_.report(init.error());
        return;
    }
    QuicServerConnection* c = connection.get();
    connections_++;
    handshakes_++;
    stats_.connections++;
    stats_.live_connections++;
    stats_.max_handshakes = std::max<uint64_t>(stats_.max_handshakes, handshakes_);
    link(c);

    c->on_packet(data, peer, ecn);
    if (c->wants_retry()) {
        send_retry(hd, peer, data.size() * 3);
    }
    fibers::fiber(fibers::attributes{"quic connection", config_.fiber_stack_bytes},
        [this, conn = std::move(connection)]() mutable {
            conn->run();
            unlink(conn.get());
            conn.reset();
        }
    ).detach();
}

void QuicEndpoint::forward(int cpu, std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn)
{
    if (!router_->begin_forward(cpu)) {
        stats_.dropped++;       // QUIC recovers a lost packet
        return;
    }
    stats_.forwarded++;
    // A copy of the packet, a message to the owner CPU, a fiber there that
    // runs it, and a remote free of the copy: the cost of a client whose
    // packets the kernel hashes to the wrong CPU (docs/http-design.md).
    std::vector<uint8_t> copy(data.begin(), data.end());
    reactor::engine().run_at_async(cpu, [router = router_, cpu, copy = std::move(copy), peer, ecn]() {
        router->end_forward(cpu);
        if (QuicEndpoint* ep = router->endpoint(cpu)) {
            ep->receive_forwarded(copy, peer, ecn);
        }
    });
}

void QuicEndpoint::receive_forwarded(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn)
{
    forwarded_running_++;
    stats_.forwarded_in++;
    on_packet(data, peer, ecn, true);
    if (--forwarded_running_ == 0) {
        forwarded_done_.notify_all();
    }
}

bool QuicEndpoint::new_cid(ngtcp2_cid& cid, uint8_t* token) noexcept
{
    if (!cipher_->make_cid(cpu_, cid)) {
        return false;
    }
    return !token || reset_token(cid, token);
}

bool QuicEndpoint::reset_token(const ngtcp2_cid& cid, uint8_t* token) noexcept
{
    return ngtcp2_crypto_generate_stateless_reset_token(token, router_->token_secret().data(),
                                                        router_->token_secret().size(), &cid) == 0;
}

void QuicEndpoint::add_cid(const CidKey& key, QuicServerConnection* connection)
{
    // emplace: a client that picks the ID of another connection does not
    // take it over.
    by_cid_.emplace(key, connection);
}

void QuicEndpoint::remove_cid(const CidKey& key) noexcept {
    by_cid_.erase(key);
}

void QuicEndpoint::handshake_done() noexcept
{
    if (handshakes_ > 0) {
        handshakes_--;
    }
}

void QuicEndpoint::connection_ended(QuicServerConnection*, bool handshake_pending) noexcept
{
    connections_--;
    if (handshake_pending) {
        handshake_done();
    }
    stats_.live_connections--;
    host_.connection_ended();
}

Expected<void> QuicEndpoint::send(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn,
                                  std::size_t segment_size)
{
    reactor::SendDatagram dg{
        .data = data,
        .peer = &peer,
        .ecn = ecn,
        .segment_size = static_cast<uint16_t>(segment_size < data.size() ? segment_size : 0),
    };
    if (faults_) [[unlikely]]
    {
        // One datagram at a time through the injector.
        std::size_t segment = dg.segment_size ? dg.segment_size : data.size();
        for (std::size_t at = 0; at < data.size(); at += segment) {
            (void)faults_->pass(FaultDirection::SEND, data.subspan(at, std::min(segment, data.size() - at)), local_, peer, ecn);
        }
    }
    else {
        LOGOS_TRY_VOID(socket_.send_all(std::span(&dg, 1)));
    }
    stats_.gso_buffers++;
    stats_.packets_sent += dg.segment_size ? (data.size() + dg.segment_size - 1) / dg.segment_size : 1;
    return {};
}

void QuicEndpoint::send_version_negotiation(const ngtcp2_version_cid& vc, const reactor::SocketAddress& peer)
{
    stats_.version_negotiations++;
    // A reserved version (0x?a?a?a?a) first (RFC 9000, 6.3 and 15: greasing),
    // never the one the client tried, then ours.
    uint8_t grease[5];
    quic_random(grease, sizeof(grease));
    uint32_t reserved;
    std::memcpy(&reserved, grease + 1, sizeof(reserved));
    reserved = (reserved & 0xf0f0f0f0u) | 0x0a0a0a0au;
    if (reserved == vc.version) {
        reserved ^= 0x10000000u;
    }
    uint32_t versions[] = {reserved, NGTCP2_PROTO_VER_V1, NGTCP2_PROTO_VER_V2};
    uint8_t buf[256];
    ngtcp2_ssize n = ngtcp2_pkt_write_version_negotiation(buf, sizeof(buf), grease[0], vc.scid, vc.scidlen,
                                                          vc.dcid, vc.dcidlen, versions, std::size(versions));
    if (n <= 0) {
        return;
    }
    (void)send(std::span<const uint8_t>(buf, static_cast<std::size_t>(n)), peer, reactor::Ecn::NOT_ECT, 0);
}

void QuicEndpoint::send_retry(const ngtcp2_pkt_hd& hd, const reactor::SocketAddress& peer, std::size_t max_size)
{
    ngtcp2_cid scid;
    if (!cipher_->make_cid(cpu_, scid)) {
        return;
    }
    uint8_t token[NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2];
    uint8_t buf[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
    ngtcp2_ssize n;
    {
        SslCall call(nullptr);
        ngtcp2_ssize token_size = ngtcp2_crypto_generate_retry_token2(
            token, router_->token_secret().data(), router_->token_secret().size(), hd.version,
            peer.sockaddr_ptr(), peer.length(), &scid, &hd.dcid, quic_system_now());
        if (token_size < 0) {
            return;
        }
        n = ngtcp2_crypto_write_retry(buf, std::min(sizeof(buf), max_size), hd.version, &hd.scid, &scid, &hd.dcid,
                                      token, static_cast<std::size_t>(token_size));
    }
    if (n <= 0) {
        return;
    }
    stats_.retries++;
    (void)send(std::span<const uint8_t>(buf, static_cast<std::size_t>(n)), peer, reactor::Ecn::NOT_ECT, 0);
}

void QuicEndpoint::send_stateless_close(const ngtcp2_pkt_hd& hd, const reactor::SocketAddress& peer, uint64_t code)
{
    uint8_t buf[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
    ngtcp2_ssize n;
    {
        SslCall call(nullptr);
        n = ngtcp2_crypto_write_connection_close(buf, sizeof(buf), hd.version, &hd.scid, &hd.dcid, code, nullptr, 0);
    }
    if (n <= 0) {
        return;
    }
    (void)send(std::span<const uint8_t>(buf, static_cast<std::size_t>(n)), peer, reactor::Ecn::NOT_ECT, 0);
}

void QuicEndpoint::send_stateless_reset(std::size_t size, const uint8_t* dcid, std::size_t dcid_size,
                                        const reactor::SocketAddress& peer)
{
    if (!resets_.take()) {
        stats_.dropped++;
        return;
    }
    ngtcp2_cid cid;
    ngtcp2_cid_init(&cid, dcid, dcid_size);
    uint8_t token[NGTCP2_STATELESS_RESET_TOKENLEN];
    {
        SslCall call(nullptr);
        if (!reset_token(cid, token)) {
            return;
        }
    }
    // Smaller than the packet that made it (RFC 9000, 10.3.3), so two
    // endpoints that both lost the connection don't answer each other
    // forever, and at most 43 bytes.
    constexpr std::size_t MAX_RANDOM = 43 - 1 - NGTCP2_STATELESS_RESET_TOKENLEN;
    std::size_t random_size = std::min(MAX_RANDOM, size - 2 - NGTCP2_STATELESS_RESET_TOKENLEN);
    uint8_t random[MAX_RANDOM];
    quic_random(random, random_size);
    uint8_t buf[64];
    ngtcp2_ssize n = ngtcp2_pkt_write_stateless_reset(buf, sizeof(buf), token, random, random_size);
    if (n <= 0) {
        return;
    }
    stats_.stateless_resets++;
    (void)send(std::span<const uint8_t>(buf, static_cast<std::size_t>(n)), peer, reactor::Ecn::NOT_ECT, 0);
}


// ---------------------------------------------------------------- QuicServerConnection

QuicServerConnection::QuicServerConnection(QuicEndpoint& endpoint, const reactor::SocketAddress& peer):
    QuicConnection(endpoint.config().protocol, "quic " + peer.to_string(), &endpoint.registry().first()->info),
    ep_(endpoint),
    config_(endpoint.config()),
    peer_(peer),
    resets_(endpoint.config().reset_burst, endpoint.config().reset_rate),
    pings_(endpoint.config().ping_burst, endpoint.config().ping_rate)
{
    selector_.select = select_alpn;
    selector_.arg = this;
}

QuicServerConnection::~QuicServerConnection() noexcept
{
    // The application's library first: it may point into ngtcp2's streams.
    app_ = nullptr;
    owned_app_.reset();
    for (auto& cid: cids_) {
        ep_.remove_cid(cid);
    }
    if (ssl_) {
        set_alpn_selector(ssl_, nullptr);
        set_ticket_secret(ssl_, nullptr);
    }
}

Expected<void> QuicServerConnection::init(const ngtcp2_pkt_hd& hd, const ngtcp2_cid* odcid, ngtcp2_token_type token_type)
{
    ngtcp2_cid scid;
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    if (!ep_.new_cid(scid, params.stateless_reset_token)) {
        return make_error(ErrorCode::INTERNAL, "{} with {}: no connection ID", protocol_, peer_text_);
    }

    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = quic_now();
    if (quic_log_enabled()) {
        settings.log_printf = quic_log_printf;
    }
    settings.token = hd.token;
    settings.tokenlen = hd.tokenlen;
    settings.token_type = token_type;
    // The windows stay as configured: the application's pace opens them, and
    // their size bounds what a connection holds.
    settings.max_window = config_.max_connection_window;
    settings.max_stream_window = config_.max_stream_window;
    if (config_.handshake_timeout.count() > 0) {
        settings.handshake_timeout = to_quic_duration(config_.handshake_timeout);
    }
    settings.glitch_ratelim_burst = config_.glitch_burst;
    settings.glitch_ratelim_rate = config_.glitch_rate;
    {
        uint32_t pkn;
        quic_random(reinterpret_cast<uint8_t*>(&pkn), sizeof(pkn));
        settings.initial_pkt_num = pkn & 0x7FFFFFFF;
    }

    // The default application's until the ALPN chooses (select_alpn()).
    info_->params.apply(params);
    params.max_idle_timeout = config_.idle_timeout.count() > 0 && to_quic_duration(config_.idle_timeout) != UINT64_MAX
                              ? to_quic_duration(config_.idle_timeout) : 0;
    // The most ngtcp2 keeps.
    params.active_connection_id_limit = 8;
    params.stateless_reset_token_present = 1;
    params.grease_quic_bit = 1;
    if (odcid) {
        params.original_dcid = *odcid;
        params.retry_scid = hd.dcid;
        params.retry_scid_present = 1;
    }
    else {
        params.original_dcid = hd.dcid;
    }
    params.original_dcid_present = 1;

    ngtcp2_path path = path_of(ep_.local(), peer_);
    int rv;
    {
        SslCall call(&tls_stats_);
        rv = ngtcp2_conn_server_new(&conn_, &hd.scid, &scid, &path, hd.version, &callbacks(), &settings,
                                    &params, &memory_.ngtcp2, static_cast<QuicConnection*>(this));
    }
    if (rv != 0) {
        conn_ = nullptr;
        return quic_failure(rv, "conn_server_new", protocol_, peer_text_);
    }
    LOGOS_TRY_VOID(init_ssl(*config_.tls));
    set_alpn_selector(ssl_, &selector_);
    // Session tickets keyed from the port's secret: any CPU of the port, and
    // any process with the same secret, takes them.
    set_ticket_secret(ssl_, &ep_.router().ticket_secret());
    ngtcp2_conn_set_tls_native_handle(conn_, ossl_);

    cids_.emplace_back(scid);
    ep_.add_cid(cids_.back(), this);
    // The client sends to the ID it chose (or the Retry's) until our
    // Initial reaches it.
    cids_.emplace_back(hd.dcid);
    ep_.add_cid(cids_.back(), this);
    return {};
}

bool QuicServerConnection::select_alpn(void* arg, std::string_view protocol) noexcept
{
    auto& c = *static_cast<QuicServerConnection*>(arg);
    if (c.entry_) {
        // A second ClientHello (after a HelloRetryRequest) offers the same.
        return c.entry_->info.alpn == protocol;
    }
    const QuicApplicationEntry* e = c.ep_.registry().find(protocol);
    if (!e) {
        return false;
    }
    if (e != c.ep_.registry().first())
    {
        // Its stream limits and windows, before the handshake keys: ngtcp2
        // encodes the server's transport parameters for TLS when it installs
        // the handshake send key.
        ngtcp2_transport_params params = *ngtcp2_conn_get_local_transport_params(c.conn_);
        e->info.params.apply(params);
        if (ngtcp2_conn_set_local_transport_params(c.conn_, &params) != 0) {
            return false;
        }
    }
    std::unique_ptr<QuicApplication> app = e->make(c);
    if (!app) {
        return false;
    }
    c.entry_ = e;
    c.info_ = &e->info;
    c.alpn_ = e->info.alpn;
    c.owned_app_ = std::move(app);
    c.app_ = c.owned_app_.get();
    return true;
}

void QuicServerConnection::close(uint64_t code, std::string_view reason) noexcept
{
    set_app_error(code, reason);
    start_closing();
}

void QuicServerConnection::start_closing() noexcept
{
    if (state_ != State::OPEN) {
        return;
    }
    if (ngtcp2_conn_in_draining_period(conn_)) {
        start_draining();
        return;
    }
    if (!error_set_) {
        set_app_error(info_->no_error_code);
    }
    if (!closes_without_error()) {
        ep_.mutable_stats().error_closes++;
    }
    cancel_all(fmt::format("the connection closed: {}", describe(last_error_)));

    close_packet_.resize(NGTCP2_MAX_UDP_PAYLOAD_SIZE);
    ngtcp2_path_storage ps;
    ngtcp2_path_storage_zero(&ps);
    ngtcp2_pkt_info pi{};
    ngtcp2_ssize n;
    {
        SslCall call(&tls_stats_);
        n = ngtcp2_conn_write_connection_close(conn_, &ps.path, &pi, close_packet_.data(), close_packet_.size(),
                                               &last_error_, quic_now());
    }
    close_packet_.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
    close_to_send_ = !close_packet_.empty();
    state_ = State::CLOSING;
    // Three PTOs (RFC 9000, 10.2).
    close_deadline_ = Clock::now() + std::chrono::nanoseconds(3 * ngtcp2_conn_get_pto(conn_));
    kick();
}

void QuicServerConnection::start_draining() noexcept
{
    if (state_ != State::OPEN) {
        return;
    }
    cancel_all(fmt::format("the client closed the connection: {}", describe(*ngtcp2_conn_get_ccerr(conn_))));
    state_ = State::DRAINING;
    close_deadline_ = Clock::now() + std::chrono::nanoseconds(3 * ngtcp2_conn_get_pto(conn_));
    kick();
}

Expected<void> QuicServerConnection::send_close_packet()
{
    const ngtcp2_path* path = ngtcp2_conn_get_path(conn_);
    LOGOS_TRY(reactor::SocketAddress to, reactor::SocketAddress::of(path->remote.addr, path->remote.addrlen));
    return ep_.send(close_packet_, to, reactor::Ecn::NOT_ECT, 0);
}

void QuicServerConnection::cancel_all(std::string_view reason) noexcept
{
    if (app_) {
        app_->cancel_all(reason);
    }
}

void QuicServerConnection::on_packet(std::span<const uint8_t> data, const reactor::SocketAddress& from, reactor::Ecn ecn) noexcept
{
    switch (state_)
    {
        case State::CLOSING:
            // Answer with the CONNECTION_CLOSE, ever less often.
            if (++close_received_ >= close_next_ && !close_packet_.empty()) {
                close_next_ *= 2;
                close_to_send_ = true;
                kick();
            }
            return;
        case State::DRAINING:
        case State::ENDED:
            return;
        case State::OPEN:
            break;
    }
    if (aborted_) {
        return;
    }

    ngtcp2_path path = path_of(ep_.local(), from);
    ngtcp2_pkt_info pi{};
    pi.ecn = static_cast<uint8_t>(ecn);
    int rv;
    std::string tls_errors;
    {
        SslCall call(&tls_stats_);
        rv = ngtcp2_conn_read_pkt(conn_, &path, &pi, data.data(), data.size(), quic_now());
        if (rv != 0) {
            tls_errors = call.errors();
        }
    }
    switch (rv)
    {
        case 0:
            after_read();
            kick();
            return;
        case NGTCP2_ERR_DRAINING:
            start_draining();
            return;
        case NGTCP2_ERR_RETRY:
            wants_retry_ = true;
            state_ = State::ENDED;
            kick();
            return;
        case NGTCP2_ERR_DROP_CONN:
            state_ = State::ENDED;
            kick();
            return;
        case NGTCP2_ERR_CRYPTO:
            if (!error_set_) {
                error_set_ = true;
                ngtcp2_ccerr_set_tls_alert(&last_error_, ngtcp2_conn_get_tls_alert(conn_), nullptr, 0);
            }
            if (ngtcp2_conn_get_tls_alert(conn_) == NO_APPLICATION_PROTOCOL) {
                ep_.mutable_stats().unknown_alpn++;
            }
            ep_.mutable_stats().tls_failures++;
            ep_.host().report(quic_failure(rv, "read_pkt", protocol_, peer_text_, tls_errors).error());
            break;
        case NGTCP2_ERR_CALLBACK_FAILURE:
            if (!error_set_) {
                // Not one of ours: something failed inside.
                ep_.mutable_stats().io_errors++;
                ep_.host().report(quic_failure(rv, "read_pkt", protocol_, peer_text_, tls_errors).error());
                set_liberr(rv);
            }
            break;
        default:
            // The client broke the protocol; ngtcp2 says how.
            set_liberr(rv);
            break;
    }
    start_closing();
}

void QuicServerConnection::after_read() noexcept
{
    ngtcp2_conn_info info;
    ngtcp2_conn_get_conn_info(conn_, &info);
    uint64_t pings = info.ping_recv - pings_seen_;
    pings_seen_ = info.ping_recv;
    // A client that is busy PINGs as part of its traffic: ngtcp2 makes some
    // ACK-only packets ack-eliciting with one (RFC 9000, 13.2.4), about one
    // in a few, so a request rate is a PING rate. Only the PINGs of an idle
    // connection count (no stream, nothing of ours unacknowledged); there
    // they keep the connection alive and nothing else, and a few per second
    // do that. A flood during traffic costs what any packet costs.
    bool idle = (!app_ || app_->idle()) && info.bytes_in_flight == 0;
    note_memory();
    for (uint64_t i = 0; idle && i < pings; i++) {
        if (!pings_.take()) {
            close(info_->excessive_load_code, "too many PING frames");
            return;
        }
    }

    const ngtcp2_path* path = ngtcp2_conn_get_path(conn_);
    if (path->remote.addrlen != peer_.length() ||
        std::memcmp(path->remote.addr, peer_.sockaddr_ptr(), peer_.length()) != 0)
    {
        // ngtcp2 validated the client's new address (RFC 9000, 9).
        if (auto to = reactor::SocketAddress::of(path->remote.addr, path->remote.addrlen)) {
            peer_ = *to;
            peer_text_ = "quic " + peer_.to_string();
            ep_.mutable_stats().migrations++;
        }
    }
}

void QuicServerConnection::send_new_token() noexcept
{
    // With HANDSHAKE_DONE, in the 1-RTT space (RFC 9000, 19.7): the client
    // keeps it for its next connection to this server.
    if (config_.new_token_lifetime.count() <= 0 || config_.retry == QuicConfig::Retry::NEVER) {
        return;
    }
    const QuicRouter& router = ep_.router();
    uint8_t token[NGTCP2_CRYPTO_MAX_REGULAR_TOKENLEN];
    ngtcp2_ssize n;
    {
        SslCall call(nullptr);
        n = ngtcp2_crypto_generate_regular_token(token, router.new_token_secret().data(), router.new_token_secret().size(),
                                                 peer_.sockaddr_ptr(), peer_.length(), quic_system_now());
    }
    if (n <= 0 || ngtcp2_conn_submit_new_token(conn_, token, static_cast<std::size_t>(n)) != 0) {
        return;
    }
    ep_.mutable_stats().new_tokens_sent++;
}

void QuicServerConnection::note_memory() noexcept
{
    QuicStats& stats = ep_.mutable_stats();
    stats.max_session_bytes = std::max(stats.max_session_bytes, memory_.peak_bytes);
}

bool QuicServerConnection::take_reset() noexcept
{
    // Rapid reset (CVE-2023-44487) in QUIC: streams opened and abandoned.
    ep_.mutable_stats().resets_received++;
    return resets_.take();
}

Expected<void> QuicServerConnection::write_all()
{
    ngtcp2_tstamp ts = quic_now();
    while (state_ == State::OPEN && !aborted_)
    {
        ngtcp2_path_storage ps;
        ngtcp2_path_storage_zero(&ps);
        ngtcp2_pkt_info pi{};
        std::size_t gso_size = 0;
        ngtcp2_ssize n;
        {
            SslCall call(&tls_stats_);
            n = ngtcp2_conn_write_aggregate_pkt(conn_, &ps.path, &pi, tx_.data(), tx_.size(), &gso_size, write_pkt, ts);
        }
        if (n < 0) {
            set_liberr(static_cast<int>(n));
            start_closing();
            return {};
        }
        if (n == 0) {
            return {};
        }
        LOGOS_TRY(reactor::SocketAddress to, reactor::SocketAddress::of(ps.path.remote.addr, ps.path.remote.addrlen));
        std::size_t size = static_cast<std::size_t>(n);
        LOGOS_TRY_VOID(ep_.send(std::span<const uint8_t>(tx_.data(), size), to, static_cast<reactor::Ecn>(pi.ecn & 0x3), gso_size));
        account(size, config_.yield_after_bytes, &ep_.mutable_stats().budget_yields);
        ts = quic_now();
    }
    return {};
}

void QuicServerConnection::run()
{
    while (true)
    {
        if (aborted_)
        {
            if (state_ == State::CLOSING && close_to_send_) {
                close_to_send_ = false;
                (void)send_close_packet();
            }
            break;
        }
        if (state_ == State::OPEN)
        {
            auto written = write_all();
            if (!written)
            {
                if (!is_peer_gone(written.error()) && !ep_.socket().is_closed()) {
                    ep_.mutable_stats().io_errors++;
                    ep_.host().report(written.error());
                }
                state_ = State::ENDED;
            }
            if (draining_ && state_ == State::OPEN && app_started_ && app_->drained()) {
                close(info_->no_error_code, "");
            }
        }
        if (state_ == State::CLOSING && close_to_send_) {
            close_to_send_ = false;
            (void)send_close_packet();
        }
        if (state_ == State::ENDED) {
            break;
        }
        if (state_ != State::OPEN && Clock::now() >= close_deadline_) {
            break;
        }

        Clock::time_point deadline;
        if (state_ == State::OPEN) {
            deadline = quic_time(ngtcp2_conn_get_expiry(conn_));
            if (app_) {
                deadline = std::min(deadline, app_->deadline());
            }
        }
        else {
            deadline = close_deadline_;
        }
        bool woke;
        {
            std::unique_lock<fibers::mutex> lock(mutex_);
            woke = cv_.wait_until(lock, wait_limit(deadline), [this] { return kick_ || aborted_; });
            kick_ = false;
        }
        if (woke && state_ == State::OPEN && !aborted_) {
            settle_before_write();
        }
        if (woke || state_ != State::OPEN) {
            continue;
        }
        auto now = Clock::now();
        if (app_ && app_->deadline() <= now) {
            app_->on_deadline(now);
        }
        if (quic_time(ngtcp2_conn_get_expiry(conn_)) <= now)
        {
            int rv;
            {
                SslCall call(&tls_stats_);
                rv = ngtcp2_conn_handle_expiry(conn_, quic_now());
            }
            if (rv == NGTCP2_ERR_IDLE_CLOSE) {
                // Silently, as QUIC's idle timeout is (RFC 9000, 10.1).
                ep_.mutable_stats().idle_closes++;
                cancel_all("the connection was idle too long");
                state_ = State::ENDED;
            }
            else if (rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT) {
                ep_.mutable_stats().timeouts++;
                cancel_all("the handshake took too long");
                state_ = State::ENDED;
            }
            else if (rv != 0) {
                set_liberr(rv);
                start_closing();
            }
        }
    }

    state_ = State::ENDED;
    cancel_all("the connection closed");
    if (app_) {
        app_->wait_handlers();
    }
    for (auto& cid: cids_) {
        ep_.remove_cid(cid);
    }
    cids_.clear();
    note_memory();
    ep_.connection_ended(this, !handshake_done_);
    handshake_done_ = true;
}

void QuicServerConnection::check_deadlines(Clock::time_point now) noexcept
{
    if (state_ != State::OPEN || aborted_ || !app_) {
        return;
    }
    app_->check_deadlines(now);
}

void QuicServerConnection::drain() noexcept
{
    if (aborted_ || draining_ || state_ != State::OPEN) {
        return;
    }
    draining_ = true;
    if (!app_started_ || !handshake_done_) {
        // Nothing was asked yet: nothing to finish.
        close(info_->no_error_code, "");
        return;
    }
    app_->drain();
}

void QuicServerConnection::abort() noexcept
{
    if (aborted_) {
        return;
    }
    if (state_ == State::OPEN) {
        close(info_->no_error_code, "");
    }
    aborted_ = true;
    cancel_all("the connection closed");
    cv_.notify_one();
}

const ngtcp2_callbacks& QuicServerConnection::callbacks() noexcept
{
    static const ngtcp2_callbacks callbacks = [] {
        ngtcp2_callbacks cb{};
        cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
        cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        cb.encrypt = ngtcp2_crypto_encrypt_cb;
        cb.decrypt = ngtcp2_crypto_decrypt_cb;
        cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
        cb.update_key = ngtcp2_crypto_update_key_cb;
        cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
        cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        cb.rand = [](uint8_t* dest, std::size_t len, const ngtcp2_rand_ctx*) { quic_random(dest, len); };

        cb.handshake_completed = [](ngtcp2_conn*, void* ud) -> int {
            QuicServerConnection& c = server(ud);
            if (!c.app_) {
                // No ALPN of ours was offered (a client that offers none at
                // all gets here): RFC 9001, 8.1, no_application_protocol.
                c.error_set_ = true;
                ngtcp2_ccerr_set_tls_alert(&c.last_error_, NO_APPLICATION_PROTOCOL, nullptr, 0);
                c.ep_.mutable_stats().unknown_alpn++;
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            c.handshake_done_ = true;
            c.ep_.handshake_done();
            if (SSL_session_reused(c.ssl_) == 1) {
                c.ep_.mutable_stats().resumed_handshakes++;
            }
            c.send_new_token();
            c.app_->handshake_completed();
            return 0;
        };
        cb.recv_tx_key = [](ngtcp2_conn*, ngtcp2_encryption_level level, void* ud) -> int {
            QuicServerConnection& c = server(ud);
            if (level != NGTCP2_ENCRYPTION_LEVEL_1RTT || !c.app_ || c.app_started_) {
                return 0;
            }
            if (c.app_->start() != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            c.app_started_ = true;
            return 0;
        };
        cb.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, std::size_t, void* ud) -> int {
            QuicServerConnection& c = server(ud);
            if (!c.ep_.new_cid(*cid, token)) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            c.cids_.emplace_back(*cid);
            c.ep_.add_cid(c.cids_.back(), &c);
            return 0;
        };
        cb.remove_connection_id = [](ngtcp2_conn*, const ngtcp2_cid* cid, void* ud) -> int {
            QuicServerConnection& c = server(ud);
            CidKey key(*cid);
            auto it = std::find(c.cids_.begin(), c.cids_.end(), key);
            if (it != c.cids_.end()) {
                c.ep_.remove_cid(key);
                c.cids_.erase(it);
            }
            return 0;
        };
        stream_callbacks(cb);
        return cb;
    }();
    return callbacks;
}

}
