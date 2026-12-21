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

// TLS streams over reactor TCP (docs/http-design.md, "TLS"), on the TLS core
// of QuicLib (memoria/quic/tls.hpp).

#include <memoria/http/tls.hpp>

#include <openssl/err.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>

#include <algorithm>
#include <cstring>

namespace memoria::http {

// The BIO between OpenSSL and a TlsStream's buffers. Its callbacks never
// block: an empty input buffer is a retry ("want read"), a full output buffer
// a retry ("want write"), and the stream does the socket I/O between calls.
struct TlsBio {
    static TlsStream* stream(BIO* bio) {
        return static_cast<TlsStream*>(BIO_get_data(bio));
    }

    static int write(BIO* bio, const char* data, std::size_t size, std::size_t* written)
    {
        BIO_clear_retry_flags(bio);
        TlsStream::Buffer& out = stream(bio)->out_;
        if (out.tail_room() < size && !stream(bio)->flushing_) {
            out.compact();
        }
        std::size_t n = std::min(size, out.tail_room());
        if (n == 0) {
            *written = 0;
            BIO_set_retry_write(bio);
            return 0;
        }
        std::memcpy(out.data.get() + out.end, data, n);
        out.end += n;
        *written = n;
        return 1;
    }

    static int read(BIO* bio, char* data, std::size_t size, std::size_t* read)
    {
        BIO_clear_retry_flags(bio);
        TlsStream* s = stream(bio);
        TlsStream::Buffer& in = s->in_;
        if (in.size() == 0) {
            *read = 0;
            if (!s->eof_) {
                BIO_set_retry_read(bio);
            }
            return 0;
        }
        std::size_t n = std::min(size, in.size());
        std::memcpy(data, in.data.get() + in.begin, n);
        in.begin += n;
        if (in.begin == in.end) {
            in.begin = in.end = 0;
        }
        *read = n;
        return 1;
    }

    static long ctrl(BIO* bio, int cmd, long, void*)
    {
        TlsStream* s = stream(bio);
        switch (cmd) {
            case BIO_CTRL_FLUSH:    return 1;      // the stream flushes between calls
            case BIO_CTRL_PENDING:  return static_cast<long>(s->in_.size());
            case BIO_CTRL_WPENDING: return static_cast<long>(s->out_.size());
            case BIO_CTRL_EOF:      return s->eof_ && s->in_.size() == 0;
            case BIO_CTRL_DUP:      return 1;
            default:                return 0;
        }
    }

    static int create(BIO* bio) {
        BIO_set_init(bio, 1);
        return 1;
    }

    static int destroy(BIO*) {
        return 1;           // the buffers belong to the stream
    }
};

namespace {

BIO_METHOD* make_bio_method() noexcept
{
    BIO_METHOD* m = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "memoria TLS buffers");
    if (!m) {
        return nullptr;
    }
    BIO_meth_set_write_ex(m, TlsBio::write);
    BIO_meth_set_read_ex(m, TlsBio::read);
    BIO_meth_set_ctrl(m, TlsBio::ctrl);
    BIO_meth_set_create(m, TlsBio::create);
    BIO_meth_set_destroy(m, TlsBio::destroy);
    return m;
}

// Made by the first TLS stream, before its SslCall, so that its allocations
// are no stream's; it lives as long as the process.
BIO_METHOD* bio_method() noexcept
{
    static BIO_METHOD* method = make_bio_method();
    return method;
}

}

// ---------------------------------------------------------------- TlsStream

void TlsStream::Buffer::compact() noexcept
{
    if (begin > 0) {
        std::memmove(data.get(), data.get() + begin, size());
        end -= begin;
        begin = 0;
    }
}

