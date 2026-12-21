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

// The client side of QUIC on ngtcp2 (docs/hrpc-quic.md, "Refactor"). A reader
// fiber per socket feeds what it receives to ngtcp2; a writer fiber sends
// what ngtcp2 and the application have and runs ngtcp2's timers. As on the
// server, no library call switches fibers: every ngtcp2 call runs under
// SslCall and the callbacks only record and notify.

#include <memoria/fibers/scheduler.hpp>
#include <memoria/quic/client.hpp>

#include <memoria/fibers/fiber.hpp>

#include <openssl/err.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>

#include <cstring>

namespace memoria::quic {

namespace {

using namespace std::chrono_literals;

constexpr std::size_t RECEIVE_BATCH = 16;
// RFC 9001, 8.1.
constexpr uint8_t NO_APPLICATION_PROTOCOL = 120;

bool is_ip_address(const std::string& text)
{
    in6_addr a6{};
    in_addr a4{};
    return inet_pton(AF_INET, text.c_str(), &a4) == 1 || inet_pton(AF_INET6, text.c_str(), &a6) == 1;
}

}

QuicClientConnection::QuicClientConnection(QuicClientConfig config, QuicApplicationInfo info, QuicApplication& app):
    QuicConnection(config.protocol, std::string{}, nullptr),
    config_(std::move(config)),
    own_info_(std::move(info))
{
    info_ = &own_info_;
    app_ = &app;
}

QuicClientConnection::~QuicClientConnection() noexcept
{
    shutdown();
    app_ = nullptr;
    if (ssl_) {
        set_session_hook(ssl_, nullptr);
    }
}

Expected<std::unique_ptr<QuicClientConnection>> QuicClientConnection::start(
    const reactor::IPAddress& address, uint16_t port, QuicClientConfig config, QuicApplicationInfo info,
    QuicApplication& app)
{
    std::unique_ptr<QuicClientConnection> c(new QuicClientConnection(std::move(config), std::move(info), app));
    LOGOS_TRY_VOID(c->init(address, port));
    c->budget_switches_ = switch_count();
    if (c->config_.faults) {
        QuicClientConnection* self = c.get();
        c->faults_ = std::make_unique<FaultLine>(c->config_.faults,
            [self](FaultDirection d, std::span<const uint8_t> data, const reactor::SocketAddress& local,
                   const reactor::SocketAddress& peer, reactor::Ecn ecn) {
                self->deliver_fault(d, data, local, peer, ecn);
            });
    }

    QuicClientConnection* p = c.get();
    p->writer_ = fibers::fiber(fibers::attributes{"quic client writer"}, [p] { p->writer_loop(); });
    p->start_reader(p->current());
    return c;
}

Expected<void> QuicClientConnection::wait_connected()
{
    {
        std::unique_lock<fibers::mutex> lock(mutex_);
        state_cv_.wait(lock, [this] {
            return (handshake_done_ && app_started_ && (confirmed_ || !config_.wait_confirmed)) || ended_;
        });
    }
    if (!handshake_done_ || ended_)
    {
        if (failure_) {
            return std::unexpected(std::move(*failure_));
        }
        return make_error(ErrorCode::CLOSED, "{} to {}: {}", protocol_, peer_text_, close_reason_);
    }
    return {};
}

reactor::UdpSocketOptions QuicClientConnection::socket_options() const
{
    reactor::UdpSocketOptions o;
    o.gro = config_.gro;
    o.gso = config_.gso;
    o.ecn = true;
    o.receive_buffer = 4 << 20;
    o.send_buffer = 4 << 20;
    return o;
}

Expected<void> QuicClientConnection::add_endpoint()
{
    LOGOS_TRY(auto s, reactor::UdpSocket::create(bind_address_, 0, socket_options()));
    auto ep = std::make_unique<Endpoint>();
    ep->socket = std::make_unique<reactor::UdpSocket>(std::move(s));
    ep->local = ep->socket->local_address();
    endpoints_.push_back(std::move(ep));
    return {};
}

QuicClientConnection::Endpoint& QuicClientConnection::endpoint_of(const ngtcp2_addr& addr) noexcept
{
    for (auto& ep: endpoints_) {
        if (ep->local.length() == addr.addrlen && std::memcmp(ep->local.sockaddr_ptr(), addr.addr, addr.addrlen) == 0) {
            return *ep;
        }
    }
    return current();
}

void QuicClientConnection::start_reader(Endpoint& ep)
{
    ep.reader = fibers::fiber(fibers::attributes{"quic client reader"}, [this, e = &ep] { reader_loop(*e); });
}

void QuicClientConnection::join() noexcept
{
    if (path_fiber_.joinable()) {
        (void)path_fiber_.join();
    }
    if (faults_) {
        faults_->stop();
    }
    if (writer_.joinable()) {
        (void)writer_.join();
    }
    for (auto& ep: endpoints_) {
        if (ep->reader.joinable()) {
            (void)ep->reader.join();
        }
    }
}

Expected<void> QuicClientConnection::init(const reactor::IPAddress& address, uint16_t port)
{
    remote_ = reactor::SocketAddress(address, port);
    if (config_.bind_address) {
        bind_address_ = *config_.bind_address;
    }
    else {
        bind_address_ = address.is_v4() ? reactor::IPAddress(0, 0, 0, 0) : reactor::IPAddress("::", false);
    }
    LOGOS_TRY_VOID(add_endpoint());
    const reactor::SocketAddress& local = current().local;
    peer_text_ = "quic " + remote_.to_string();

    ngtcp2_cid dcid, scid;
    dcid.datalen = 16;
    quic_random(dcid.data, dcid.datalen);
    scid.datalen = 8;
    quic_random(scid.data, scid.datalen);

    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = quic_now();
    if (quic_log_enabled()) {
        settings.log_printf = quic_log_printf;
    }
    settings.max_window = window_ceiling(config_.max_connection_window, own_info_.max_connection_window);
    settings.max_stream_window = window_ceiling(config_.max_stream_window, own_info_.max_stream_window);
    if (config_.handshake_timeout.count() > 0) {
        settings.handshake_timeout = to_quic_duration(config_.handshake_timeout);
    }
    std::string name = config_.server_name.empty() ? address.to_string() : config_.server_name;
    std::optional<std::vector<uint8_t>> token;
    if (config_.resumption)
    {
        resumption_key_ = QuicResumptionStore::key(name, port, config_.tls ? config_.tls->certificate_id() : "");
        // The server's NEW_TOKEN token from the last connection: a server
        // under load takes it as the address's validation and sends no
        // Retry (RFC 9000, 8.1.3). ngtcp2 copies it.
        token = config_.resumption->take_token(resumption_key_);
        if (token && !token->empty()) {
            settings.token = token->data();
            settings.tokenlen = token->size();
            stats_.token_sent = true;
        }
    }

    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    own_info_.params.apply(params);
    // 0: none, as the server's (M-R7: a negative one wrapped to a huge
    // value; an unbounded one is none too).
    {
        const ngtcp2_duration idle = to_quic_duration(config_.idle_timeout);
        params.max_idle_timeout = idle == UINT64_MAX ? 0 : idle;
    }
    params.active_connection_id_limit = 8;

    ngtcp2_path path{};
    path.local.addr = const_cast<sockaddr*>(local.sockaddr_ptr());
    path.local.addrlen = local.length();
    path.remote.addr = const_cast<sockaddr*>(remote_.sockaddr_ptr());
    path.remote.addrlen = remote_.length();
    int rv;
    {
        SslCall call(&tls_stats_);
        rv = ngtcp2_conn_client_new(&conn_, &dcid, &scid, &path, config_.version, &callbacks(), &settings, &params,
                                    &memory_.ngtcp2, static_cast<QuicConnection*>(this));
    }
    if (rv != 0) {
        conn_ = nullptr;
        return quic_failure(rv, "conn_client_new", protocol_, peer_text_);
    }
    return init_tls(name);
}

void QuicClientConnection::on_session(void* arg, SSL_SESSION* session) noexcept
{
    // Inside the SSL call that reads the server's NewSessionTicket (ngtcp2's
    // read of a packet): no switch.
    auto& c = *static_cast<QuicClientConnection*>(arg);
    if (!c.config_.resumption) {
        return;
    }
    QuicResumptionStore::Ticket ticket;
    int size = i2d_SSL_SESSION(session, nullptr);
    if (size <= 0) {
        return;
    }
    ticket.session.resize(static_cast<std::size_t>(size));
    unsigned char* out = ticket.session.data();
    if (i2d_SSL_SESSION(session, &out) != size) {
        return;
    }
    // The server's transport parameters, which 0-RTT would set before the
    // handshake (ngtcp2_conn_decode_and_set_0rtt_transport_params());
    // resumption alone does not need them.
    uint8_t params[256];
    ngtcp2_ssize n = c.conn_ ? ngtcp2_conn_encode_0rtt_transport_params(c.conn_, params, sizeof(params)) : -1;
    if (n > 0) {
        ticket.transport_params.assign(params, params + n);
    }
    // The session's time is in whole seconds; it was set as the ticket came.
    ticket.expires = std::chrono::system_clock::now() + std::chrono::seconds(SSL_SESSION_get_timeout(session));
    c.config_.resumption->add_ticket(c.resumption_key_, std::move(ticket));
    c.stats_.tickets_received++;
}

Expected<void> QuicClientConnection::init_tls(const std::string& name)
{
    if (!config_.tls || config_.tls->is_server()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} client: the TLS context must be a client context (ALPN \"{}\")",
                          protocol_, own_info_.alpn);
    }
    LOGOS_TRY_VOID(init_ssl(*config_.tls));
    SslCall call(&tls_stats_);
    if (config_.resumption)
    {
        session_hook_.on_session = on_session;
        session_hook_.arg = this;
        set_session_hook(ssl_, &session_hook_);
        // A ticket of this server: the handshake resumes its session (a PSK
        // handshake: no certificate sent, signed or verified). One the server
        // no longer takes (its key rotated out) costs nothing but the full
        // handshake it falls back to.
        if (auto ticket = config_.resumption->take_ticket(resumption_key_))
        {
            const unsigned char* in = ticket->session.data();
            SSL_SESSION* session = d2i_SSL_SESSION(nullptr, &in, static_cast<long>(ticket->session.size()));
            if (session) {
                if (SSL_set_session(ssl_, session) == 1) {
                    stats_.ticket_offered = true;
                }
                SSL_SESSION_free(session);
            }
            ERR_clear_error();
        }
    }
    if (is_ip_address(name)) {
        if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_), name.c_str()) != 1) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} client: can't verify against the address {}: {}",
                              protocol_, name, call.errors());
        }
    }
    else if (SSL_set_tlsext_host_name(ssl_, name.c_str()) != 1 || SSL_set1_host(ssl_, name.c_str()) != 1) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} client: bad server name '{}': {}", protocol_, name, call.errors());
    }
    ngtcp2_conn_set_tls_native_handle(conn_, ossl_);
    return {};
}

