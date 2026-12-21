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

#include "tls.hpp"

#include <openssl/err.h>
#include <openssl/x509_vfy.h>

#include <mutex>

namespace memoria::spike {

std::string take_openssl_errors()
{
    std::string text;
    const char* file{};
    int line{};
    const char* func{};
    const char* data{};
    int flags{};
    while (unsigned long code = ERR_get_error_all(&file, &line, &func, &data, &flags))
    {
        char buf[256];
        ERR_error_string_n(code, buf, sizeof(buf));
        if (!text.empty()) {
            text += "; ";
        }
        text += buf;
        if (data && (flags & ERR_TXT_STRING) && *data) {
            text += " (";
            text += data;
            text += ")";
        }
    }
    return text;
}

namespace {

uint64_t switch_count() {
    return fibers::Scheduler::current().stats().switches;
}

const char* ssl_error_kind(int kind)
{
    switch (kind) {
        case SSL_ERROR_NONE:             return "none";
        case SSL_ERROR_SSL:              return "protocol error";
        case SSL_ERROR_WANT_READ:        return "want read";
        case SSL_ERROR_WANT_WRITE:       return "want write";
        case SSL_ERROR_SYSCALL:          return "unexpected end of input";
        case SSL_ERROR_ZERO_RETURN:      return "closed";
        default:                         return "other";
    }
}

}

SslCall::SslCall(AllocCounters* charge, const char* name):
    switches_(switch_count()),
    start_(std::chrono::steady_clock::now()),
    previous_(std::exchange(openssl_charge_to(), charge)),
    name_(name)
{
    ERR_clear_error();
}

SslCall::~SslCall() noexcept
{
    assert_no_switch();
    record_call(name_, std::chrono::steady_clock::now() - start_);
    openssl_charge_to() = previous_;
}

void SslCall::assert_no_switch() const
{
    if (switch_count() != switches_) {
        panic("an SSL call was interrupted by a fiber switch: the thread's OpenSSL error queue is no longer this call's");
    }
}

std::string SslCall::errors()
{
    assert_no_switch();
    return take_openssl_errors();
}

Unexpected SslCall::failure(SSL* ssl, int result, std::string_view what)
{
    assert_no_switch();
    int kind = SSL_get_error(ssl, result);
    std::string errors = take_openssl_errors();
    std::string verify;
    long vr = SSL_get_verify_result(ssl);
    if (vr != X509_V_OK) {
        verify = fmt::format(" [verify: {}]", X509_verify_cert_error_string(vr));
    }
    return make_error(ErrorCode::IO, "TLS {} failed ({}): {}{}", what, ssl_error_kind(kind),
                      errors.empty() ? "no OpenSSL error" : errors, verify);
}


namespace {

int select_alpn(SSL*, const unsigned char** out, unsigned char* outlen,
                const unsigned char* in, unsigned int inlen, void* arg)
{
    auto* wire = static_cast<std::vector<uint8_t>*>(arg);
    unsigned char* selected{};
    if (SSL_select_next_proto(&selected, outlen, wire->data(), static_cast<unsigned>(wire->size()), in, inlen) == OPENSSL_NPN_NEGOTIATED) {
        *out = selected;
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

std::vector<uint8_t> alpn_to_wire(const std::vector<std::string>& alpn)
{
    std::vector<uint8_t> wire;
    for (auto& p: alpn) {
        wire.push_back(static_cast<uint8_t>(p.size()));
        wire.insert(wire.end(), p.begin(), p.end());
    }
    return wire;
}

}

Expected<TlsContext> TlsContext::server(const CertAndKey& cert, const std::vector<std::string>& alpn)
{
    ERR_clear_error();
    TlsContext result;
    result.ctx_.reset(SSL_CTX_new(TLS_server_method()));
    if (!result.ctx_) {
        return make_error(ErrorCode::INTERNAL, "SSL_CTX_new: {}", take_openssl_errors());
    }
    SSL_CTX* ctx = result.ctx_.get();
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    if (SSL_CTX_use_certificate(ctx, cert.cert.get()) != 1 || SSL_CTX_use_PrivateKey(ctx, cert.key.get()) != 1) {
        return make_error(ErrorCode::INTERNAL, "can't use the certificate: {}", take_openssl_errors());
    }
    result.alpn_wire_ = std::make_unique<std::vector<uint8_t>>(alpn_to_wire(alpn));
    SSL_CTX_set_alpn_select_cb(ctx, select_alpn, result.alpn_wire_.get());
    return result;
}

Expected<TlsContext> TlsContext::client(X509* trusted, const std::vector<std::string>& alpn)
{
    ERR_clear_error();
    TlsContext result;
    result.ctx_.reset(SSL_CTX_new(TLS_client_method()));
    if (!result.ctx_) {
        return make_error(ErrorCode::INTERNAL, "SSL_CTX_new: {}", take_openssl_errors());
    }
    SSL_CTX* ctx = result.ctx_.get();
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    if (trusted) {
        X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), trusted);
    }
    result.alpn_wire_ = std::make_unique<std::vector<uint8_t>>(alpn_to_wire(alpn));
    if (SSL_CTX_set_alpn_protos(ctx, result.alpn_wire_->data(), static_cast<unsigned>(result.alpn_wire_->size())) != 0) {
        return make_error(ErrorCode::INTERNAL, "SSL_CTX_set_alpn_protos: {}", take_openssl_errors());
    }
    return result;
}


TlsStream::TlsStream(BinaryInputStream in, BinaryOutputStream out, AllocCounters* charge, std::string name):
    in_(std::move(in)), out_(std::move(out)),
    read_buffer_(16 * 1024), write_buffer_(16 * 1024),
    charge_(charge), name_(std::move(name))
{}

Expected<std::unique_ptr<TlsStream>> TlsStream::create(const TlsContext& ctx, bool server,
        BinaryInputStream in, BinaryOutputStream out, const std::string& sni,
        AllocCounters* charge, std::string name)
{
    std::unique_ptr<TlsStream> stream(new TlsStream(std::move(in), std::move(out), charge, std::move(name)));

    SslCall call(charge);
    stream->ssl_.reset(SSL_new(ctx.get()));
    if (!stream->ssl_) {
        return make_error(ErrorCode::INTERNAL, "SSL_new: {}", take_openssl_errors());
    }
    SSL* ssl = stream->ssl_.get();
    stream->in_bio_ = BIO_new(BIO_s_mem());
    stream->out_bio_ = BIO_new(BIO_s_mem());
    // An empty input BIO means "no data yet", not the end of the stream.
    BIO_set_mem_eof_return(stream->in_bio_, -1);
    SSL_set_bio(ssl, stream->in_bio_, stream->out_bio_);

    if (server) {
        SSL_set_accept_state(ssl);
    }
    else {
        SSL_set_connect_state(ssl);
        if (!sni.empty()) {
            SSL_set_tlsext_host_name(ssl, sni.c_str());
            SSL_set1_host(ssl, sni.c_str());
        }
    }
    ERR_clear_error();
    return stream;
}

Expected<bool> TlsStream::fill()
{
    LOGOS_TRY(std::size_t n, in_.read(read_buffer_.data(), read_buffer_.size()));
    stats_.socket_reads++;
    if (n == 0) {
        eof_ = true;
        BIO_set_mem_eof_return(in_bio_, 0);
        return false;
    }
    stats_.bytes_in += n;
    // A memory BIO write fails only when out of memory, which terminates.
    BIO_write(in_bio_, read_buffer_.data(), static_cast<int>(n));
    return true;
}

Expected<void> TlsStream::handshake()
{
    while (true)
    {
        int result;
        Error failed;
        {
            SslCall call(charge_);
            result = SSL_do_handshake(ssl_.get());
            if (result != 1) {
                int kind = SSL_get_error(ssl_.get(), result);
                if (kind != SSL_ERROR_WANT_READ && kind != SSL_ERROR_WANT_WRITE) {
                    failed = call.failure(ssl_.get(), result, fmt::format("handshake of {}", name_));
                }
            }
        }

        // Flight or alert: the peer learns of a failure from the alert.
        auto flushed = flush();
        if (!failed.empty()) {
            return std::unexpected(std::move(failed));
        }
        LOGOS_TRY_VOID(std::move(flushed));

        if (result == 1) {
            return {};
        }

        LOGOS_TRY(bool more, fill());
        if (!more)
        {
            // Let OpenSSL see the end: it may hold an alert it has not
            // reported yet.
            SslCall call(charge_);
            int r = SSL_do_handshake(ssl_.get());
            if (r == 1) {
                return {};
            }
            return call.failure(ssl_.get(), r, fmt::format("handshake of {} (the peer closed the connection)", name_));
        }
    }
}

Expected<std::size_t> TlsStream::read(uint8_t* data, std::size_t size)
{
    while (true)
    {
        std::size_t n = 0;
        int kind;
        {
            SslCall call(charge_);
            int result = SSL_read_ex(ssl_.get(), data, size, &n);
            if (result == 1) {
                return n;
            }
            kind = SSL_get_error(ssl_.get(), result);
            if (kind == SSL_ERROR_ZERO_RETURN) {
                return std::size_t{0};
            }
            if (kind == SSL_ERROR_SSL || kind == SSL_ERROR_SYSCALL)
            {
                if (eof_ && BIO_ctrl_pending(in_bio_) == 0) {
                    (void)take_openssl_errors();
                    return make_error(ErrorCode::END_OF_FILE, "TLS read of {}: the connection ended without close_notify", name_);
                }
                return call.failure(ssl_.get(), result, fmt::format("read of {}", name_));
            }
        }

        if (kind == SSL_ERROR_WANT_READ) {
            LOGOS_TRY_VOID(fill());     // at the end of the stream the next SSL_read reports it
        }
        else {
            // WANT_WRITE does not happen with a memory BIO, which grows.
            return make_error(ErrorCode::INTERNAL, "TLS read of {}: unexpected SSL_get_error {}", name_, kind);
        }
    }
}

Expected<void> TlsStream::write(const uint8_t* data, std::size_t size)
{
    while (size > 0)
    {
        std::size_t chunk = std::min<std::size_t>(size, 16 * 1024);
        std::size_t written = 0;
        {
            SslCall call(charge_);
            int result = SSL_write_ex(ssl_.get(), data, chunk, &written);
            if (result != 1) {
                return call.failure(ssl_.get(), result, fmt::format("write of {}", name_));
            }
        }
        data += written;
        size -= written;

        if (pending_output() >= FLUSH_THRESHOLD) {
            LOGOS_TRY_VOID(flush());
        }
    }
    return {};
}

std::size_t TlsStream::pending_output() const {
    return BIO_ctrl_pending(out_bio_);
}

Expected<void> TlsStream::flush()
{
    std::unique_lock<fibers::mutex> lock(flush_mutex_);
    auto t0 = std::chrono::steady_clock::now();
    while (pending_output() > 0)
    {
        int n = BIO_read(out_bio_, write_buffer_.data(), static_cast<int>(write_buffer_.size()));
        if (n <= 0) {
            break;
        }
        LOGOS_TRY(std::size_t written, out_.write_fully(write_buffer_.data(), static_cast<std::size_t>(n)));
        stats_.socket_writes++;
        stats_.bytes_out += written;
        if (written < static_cast<std::size_t>(n)) {
            return make_error(ErrorCode::END_OF_FILE, "TLS flush of {}: the connection is closed", name_);
        }
    }
    auto took = std::chrono::steady_clock::now() - t0;
    if (took > stats_.longest_flush) {
        stats_.longest_flush = took;
    }
    return {};
}

Expected<void> TlsStream::shutdown()
{
    {
        SslCall call(charge_);
        int result = SSL_shutdown(ssl_.get());
        if (result < 0) {
            return call.failure(ssl_.get(), result, fmt::format("shutdown of {}", name_));
        }
    }
    return flush();
}

std::string TlsStream::alpn() const
{
    const unsigned char* data{};
    unsigned int len{};
    SSL_get0_alpn_selected(ssl_.get(), &data, &len);
    return std::string(reinterpret_cast<const char*>(data), len);
}

}