TlsStream::TlsStream(std::shared_ptr<TlsContext> context, std::unique_ptr<TcpStream> tcp):
    context_(std::move(context)),
    tcp_(std::move(tcp)),
    peer_(fmt::format("tls {}", tcp_->peer().substr(tcp_->peer().find(' ') + 1)))
{
    in_.data = std::make_unique<uint8_t[]>(INPUT_BUFFER);
    in_.capacity = INPUT_BUFFER;
    out_.data = std::make_unique<uint8_t[]>(OUTPUT_BUFFER);
    out_.capacity = OUTPUT_BUFFER;
}

TlsStream::~TlsStream() noexcept
{
    if (ssl_) {
        SslCall call(nullptr);
        SSL_free(ssl_);         // frees the BIO, which points at this stream
        ERR_clear_error();
    }
}

namespace {

Expected<void> check_stream(const std::shared_ptr<TlsContext>& context, bool server)
{
    if (!tls_initialized()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "TLS stream: init_tls() was not called");
    }
    if (!context || context->is_server() != server) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "TLS stream: a {} stream needs a {} context",
                          server ? "server" : "client", server ? "server" : "client");
    }
    return {};
}

bool is_ip_address(const std::string& text)
{
    in6_addr a6{};
    in_addr a4{};
    return inet_pton(AF_INET, text.c_str(), &a4) == 1 || inet_pton(AF_INET6, text.c_str(), &a6) == 1;
}

}

Expected<std::unique_ptr<TlsStream>> TlsStream::server(std::shared_ptr<TlsContext> context, std::unique_ptr<TcpStream> tcp)
{
    LOGOS_TRY_VOID(check_stream(context, true));
    BIO_METHOD* method = bio_method();
    if (!method) {
        return make_error(ErrorCode::TLS, "BIO_meth_new failed: {}", take_openssl_errors());
    }
    std::unique_ptr<TlsStream> stream(new TlsStream(std::move(context), std::move(tcp)));

    SslCall call(&stream->stats_);
    stream->ssl_ = SSL_new(stream->context_->get());
    if (!stream->ssl_) {
        return make_error(ErrorCode::TLS, "SSL_new: {}", call.errors());
    }
    BIO* bio = BIO_new(method);
    if (!bio) {
        return make_error(ErrorCode::TLS, "BIO_new: {}", call.errors());
    }
    BIO_set_data(bio, stream.get());
    SSL_set_bio(stream->ssl_, bio, bio);        // one reference for both directions
    SSL_set_accept_state(stream->ssl_);
    return stream;
}

Expected<std::unique_ptr<TlsStream>> TlsStream::client(std::shared_ptr<TlsContext> context, std::unique_ptr<TcpStream> tcp,
                                                       std::string_view server_name)
{
    LOGOS_TRY_VOID(check_stream(context, false));
    BIO_METHOD* method = bio_method();
    if (!method) {
        return make_error(ErrorCode::TLS, "BIO_meth_new failed: {}", take_openssl_errors());
    }
    std::unique_ptr<TlsStream> stream(new TlsStream(std::move(context), std::move(tcp)));

    SslCall call(&stream->stats_);
    SSL* ssl = stream->ssl_ = SSL_new(stream->context_->get());
    if (!ssl) {
        return make_error(ErrorCode::TLS, "SSL_new: {}", call.errors());
    }
    BIO* bio = BIO_new(method);
    if (!bio) {
        return make_error(ErrorCode::TLS, "BIO_new: {}", call.errors());
    }
    BIO_set_data(bio, stream.get());
    SSL_set_bio(ssl, bio, bio);
    SSL_set_connect_state(ssl);

    std::string name(server_name);
    if (!name.empty())
    {
        if (is_ip_address(name)) {
            if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), name.c_str()) != 1) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "TLS client: can't verify against the address {}: {}", name, call.errors());
            }
        }
        else {
            if (SSL_set_tlsext_host_name(ssl, name.c_str()) != 1 || SSL_set1_host(ssl, name.c_str()) != 1) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "TLS client: bad server name '{}': {}", name, call.errors());
            }
        }
    }
    return stream;
}