void QuicClientConnection::end(std::string reason) noexcept
{
    if (ended_) {
        return;
    }
    ended_ = true;
    close_reason_ = std::move(reason);
    if (app_) {
        app_->cancel_all(close_reason_);
    }
    state_cv_.notify_all();
    cv_.notify_one();
    for (auto& ep: endpoints_) {
        (void)ep->socket->close();      // wakes the readers
    }
}

void QuicClientConnection::send_close() noexcept
{
    if (!conn_ || ended_ || ngtcp2_conn_in_closing_period(conn_) || ngtcp2_conn_in_draining_period(conn_)) {
        return;
    }
    if (!error_set_) {
        set_app_error(own_info_.no_error_code);
    }
    std::vector<uint8_t> buf(NGTCP2_MAX_UDP_PAYLOAD_SIZE);
    ngtcp2_path_storage ps;
    ngtcp2_path_storage_zero(&ps);
    ngtcp2_pkt_info pi{};
    ngtcp2_ssize n;
    {
        SslCall call(&tls_stats_);
        n = ngtcp2_conn_write_connection_close(conn_, &ps.path, &pi, buf.data(), buf.size(), &last_error_, quic_now());
    }
    if (n > 0) {
        reactor::SendDatagram dg{.data = std::span<const uint8_t>(buf.data(), static_cast<std::size_t>(n)), .peer = &remote_};
        // The socket's buffer has room for one datagram nearly always;
        // a close that blocks would hold the caller, so it is tried once.
        if (faults_) {
            (void)faults_->pass(FaultDirection::SEND, dg.data, current().local, remote_, reactor::Ecn::NOT_ECT);
        }
        else {
            (void)current().socket->send(std::span(&dg, 1));
        }
        stats_.packets_sent++;
        stats_.bytes_sent += static_cast<std::size_t>(n);
    }
}

