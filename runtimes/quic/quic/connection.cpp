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

#include <memoria/quic/connection.hpp>

#include <memoria/fibers/fiber.hpp>

#include <array>

namespace memoria::quic {

namespace {

constexpr std::size_t TX_BUFFER = 64 * 1024;

}

Expected<void> QuicRegistry::add(QuicApplicationEntry entry)
{
    if (entry.info.alpn.empty() || entry.info.alpn.size() > 255) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a QUIC application's ALPN token '{}' must be 1 to 255 bytes",
                          entry.info.alpn);
    }
    if (find(entry.info.alpn)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the QUIC application '{}' is registered already", entry.info.alpn);
    }
    if (!entry.make) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the QUIC application '{}' has no factory", entry.info.alpn);
    }
    entries_.push_back(std::move(entry));
    return {};
}


QuicConnection::QuicConnection(std::string protocol, std::string peer_text, const QuicApplicationInfo* info):
    info_(info),
    protocol_(std::move(protocol)),
    peer_text_(std::move(peer_text)),
    tx_(TX_BUFFER)
{
    ngtcp2_ccerr_default(&last_error_);
    conn_ref_.get_conn = [](ngtcp2_crypto_conn_ref* ref) {
        return static_cast<QuicConnection*>(ref->user_data)->conn_;
    };
    conn_ref_.user_data = this;
    budget_switches_ = switch_count();
}

QuicConnection::~QuicConnection() noexcept
{
    SslCall call(&tls_stats_);
    if (conn_) {
        ngtcp2_conn_del(conn_);
    }
    if (ssl_) {
        SSL_set_app_data(ssl_, nullptr);
        SSL_free(ssl_);
    }
    if (ossl_) {
        ngtcp2_crypto_ossl_ctx_del(ossl_);
    }
}

Expected<void> QuicConnection::init_ssl(const TlsContext& context)
{
    std::string_view with = is_server() ? "with" : "to";
    SslCall call(&tls_stats_);
    if (ngtcp2_crypto_ossl_ctx_new(&ossl_, nullptr) != 0) {
        ossl_ = nullptr;
        return make_error(ErrorCode::TLS, "{} {} {}: ngtcp2_crypto_ossl_ctx_new failed", protocol_, with, peer_text_);
    }
    ssl_ = SSL_new(context.get());
    if (!ssl_) {
        return make_error(ErrorCode::TLS, "{} {} {}: SSL_new: {}", protocol_, with, peer_text_, call.errors());
    }
    ngtcp2_crypto_ossl_ctx_set_ssl(ossl_, ssl_);
    if (is_server())
    {
        if (ngtcp2_crypto_ossl_configure_server_session(ssl_) != 0) {
            return make_error(ErrorCode::TLS, "{} with {}: ngtcp2_crypto_ossl_configure_server_session: {}",
                              protocol_, peer_text_, call.errors());
        }
        SSL_set_app_data(ssl_, &conn_ref_);
        SSL_set_accept_state(ssl_);
    }
    else
    {
        if (ngtcp2_crypto_ossl_configure_client_session(ssl_) != 0) {
            return make_error(ErrorCode::TLS, "{} to {}: ngtcp2_crypto_ossl_configure_client_session: {}",
                              protocol_, peer_text_, call.errors());
        }
        SSL_set_app_data(ssl_, &conn_ref_);
        SSL_set_connect_state(ssl_);
    }
    return {};
}

void QuicConnection::set_liberr(int rv) noexcept
{
    if (error_set_) {
        return;
    }
    error_set_ = true;
    ngtcp2_ccerr_set_liberr(&last_error_, rv, nullptr, 0);
}

void QuicConnection::set_app_error(uint64_t code, std::string_view reason) noexcept
{
    if (error_set_) {
        return;
    }
    error_set_ = true;
    // The reason must live until the CONNECTION_CLOSE is written: the
    // callers pass literals.
    ngtcp2_ccerr_set_application_error(&last_error_, code, reinterpret_cast<const uint8_t*>(reason.data()), reason.size());
}

bool QuicConnection::closes_without_error() const noexcept
{
    if (last_error_.type == NGTCP2_CCERR_TYPE_APPLICATION) {
        return last_error_.error_code == (info_ ? info_->no_error_code : 0);
    }
    return last_error_.error_code == NGTCP2_NO_ERROR;
}