Expected<bool> TlsStream::fill()
{
    if (in_.begin > 0 && in_.tail_room() < in_.capacity / 4) {
        in_.compact();
    }
    if (in_.tail_room() == 0) {
        return make_error(ErrorCode::INTERNAL, "TLS {}: the input buffer is full and OpenSSL wants more", peer_);
    }
    LOGOS_TRY(std::size_t n, tcp_->read(in_.data.get() + in_.end, in_.tail_room()));
    stats_.socket_reads++;
    if (n == 0) {
        eof_ = true;
        return false;
    }
    in_.end += n;
    stats_.bytes_in += n;
    return true;
}

Expected<void> TlsStream::handshake()
{
    while (!handshake_done_)
    {
        int kind = SSL_ERROR_NONE;
        Error failed;
        {
            SslCall call(&stats_);
            int result = SSL_do_handshake(ssl_);
            if (result == 1) {
                handshake_done_ = true;
            }
            else {
                kind = SSL_get_error(ssl_, result);
                if (kind != SSL_ERROR_WANT_READ && kind != SSL_ERROR_WANT_WRITE)
                {
                    unsigned long first = ERR_peek_error();
                    bool truncated = eof_ && (kind == SSL_ERROR_SYSCALL ||
                                              ERR_GET_REASON(first) == SSL_R_UNEXPECTED_EOF_WHILE_READING);
                    if (truncated) {
                        failed = make_error(ErrorCode::END_OF_FILE, "TLS handshake with {}: the connection ended ({})",
                                            peer_, call.errors());
                    }
                    else {
                        failed = call.failure(ssl_, result, fmt::format("handshake with {}", peer_));
                    }
                }
            }
        }

        // A flight, or the alert that tells the peer why it failed.
        auto flushed = flush();
        if (!failed.empty()) {
            return std::unexpected(std::move(failed));
        }
        LOGOS_TRY_VOID(std::move(flushed));

        if (kind == SSL_ERROR_WANT_READ)
        {
            if (eof_) {
                return make_error(ErrorCode::END_OF_FILE, "TLS handshake with {}: the connection ended", peer_);
            }
            LOGOS_TRY_VOID(fill());     // at the end of the stream the next call reports it
        }
    }
    return {};
}

Expected<void> TlsStream::ensure_handshake()
{
    if (!handshake_done_) [[unlikely]] {
        return handshake();
    }
    return {};
}

Expected<std::size_t> TlsStream::read(uint8_t* data, std::size_t size)
{
    if (closed_by_peer_) {
        return std::size_t{0};
    }
    LOGOS_TRY_VOID(ensure_handshake());

    while (true)
    {
        int kind;
        {
            SslCall call(&stats_);
            std::size_t n = 0;
            int result = SSL_read_ex(ssl_, data, size, &n);
            if (result == 1) {
                return n;
            }
            kind = SSL_get_error(ssl_, result);
            if (kind == SSL_ERROR_ZERO_RETURN) {
                (void)call.errors();
                closed_by_peer_ = true;
                return std::size_t{0};
            }
            if (kind == SSL_ERROR_SSL || kind == SSL_ERROR_SYSCALL)
            {
                if (eof_ && in_.size() == 0) {
                    (void)call.errors();
                    return make_error(ErrorCode::END_OF_FILE, "TLS read from {}: the connection ended without close_notify", peer_);
                }
                return call.failure(ssl_, result, fmt::format("read from {}", peer_));
            }
        }

        if (kind == SSL_ERROR_WANT_READ)
        {
            if (eof_) {
                return make_error(ErrorCode::END_OF_FILE, "TLS read from {}: the connection ended without close_notify", peer_);
            }
            if (flush_on_read_ && out_.size() > 0) {
                LOGOS_TRY_VOID(flush());
            }
            LOGOS_TRY_VOID(fill());
        }
        else if (kind == SSL_ERROR_WANT_WRITE) {
            // The output buffer is full (the reader found the peer not
            // reading); wait for the flush.
            LOGOS_TRY_VOID(flush());
        }
        else {
            return make_error(ErrorCode::INTERNAL, "TLS read from {}: unexpected SSL_get_error {}", peer_, kind);
        }
    }
}