void QuicClientConnection::close(uint64_t code, std::string_view reason) noexcept
{
    set_app_error(code, reason);
    if (!ended_) {
        send_close();
        end("the client closed the connection");
    }
}

void QuicClientConnection::shutdown() noexcept
{
    if (!ended_) {
        send_close();
        end("the client closed the connection");
    }
    join();
}

bool QuicClientConnection::wait_ended(std::chrono::milliseconds timeout)
{
    auto until = fibers::detail::deadline_after(timeout);
    std::unique_lock<fibers::mutex> lock(mutex_);
    while (!ended_ && std::chrono::steady_clock::now() < until) {
        state_cv_.wait_until(lock, until);
    }
    return ended_;
}

void QuicClientConnection::read_packet(std::span<const uint8_t> data, const reactor::SocketAddress& local,
                                       const reactor::SocketAddress& from, reactor::Ecn ecn) noexcept
{
    if (ended_) {
        return;
    }
    stats_.packets_received++;
    ngtcp2_path path{};
    path.local.addr = const_cast<sockaddr*>(local.sockaddr_ptr());
    path.local.addrlen = local.length();
    path.remote.addr = const_cast<sockaddr*>(from.sockaddr_ptr());
    path.remote.addrlen = from.length();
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
    if (rv == 0) {
        return;
    }
    if (rv == NGTCP2_ERR_DRAINING)
    {
        const ngtcp2_ccerr* ccerr = ngtcp2_conn_get_ccerr(conn_);
        if (reset_received_) {
            end("a stateless reset from the server");
        }
        else {
            close_code_ = ccerr->error_code;
            close_app_ = ccerr->type == NGTCP2_CCERR_TYPE_APPLICATION;
            if (!close_app_ && close_code_ >= NGTCP2_CRYPTO_ERROR && close_code_ <= NGTCP2_CRYPTO_ERROR + 0xff && !failure_)
            {
                // The server's TLS refused the handshake, also after this
                // side's had completed (a client certificate it did not take).
                tls_alert_ = static_cast<uint8_t>(close_code_ - NGTCP2_CRYPTO_ERROR);
                failure_ = make_error(ErrorCode::TLS, "{} to {}: the server refused the TLS handshake: alert {} ({})",
                                      protocol_, peer_text_, tls_alert_, SSL_alert_desc_string_long(tls_alert_)).error();
            }
            end(fmt::format("the server closed the connection: {}", describe(*ccerr)));
        }
        return;
    }
    if (rv == NGTCP2_ERR_RECV_VERSION_NEGOTIATION) {
        failure_ = make_error(ErrorCode::IO, "{} to {}: the server does not speak QUIC version 0x{:x}",
                              protocol_, peer_text_, config_.version).error();
        end("version negotiation");
        return;
    }
    if (rv == NGTCP2_ERR_CRYPTO) {
        if (!error_set_) {
            error_set_ = true;
            ngtcp2_ccerr_set_tls_alert(&last_error_, ngtcp2_conn_get_tls_alert(conn_), nullptr, 0);
        }
        failure_ = make_error(ErrorCode::TLS, "{} to {}: TLS failed: {}", protocol_, peer_text_,
                              tls_errors.empty() ? std::string(ngtcp2_strerror(rv)) : tls_errors).error();
    }
    else if (!failure_) {
        set_liberr(rv);
        failure_ = quic_failure(rv, "read_pkt", protocol_, peer_text_, tls_errors).error();
    }
    send_close();
    end(fmt::format("the connection failed: {}", memoria::to_string(*failure_)));
}