void QuicConnection::account(std::size_t bytes, std::size_t limit, uint64_t* yields)
{
    if (limit == 0) {
        return;
    }
    if (switch_count() != budget_switches_) {
        budget_bytes_ = 0;
    }
    budget_bytes_ += bytes;
    if (budget_bytes_ >= limit) {
        if (yields) {
            (*yields)++;
        }
        fibers::this_fiber::yield();
        budget_bytes_ = 0;
    }
    budget_switches_ = switch_count();
}

void QuicConnection::settle_before_write()
{
    if (info_ && info_->settle_writes) {
        fibers::this_fiber::yield();
    }
}

ngtcp2_ssize QuicConnection::write_pkt(ngtcp2_conn*, ngtcp2_path* path, ngtcp2_pkt_info* pi, uint8_t* dest,
                                       std::size_t destlen, ngtcp2_tstamp ts, void* user_data)
{
    QuicConnection& c = self(user_data);
    std::array<ngtcp2_vec, 16> vec;
    while (true)
    {
        int64_t stream_id = -1;
        bool fin = false;
        ngtcp2_ssize count = 0;
        if (c.app_ && c.app_started_ && ngtcp2_conn_get_max_data_left(c.conn_)) {
            count = c.app_->next_data(stream_id, fin, vec.data(), vec.size());
            if (count < 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }
        ngtcp2_ssize written = -1;
        uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
        if (fin) {
            flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
        }
        ngtcp2_ssize n = ngtcp2_conn_writev_stream(c.conn_, path, pi, dest, destlen, &written, flags, stream_id,
                                                   vec.data(), static_cast<std::size_t>(count), ts);
        if (n < 0)
        {
            if (!c.app_ && (n == NGTCP2_ERR_STREAM_DATA_BLOCKED || n == NGTCP2_ERR_STREAM_SHUT_WR ||
                            n == NGTCP2_ERR_WRITE_MORE))
            {
                c.set_liberr(static_cast<int>(n));
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            switch (n) {
                case NGTCP2_ERR_STREAM_DATA_BLOCKED:
                    if (c.app_->stream_blocked(stream_id) != 0) {
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                    }
                    continue;
                case NGTCP2_ERR_STREAM_SHUT_WR:
                    if (c.app_->stream_shut_wr(stream_id) != 0) {
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                    }
                    continue;
                case NGTCP2_ERR_WRITE_MORE:
                    if (c.app_->data_written(stream_id, static_cast<uint64_t>(written)) != 0) {
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                    }
                    continue;
                default:
                    c.set_liberr(static_cast<int>(n));
                    return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }
        if (written >= 0 && c.app_ && c.app_->data_written(stream_id, static_cast<uint64_t>(written)) != 0) {
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        return n;
    }
}

void QuicConnection::stream_callbacks(ngtcp2_callbacks& cb) noexcept
{
    cb.recv_stream_data = [](ngtcp2_conn*, uint32_t flags, int64_t stream_id, uint64_t, const uint8_t* data,
                             std::size_t datalen, void* ud, void*) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->recv_stream_data(flags, stream_id, std::span<const uint8_t>(data, datalen)) == 0
             ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.acked_stream_data_offset = [](ngtcp2_conn*, int64_t stream_id, uint64_t, uint64_t datalen, void* ud, void*) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->acked_stream_data(stream_id, datalen) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.stream_open = [](ngtcp2_conn*, int64_t stream_id, void* ud) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->stream_open(stream_id) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.stream_close = [](ngtcp2_conn*, uint32_t flags, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->stream_close(flags, stream_id, app_error_code) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.stream_reset = [](ngtcp2_conn*, int64_t stream_id, uint64_t final_size, uint64_t app_error_code, void* ud, void*) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->stream_reset(stream_id, final_size, app_error_code) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.stream_stop_sending = [](ngtcp2_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->stream_stop_sending(stream_id, app_error_code) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.extend_max_remote_streams_bidi = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->extend_max_remote_streams(true, max_streams) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.extend_max_remote_streams_uni = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->extend_max_remote_streams(false, max_streams) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.extend_max_local_streams_bidi = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->extend_max_local_streams(true, max_streams) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.extend_max_local_streams_uni = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->extend_max_local_streams(false, max_streams) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
    cb.extend_max_stream_data = [](ngtcp2_conn*, int64_t stream_id, uint64_t max_data, void* ud, void*) -> int {
        QuicConnection& c = self(ud);
        if (!c.app_) {
            return 0;
        }
        return c.app_->extend_max_stream_data(stream_id, max_data) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    };
}

}