Expected<void> TlsStream::write(const uint8_t* data, std::size_t size)
{
    if (shut_down_) {
        return make_error(ErrorCode::CLOSED, "TLS write to {}: the stream is shut down", peer_);
    }
    LOGOS_TRY_VOID(ensure_handshake());

    while (size > 0)
    {
        // A record holds at most 16 KiB of plaintext.
        std::size_t chunk = std::min<std::size_t>(size, 16 * 1024);
        std::size_t written = 0;
        int kind = SSL_ERROR_NONE;
        {
            SslCall call(&stats_);
            int result = SSL_write_ex(ssl_, data, chunk, &written);
            if (result != 1) {
                kind = SSL_get_error(ssl_, result);
                if (kind != SSL_ERROR_WANT_WRITE) {
                    return call.failure(ssl_, result, fmt::format("write to {}", peer_));
                }
            }
        }
        if (kind == SSL_ERROR_WANT_WRITE) {
            // The same arguments again after the flush, as OpenSSL requires.
            LOGOS_TRY_VOID(flush());
            continue;
        }

        data += written;
        size -= written;
        if (out_.size() >= FLUSH_THRESHOLD) {
            LOGOS_TRY_VOID(flush());
        }
    }
    return {};
}

Expected<void> TlsStream::flush()
{
    std::unique_lock<fibers::mutex> lock(flush_mutex_);
    if (out_.size() == 0) {
        return {};
    }

    auto t0 = std::chrono::steady_clock::now();
    flushing_ = true;
    Expected<void> result;
    // An SSL call of another fiber may append while this one waits on the
    // socket; nothing moves the bytes in the meantime (flushing_).
    while (out_.size() > 0)
    {
        std::size_t n = out_.size();
        result = tcp_->write(out_.data.get() + out_.begin, n);
        if (!result) {
            break;
        }
        out_.begin += n;
        stats_.socket_writes++;
        stats_.bytes_out += n;
    }
    if (out_.size() == 0) {
        out_.begin = out_.end = 0;
    }
    flushing_ = false;

    auto took = std::chrono::steady_clock::now() - t0;
    if (took > stats_.longest_flush) {
        stats_.longest_flush = took;
    }
    return result;
}

Expected<void> TlsStream::shutdown()
{
    if (shut_down_) {
        return {};
    }
    shut_down_ = true;

    if (handshake_done_ && !tcp_->is_aborted())
    {
        for (int attempt = 0; attempt < 2; attempt++)
        {
            int kind = SSL_ERROR_NONE;
            {
                SslCall call(&stats_);
                int result = SSL_shutdown(ssl_);
                if (result < 0) {
                    kind = SSL_get_error(ssl_, result);
                    if (kind != SSL_ERROR_WANT_WRITE && kind != SSL_ERROR_WANT_READ) {
                        return call.failure(ssl_, result, fmt::format("shutdown of {}", peer_));
                    }
                    (void)call.errors();
                }
            }
            LOGOS_TRY_VOID(flush());
            if (kind != SSL_ERROR_WANT_WRITE) {
                break;
            }
        }
    }
    return tcp_->shutdown();
}

void TlsStream::abort() noexcept {
    tcp_->abort();
}

std::string_view TlsStream::alpn() const noexcept
{
    const unsigned char* data{};
    unsigned int len{};
    SSL_get0_alpn_selected(ssl_, &data, &len);
    return std::string_view(reinterpret_cast<const char*>(data), len);
}

std::string_view TlsStream::server_name() const noexcept
{
    const char* name = SSL_get_servername(ssl_, TLSEXT_NAMETYPE_host_name);
    return name ? std::string_view(name) : std::string_view();
}

}