Expected<void> QuicClientConnection::write_all()
{
    ngtcp2_tstamp ts = quic_now();
    while (!ended_)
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
            failure_ = quic_failure(static_cast<int>(n), "write_aggregate_pkt", protocol_, peer_text_).error();
            send_close();
            end(fmt::format("the connection failed: {}", memoria::to_string(*failure_)));
            return {};
        }
        if (n == 0) {
            return {};
        }
        LOGOS_TRY(reactor::SocketAddress to, reactor::SocketAddress::of(ps.path.remote.addr, ps.path.remote.addrlen));
        std::size_t size = static_cast<std::size_t>(n);
        reactor::SendDatagram dg{
            .data = std::span<const uint8_t>(tx_.data(), size),
            .peer = &to,
            .ecn = static_cast<reactor::Ecn>(pi.ecn & 0x3),
            .segment_size = static_cast<uint16_t>(gso_size < size ? gso_size : 0),
        };
        LOGOS_TRY_VOID(send_datagrams(endpoint_of(ps.path.local), dg));
        stats_.bytes_sent += size;
        stats_.packets_sent += dg.segment_size ? (size + dg.segment_size - 1) / dg.segment_size : 1;
        account(size, config_.yield_after_bytes, nullptr);
        ts = quic_now();
    }
    return {};
}

Expected<void> QuicClientConnection::send_datagrams(Endpoint& ep, const reactor::SendDatagram& dg)
{
    if (!faults_) [[likely]] {
        return ep.socket->send_all(std::span(&dg, 1));
    }
    // One datagram at a time through the injector.
    std::size_t segment = dg.segment_size ? dg.segment_size : dg.data.size();
    for (std::size_t at = 0; at < dg.data.size() && !ended_; at += segment)
    {
        auto part = dg.data.subspan(at, std::min(segment, dg.data.size() - at));
        if (auto change = faults_->pass(FaultDirection::SEND, part, ep.local, *dg.peer, dg.ecn)) {
            change_path(*change);
        }
    }
    return {};
}

void QuicClientConnection::deliver_fault(FaultDirection direction, std::span<const uint8_t> data,
                                         const reactor::SocketAddress& local, const reactor::SocketAddress& peer,
                                         reactor::Ecn ecn)
{
    if (ended_) {
        return;
    }
    if (direction == FaultDirection::RECEIVE) {
        read_packet(data, local, peer, ecn);
        kick();
        state_cv_.notify_all();
        return;
    }
    for (auto& ep: endpoints_)
    {
        if (ep->local == local && !ep->socket->is_closed()) {
            reactor::SendDatagram dg{.data = data, .peer = &peer, .ecn = ecn};
            (void)ep->socket->send_all(std::span(&dg, 1));
            return;
        }
    }
}

void QuicClientConnection::change_path(FaultAction action)
{
    if (path_changing_ || ended_) {
        return;
    }
    if (path_fiber_.joinable()) {
        (void)path_fiber_.join();       // the last one has ended (path_changing_ is false)
    }
    path_changing_ = true;
    bool nat = action == FaultAction::REBIND;
    path_fiber_ = fibers::fiber(fibers::attributes{"quic path change"}, [this, nat] {
        if (migrate(nat)) {
            faults_->injector().count_path_change();
        }
        path_changing_ = false;
    });
}

void QuicClientConnection::reader_loop(Endpoint& ep)
{
    std::size_t buffer = config_.gro ? 65536 : 4096;
    std::vector<uint8_t> storage(RECEIVE_BATCH * buffer);
    std::vector<reactor::RecvDatagram> datagrams(RECEIVE_BATCH);
    for (std::size_t c = 0; c < RECEIVE_BATCH; c++) {
        datagrams[c].buffer = std::span<uint8_t>(storage.data() + c * buffer, buffer);
    }
    while (!ended_)
    {
        auto n = ep.socket->receive(datagrams);
        if (!n) {
            if (!ended_ && !ep.socket->is_closed()) {
                failure_ = std::move(n.error());
                end(fmt::format("the socket failed: {}", memoria::to_string(*failure_)));
            }
            return;
        }
        if (*n == 0) {
            return;         // closed: the connection ended, or the socket was retired
        }
        std::size_t bytes = 0;
        for (std::size_t c = 0; c < *n && !ended_; c++)
        {
            const reactor::RecvDatagram& dg = datagrams[c];
            stats_.bytes_received += dg.size;
            bytes += dg.size;
            if (drop_incoming_) {
                stats_.dropped++;
                continue;
            }
            for_each_segment(dg, [&](std::span<const uint8_t> packet) {
                if (faults_) [[unlikely]] {
                    (void)faults_->pass(FaultDirection::RECEIVE, packet, ep.local, dg.peer, dg.ecn);
                }
                else {
                    read_packet(packet, ep.local, dg.peer, dg.ecn);
                }
            });
        }
        kick();
        state_cv_.notify_all();
        account(bytes, config_.yield_after_bytes, nullptr);
    }
}

void QuicClientConnection::writer_loop()
{
    while (!ended_)
    {
        auto written = write_all();
        if (!written) {
            if (!ended_) {
                failure_ = std::move(written.error());
                end(fmt::format("the socket failed: {}", memoria::to_string(*failure_)));
            }
            return;
        }
        if (ended_) {
            return;
        }
        auto deadline = quic_time(ngtcp2_conn_get_expiry(conn_));
        bool woke;
        {
            std::unique_lock<fibers::mutex> lock(mutex_);
            woke = cv_.wait_until(lock, wait_limit(deadline), [this] { return kick_ || ended_; });
            kick_ = false;
        }
        if (woke && !ended_) {
            settle_before_write();
        }
        if (woke || ended_ || quic_time(ngtcp2_conn_get_expiry(conn_)) > std::chrono::steady_clock::now()) {
            continue;
        }
        int rv;
        {
            SslCall call(&tls_stats_);
            rv = ngtcp2_conn_handle_expiry(conn_, quic_now());
        }
        if (rv == NGTCP2_ERR_IDLE_CLOSE) {
            idle_ = true;
            end("the connection was idle too long");
        }
        else if (rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT) {
            failure_ = make_error(ErrorCode::IO, "{} to {}: the handshake timed out", protocol_, peer_text_).error();
            end("the handshake timed out");
        }
        else if (rv != 0) {
            set_liberr(rv);
            failure_ = quic_failure(rv, "handle_expiry", protocol_, peer_text_).error();
            send_close();
            end(fmt::format("the connection failed: {}", memoria::to_string(*failure_)));
        }
    }
}

Expected<void> QuicClientConnection::migrate(bool nat_rebinding)
{
    if (ended_) {
        return make_error(ErrorCode::CLOSED, "{} connection to {} is closed: {}", protocol_, peer_text_, close_reason_);
    }
    LOGOS_TRY_VOID(add_endpoint());
    Endpoint& fresh = current();
    ngtcp2_addr addr;
    ngtcp2_addr_init(&addr, fresh.local.sockaddr_ptr(), fresh.local.length());
    int rv = 0;
    if (nat_rebinding) {
        ngtcp2_conn_set_local_addr(conn_, &addr);
    }
    else
    {
        ngtcp2_path path{};
        path.local = addr;
        path.remote.addr = const_cast<sockaddr*>(remote_.sockaddr_ptr());
        path.remote.addrlen = remote_.length();
        // Each migration takes a spare connection ID of the server's; one
        // that follows soon after another waits until the server has sent
        // the replacement (NEW_CONNECTION_ID), at most a second.
        auto until = std::chrono::steady_clock::now() + 1s;
        while (true)
        {
            {
                SslCall call(&tls_stats_);
                rv = ngtcp2_conn_initiate_immediate_migration(conn_, &path, quic_now());
            }
            if (rv != NGTCP2_ERR_CONN_ID_BLOCKED || ended_ || std::chrono::steady_clock::now() >= until) {
                break;
            }
            fibers::this_fiber::sleep_for(5ms);
        }
    }
    if (rv != 0) {
        (void)fresh.socket->close();
        endpoints_.pop_back();
        return quic_failure(rv, "initiate_immediate_migration", protocol_, peer_text_);
    }
    start_reader(fresh);
    // The oldest socket goes once a few are open.
    while (endpoints_.size() > KEEP_ENDPOINTS)
    {
        Endpoint& old = *endpoints_.front();
        (void)old.socket->close();
        if (old.reader.joinable()) {
            (void)old.reader.join();
        }
        endpoints_.erase(endpoints_.begin());
    }
    stats_.migrations++;
    kick();
    return {};
}

const ngtcp2_callbacks& QuicClientConnection::callbacks() noexcept
{
    static const ngtcp2_callbacks callbacks = [] {
        ngtcp2_callbacks cb{};
        cb.client_initial = ngtcp2_crypto_client_initial_cb;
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
        cb.recv_retry = [](ngtcp2_conn* conn, const ngtcp2_pkt_hd* hd, void* ud) -> int {
            client(ud).stats_.retries++;
            return ngtcp2_crypto_recv_retry_cb(conn, hd, ud);
        };
        cb.recv_version_negotiation = [](ngtcp2_conn*, const ngtcp2_pkt_hd*, const uint32_t*, std::size_t, void* ud) -> int {
            client(ud).stats_.version_negotiations++;
            return 0;
        };
        cb.recv_stateless_reset = [](ngtcp2_conn*, const ngtcp2_pkt_stateless_reset*, void* ud) -> int {
            client(ud).reset_received_ = true;
            return 0;
        };
        cb.recv_new_token = [](ngtcp2_conn*, const uint8_t* token, std::size_t size, void* ud) -> int {
            QuicClientConnection& c = client(ud);
            if (c.config_.resumption && size > 0) {
                c.config_.resumption->set_token(c.resumption_key_, std::vector<uint8_t>(token, token + size));
                c.stats_.tokens_received++;
            }
            return 0;
        };
        cb.handshake_completed = [](ngtcp2_conn* conn, void* ud) -> int {
            QuicClientConnection& c = client(ud);
            const unsigned char* alpn = nullptr;
            unsigned int alpn_len = 0;
            SSL_get0_alpn_selected(c.ssl_, &alpn, &alpn_len);
            c.alpn_.assign(reinterpret_cast<const char*>(alpn), alpn_len);
            if (!c.own_info_.alpn.empty() && c.alpn_ != c.own_info_.alpn) {
                c.failure_ = make_error(ErrorCode::TLS, "{} to {}: the server selected the ALPN '{}', not '{}'",
                                        c.protocol_, c.peer_text_, c.alpn_, c.own_info_.alpn).error();
                c.error_set_ = true;
                ngtcp2_ccerr_set_tls_alert(&c.last_error_, NO_APPLICATION_PROTOCOL, nullptr, 0);
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            c.handshake_done_ = true;
            c.stats_.resumed = SSL_session_reused(c.ssl_) == 1;
            if (c.config_.keep_alive.count() > 0) {
                ngtcp2_conn_set_keep_alive_timeout(conn, to_quic_duration(c.config_.keep_alive));
            }
            if (c.app_) {
                c.app_->handshake_completed();
            }
            c.state_cv_.notify_all();
            return 0;
        };
        cb.handshake_confirmed = [](ngtcp2_conn*, void* ud) -> int {
            QuicClientConnection& c = client(ud);
            c.confirmed_ = true;
            c.state_cv_.notify_all();
            return 0;
        };
        cb.recv_rx_key = [](ngtcp2_conn*, ngtcp2_encryption_level level, void* ud) -> int {
            QuicClientConnection& c = client(ud);
            if (level != NGTCP2_ENCRYPTION_LEVEL_1RTT || !c.app_ || c.app_started_) {
                return 0;
            }
            if (c.app_->start() != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            c.app_started_ = true;
            return 0;
        };
        cb.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, std::size_t cidlen, void*) -> int {
            cid->datalen = cidlen;
            quic_random(cid->data, cidlen);
            quic_random(token, NGTCP2_STATELESS_RESET_TOKENLEN);
            return 0;
        };
        stream_callbacks(cb);
        // Stream credit: open() waits for it.
        cb.extend_max_local_streams_bidi = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
            QuicClientConnection& c = client(ud);
            c.state_cv_.notify_all();
            return c.app_ && c.app_->extend_max_local_streams(true, max_streams) != 0 ? NGTCP2_ERR_CALLBACK_FAILURE : 0;
        };
        cb.extend_max_local_streams_uni = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
            QuicClientConnection& c = client(ud);
            c.state_cv_.notify_all();
            return c.app_ && c.app_->extend_max_local_streams(false, max_streams) != 0 ? NGTCP2_ERR_CALLBACK_FAILURE : 0;
        };
        return cb;
    }();
    return callbacks;
}

}
