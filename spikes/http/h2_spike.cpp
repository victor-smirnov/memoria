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

// Spike A (docs/http-design.md): HTTP/2 over TLS with nghttp2 and OpenSSL on
// the reactor's fibers. A server and a client in one process, on one
// reactor thread, over a loopback TCP connection.
//
// A connection has a reader fiber (socket -> TLS -> nghttp2_session_mem_recv2)
// and a writer fiber (nghttp2_session_mem_send2 -> TLS -> socket); a request
// has a handler fiber on the server. nghttp2 and OpenSSL calls never suspend
// a fiber (NoSwitchScope and SslCall check it); only the socket I/O between
// them does.
//
// Checks, printed as ok/FAIL lines:
//  (a) the reactor thread is not held: a watchdog fiber's 1 ms sleeps wake
//      late by less than WATCHDOG_LIMIT while 32 MiB and more go through;
//  (b) nghttp2's allocations go through nghttp2_mem into a per-connection
//      resource, OpenSSL's through CRYPTO_set_mem_functions, all on the
//      reactor thread;
//  (d) flow control: the server consumes a request body slowly with
//      automatic WINDOW_UPDATE off, and never holds more than the window;
//      TCP back-pressure blocks the server's writer fiber, not the thread.
// (c) is in tls_errors_spike.cpp.

#include "common/spike.hpp"
#include "common/tls.hpp"

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <nghttp2/nghttp2.h>
#include <openssl/crypto.h>
#include <openssl/ssl.h>

#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::reactor;
using namespace memoria::spike;
using namespace std::chrono_literals;

namespace {

// Blocking shows as tens of milliseconds; on a quiet machine the spikes stay
// under 3 ms, and under a parallel ctest run slowed execution counts too.
constexpr auto WATCHDOG_LIMIT = 10ms;
constexpr std::size_t BIG_RESPONSE = 32 * 1024 * 1024;
constexpr std::size_t SLOW_BODY = 1024 * 1024;
constexpr std::size_t ECHO_BODY = 100 * 1000;
constexpr int32_t SERVER_WINDOW = 65535;
constexpr int32_t CLIENT_WINDOW = 64 * 1024 * 1024;

uint8_t pattern(std::size_t i) {
    return static_cast<uint8_t>((i * 7 + 3) & 0xFF);
}

std::string make_body(std::size_t size, std::size_t seed)
{
    std::string body(size, '\0');
    for (std::size_t c = 0; c < size; c++) {
        body[c] = static_cast<char>(pattern(c + seed));
    }
    return body;
}

nghttp2_nv make_nv(const std::string& name, const std::string& value)
{
    return nghttp2_nv{
        reinterpret_cast<uint8_t*>(const_cast<char*>(name.data())),
        reinterpret_cast<uint8_t*>(const_cast<char*>(value.data())),
        name.size(), value.size(), NGHTTP2_NV_FLAG_NONE
    };
}

Unexpected h2_error(int code, const char* what) {
    return make_error(ErrorCode::IO, "nghttp2 {}: {}", what, nghttp2_strerror(code));
}


// nghttp2_mem over a memory resource.
nghttp2_mem make_mem(std::pmr::memory_resource* res)
{
    return nghttp2_mem{
        res,
        [](size_t size, void* ud) -> void* { return c_malloc(static_cast<std::pmr::memory_resource*>(ud), size); },
        [](void* ptr, void* ud) { c_free(static_cast<std::pmr::memory_resource*>(ud), ptr); },
        [](size_t n, size_t size, void* ud) -> void* { return c_calloc(static_cast<std::pmr::memory_resource*>(ud), n, size); },
        [](void* ptr, size_t size, void* ud) -> void* { return c_realloc(static_cast<std::pmr::memory_resource*>(ud), ptr, size); },
    };
}


// The reader and writer fibers of one connection, for either side.
class H2Connection {
protected:
    TlsStream& tls_;
    nghttp2_session* session_{};
    CountingResource mem_resource_;
    nghttp2_mem mem_;

    fibers::mutex mutex_;
    fibers::condition_variable cv_;
    bool kick_{true};
    bool reader_done_{false};
    std::optional<Error> reader_error_;

public:
    uint64_t writer_wakeups{};
    // Yield every YIELD_BUDGET bytes read or written.
    static constexpr std::size_t YIELD_BUDGET = 256 * 1024;
    static inline bool fair = true;
    std::chrono::milliseconds reader_delay{};

    explicit H2Connection(TlsStream& tls): tls_(tls), mem_(make_mem(&mem_resource_)) {}

    virtual ~H2Connection() {
        if (session_) {
            nghttp2_session_del(session_);
        }
    }

    const AllocCounters& nghttp2_allocs() const {return mem_resource_.counters;}

    // Wakes the writer: nghttp2 or TLS has output.
    void kick()
    {
        kick_ = true;
        cv_.notify_one();
    }

    // Runs the connection until both sides are done. `close_socket` ends the
    // socket so a reader blocked on it returns.
    Expected<void> run(const std::function<void()>& close_socket)
    {
        fibers::fiber reader([this]{
            auto r = reader_loop();
            if (!r && error_code(r.error()) != ErrorCode::END_OF_FILE) {
                reader_error_ = std::move(r.error());
            }
            reader_done_ = true;
            kick();
        });

        auto written = writer_loop();
        auto closed = tls_.shutdown();

        for (int c = 0; c < 500 && !reader_done_; c++) {
            engine().sleep_for(10ms);
        }
        close_socket();
        (void)reader.join();

        LOGOS_TRY_VOID(std::move(written));
        if (reader_error_) {
            return std::unexpected(std::move(*reader_error_));
        }
        (void)closed;   // the peer may have closed first
        return {};
    }

private:
    Expected<void> reader_loop()
    {
        std::vector<uint8_t> buffer(16 * 1024);
        if (reader_delay > 0ms) {
            engine().sleep_for(reader_delay);
        }
        std::size_t since_yield = 0;
        while (true)
        {
            LOGOS_TRY(std::size_t n, tls_.read(buffer.data(), buffer.size()));
            if (n == 0) {
                return {};
            }
            if (fair) {
                since_yield += n;
                if (since_yield >= YIELD_BUDGET) {
                    // The socket always had data: without this the reader
                    // never blocks and holds the thread.
                    since_yield = 0;
                    fibers::this_fiber::yield();
                }
            }

            nghttp2_ssize rv;
            {
                NoSwitchScope scope("nghttp2_session_mem_recv2");
                rv = nghttp2_session_mem_recv2(session_, buffer.data(), n);
            }
            if (rv < 0) {
                return h2_error(static_cast<int>(rv), "mem_recv2");
            }
            kick();

            if (!nghttp2_session_want_read(session_) && !nghttp2_session_want_write(session_)) {
                return {};
            }
        }
    }

    Expected<void> writer_loop()
    {
        std::size_t since_yield = 0;
        while (true)
        {
            {
                std::unique_lock<fibers::mutex> lock(mutex_);
                cv_.wait(lock, [this]{ return kick_ || reader_done_; });
                kick_ = false;
            }
            writer_wakeups++;

            while (true)
            {
                const uint8_t* data{};
                nghttp2_ssize n;
                {
                    NoSwitchScope scope("nghttp2_session_mem_send2");
                    n = nghttp2_session_mem_send2(session_, &data);
                }
                if (n < 0) {
                    return h2_error(static_cast<int>(n), "mem_send2");
                }
                if (n == 0) {
                    break;
                }
                // `data` stays valid until the next mem_send2 call, also if
                // the write suspends and other fibers submit frames.
                LOGOS_TRY_VOID(tls_.write(data, static_cast<std::size_t>(n)));
                if (fair) {
                    since_yield += static_cast<std::size_t>(n);
                    if (since_yield >= YIELD_BUDGET) {
                        since_yield = 0;
                        fibers::this_fiber::yield();
                    }
                }
            }
            if (tls_.pending_output() > 0) {
                LOGOS_TRY_VOID(tls_.flush());
            }

            if (reader_done_ || (!nghttp2_session_want_read(session_) && !nghttp2_session_want_write(session_))) {
                return {};
            }
        }
    }
};


// ---------------------------------------------------------------- server

class H2Server final: public H2Connection {
public:
    struct Stream {
        int32_t id;
        std::string method;
        std::string path;
        bool headers_done{false};
        bool request_done{false};
        bool closed{false};

        std::string pending;            // received, not yet consumed by the handler
        std::size_t max_pending{};
        std::size_t received{};

        std::string response;
        std::size_t response_offset{};
        bool response_done{false};
        bool deferred{false};
        std::size_t generate{};         // a response made in the read callback, this many bytes

        fibers::condition_variable cv;
    };

private:
    std::map<int32_t, std::shared_ptr<Stream>> streams_;
    int handlers_{0};
    fibers::condition_variable handlers_cv_;
    fibers::mutex handlers_mutex_;

public:
    std::size_t max_concurrent{};
    std::size_t slow_max_pending{};
    std::size_t slow_received{};
    std::size_t responses{};

    explicit H2Server(TlsStream& tls): H2Connection(tls) {}

    Expected<void> init()
    {
        nghttp2_session_callbacks* cbs;
        nghttp2_session_callbacks_new(&cbs);
        nghttp2_session_callbacks_set_on_begin_headers_callback(cbs, on_begin_headers);
        nghttp2_session_callbacks_set_on_header_callback(cbs, on_header);
        nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, on_frame_recv);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, on_data_chunk_recv);
        nghttp2_session_callbacks_set_on_stream_close_callback(cbs, on_stream_close);

        nghttp2_option* opt;
        nghttp2_option_new(&opt);
        // The handler's pace drives the peer's window (check d).
        nghttp2_option_set_no_auto_window_update(opt, 1);

        int rv = nghttp2_session_server_new3(&session_, cbs, this, opt, &mem_);
        nghttp2_option_del(opt);
        nghttp2_session_callbacks_del(cbs);
        if (rv != 0) {
            return h2_error(rv, "session_server_new3");
        }

        nghttp2_settings_entry iv[] = {
            {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 100},
            {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, SERVER_WINDOW},
        };
        rv = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, iv, 2);
        if (rv != 0) {
            return h2_error(rv, "submit_settings");
        }
        return {};
    }

    void wait_handlers()
    {
        std::unique_lock<fibers::mutex> lock(handlers_mutex_);
        handlers_cv_.wait(lock, [this]{ return handlers_ == 0; });
    }

private:
    static H2Server* self(void* ud) {return static_cast<H2Server*>(ud);}

    static int on_begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* ud)
    {
        if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
            return 0;
        }
        H2Server* s = self(ud);
        auto stream = std::make_shared<Stream>();
        stream->id = frame->hd.stream_id;
        s->streams_[stream->id] = stream;
        s->max_concurrent = std::max(s->max_concurrent, s->streams_.size());

        // Posted, not dispatched: a callback must not switch fibers.
        s->handlers_++;
        fibers::fiber([s, stream]{
            s->handle(stream);
            if (--s->handlers_ == 0) {
                s->handlers_cv_.notify_all();
            }
        }).detach();
        return 0;
    }

    static int on_header(nghttp2_session*, const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
                         const uint8_t* value, size_t valuelen, uint8_t, void* ud)
    {
        auto it = self(ud)->streams_.find(frame->hd.stream_id);
        if (it == self(ud)->streams_.end()) {
            return 0;
        }
        std::string_view n(reinterpret_cast<const char*>(name), namelen);
        std::string v(reinterpret_cast<const char*>(value), valuelen);
        if (n == ":method") {
            it->second->method = v;
        }
        else if (n == ":path") {
            it->second->path = v;
        }
        return 0;
    }

    static int on_frame_recv(nghttp2_session*, const nghttp2_frame* frame, void* ud)
    {
        auto it = self(ud)->streams_.find(frame->hd.stream_id);
        if (it == self(ud)->streams_.end()) {
            return 0;
        }
        Stream& st = *it->second;
        if (frame->hd.type == NGHTTP2_HEADERS) {
            st.headers_done = true;
        }
        if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) && (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
            st.request_done = true;
        }
        st.cv.notify_all();
        return 0;
    }

    static int on_data_chunk_recv(nghttp2_session* session, uint8_t, int32_t stream_id, const uint8_t* data, size_t len, void* ud)
    {
        auto it = self(ud)->streams_.find(stream_id);
        if (it == self(ud)->streams_.end()) {
            nghttp2_session_consume_connection(session, len);
            return 0;
        }
        Stream& st = *it->second;
        st.pending.append(reinterpret_cast<const char*>(data), len);
        st.received += len;
        st.max_pending = std::max(st.max_pending, st.pending.size());
        st.cv.notify_all();
        return 0;
    }

    static int on_stream_close(nghttp2_session*, int32_t stream_id, uint32_t, void* ud)
    {
        H2Server* s = self(ud);
        auto it = s->streams_.find(stream_id);
        if (it != s->streams_.end()) {
            it->second->closed = true;
            it->second->cv.notify_all();
            s->streams_.erase(it);
        }
        return 0;
    }

    static nghttp2_ssize read_response(nghttp2_session*, int32_t, uint8_t* buf, size_t length,
                                       uint32_t* data_flags, nghttp2_data_source* source, void*)
    {
        Stream& st = *static_cast<Stream*>(source->ptr);
        if (st.generate)
        {
            std::size_t n = std::min(length, st.generate - st.response_offset);
            for (std::size_t c = 0; c < n; c++) {
                buf[c] = pattern(st.response_offset + c);
            }
            st.response_offset += n;
            if (st.response_offset == st.generate) {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            }
            return static_cast<nghttp2_ssize>(n);
        }
        std::size_t n = std::min(length, st.response.size() - st.response_offset);
        std::memcpy(buf, st.response.data() + st.response_offset, n);
        st.response_offset += n;
        if (st.response_done && st.response_offset == st.response.size()) {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            return static_cast<nghttp2_ssize>(n);
        }
        if (n == 0) {
            st.deferred = true;
            return NGHTTP2_ERR_DEFERRED;
        }
        return static_cast<nghttp2_ssize>(n);
    }

    // Takes what the stream received, telling nghttp2 it is consumed, which
    // opens the peer's window.
    std::string take_body(Stream& st, std::size_t limit)
    {
        std::string part = st.pending.substr(0, limit);
        st.pending.erase(0, part.size());
        if (!part.empty()) {
            nghttp2_session_consume(session_, st.id, part.size());
            kick();
        }
        return part;
    }

    void submit(const std::shared_ptr<Stream>& stream)
    {
        if (stream->closed) {
            return;
        }
        std::string status = "200";
        std::string status_name = ":status";
        std::vector<nghttp2_nv> nva{make_nv(status_name, status)};
        nghttp2_data_provider2 prd;
        prd.source.ptr = stream.get();
        prd.read_callback = read_response;
        nghttp2_submit_response2(session_, stream->id, nva.data(), nva.size(), &prd);
        responses++;
        kick();
    }

    void resume(Stream& st)
    {
        if (st.deferred && !st.closed) {
            st.deferred = false;
            nghttp2_session_resume_data(session_, st.id);
            kick();
        }
    }

    void handle(std::shared_ptr<Stream> stream)
    {
        Stream& st = *stream;
        fibers::mutex m;
        std::unique_lock<fibers::mutex> lock(m);
        st.cv.wait(lock, [&]{ return st.headers_done || st.closed; });
        if (st.closed) {
            return;
        }

        if (st.path == "/hello") {
            st.cv.wait(lock, [&]{ return st.request_done || st.closed; });
            st.response = "hello over h2";
            st.response_done = true;
            submit(stream);
        }
        else if (st.path == "/echo" || st.path == "/slow-echo") {
            const bool slow = st.path == "/slow-echo";
            std::string body;
            while (true) {
                st.cv.wait(lock, [&]{ return !st.pending.empty() || st.request_done || st.closed; });
                if (st.closed) {
                    return;
                }
                body += take_body(st, slow ? 16 * 1024 : st.pending.size());
                if (st.request_done && st.pending.empty()) {
                    break;
                }
                if (slow) {
                    lock.unlock();
                    engine().sleep_for(1ms);
                    lock.lock();
                }
            }
            if (slow) {
                slow_max_pending = st.max_pending;
                slow_received = st.received;
            }
            st.response = std::move(body);
            st.response_done = true;
            submit(stream);
        }
        else if (st.path == "/stream") {
            st.cv.wait(lock, [&]{ return st.request_done || st.closed; });
            submit(stream);             // no data yet: the provider defers
            for (int c = 0; c < 4; c++) {
                lock.unlock();
                engine().sleep_for(5ms);
                lock.lock();
                st.response += fmt::format("chunk-{}\n", c);
                st.response_done = c == 3;
                resume(st);
            }
        }
        else if (st.path == "/big") {
            st.cv.wait(lock, [&]{ return st.request_done || st.closed; });
            // Made as nghttp2 asks for it: a 32 MiB loop in the handler would
            // hold the reactor thread for tens of milliseconds.
            st.generate = BIG_RESPONSE;
            st.response_done = true;
            submit(stream);
        }
        else {
            st.response = "not found";
            st.response_done = true;
            submit(stream);
        }
    }
};


// ---------------------------------------------------------------- client

class H2Client final: public H2Connection {
public:
    struct Request {
        std::string method;
        std::string path;
        std::string body;
        std::size_t body_offset{};
        int32_t stream_id{};
        std::string status;
        std::string response;
        bool done{false};
        uint32_t error_code{};
    };

    std::vector<Request> requests;
    std::size_t completed{};
    std::chrono::milliseconds slow_start{};

    explicit H2Client(TlsStream& tls): H2Connection(tls) {}

    Expected<void> init()
    {
        nghttp2_session_callbacks* cbs;
        nghttp2_session_callbacks_new(&cbs);
        nghttp2_session_callbacks_set_on_header_callback(cbs, on_header);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, on_data_chunk_recv);
        nghttp2_session_callbacks_set_on_stream_close_callback(cbs, on_stream_close);

        int rv = nghttp2_session_client_new3(&session_, cbs, this, nullptr, &mem_);
        nghttp2_session_callbacks_del(cbs);
        if (rv != 0) {
            return h2_error(rv, "session_client_new3");
        }

        nghttp2_settings_entry iv[] = {
            {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, CLIENT_WINDOW},
        };
        rv = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, iv, 1);
        if (rv != 0) {
            return h2_error(rv, "submit_settings");
        }
        rv = nghttp2_session_set_local_window_size(session_, NGHTTP2_FLAG_NONE, 0, CLIENT_WINDOW);
        if (rv != 0) {
            return h2_error(rv, "set_local_window_size");
        }
        return {};
    }

    Expected<void> submit_all(const std::string& authority)
    {
        std::string m = ":method", p = ":path", s = ":scheme", a = ":authority", https = "https";
        for (Request& r: requests)
        {
            std::vector<nghttp2_nv> nva{make_nv(m, r.method), make_nv(p, r.path), make_nv(s, https), make_nv(a, authority)};
            nghttp2_data_provider2 prd;
            prd.source.ptr = &r;
            prd.read_callback = read_body;
            bool has_body = r.method == "POST" && !r.body.empty();
            int32_t id = nghttp2_submit_request2(session_, nullptr, nva.data(), nva.size(), has_body ? &prd : nullptr, &r);
            if (id < 0) {
                return h2_error(id, "submit_request2");
            }
            r.stream_id = id;
        }
        kick();
        return {};
    }

private:
    static H2Client* self(void* ud) {return static_cast<H2Client*>(ud);}

    static Request* request_of(nghttp2_session* session, int32_t stream_id) {
        return static_cast<Request*>(nghttp2_session_get_stream_user_data(session, stream_id));
    }

    static nghttp2_ssize read_body(nghttp2_session*, int32_t, uint8_t* buf, size_t length,
                                   uint32_t* data_flags, nghttp2_data_source* source, void*)
    {
        Request& r = *static_cast<Request*>(source->ptr);
        std::size_t n = std::min(length, r.body.size() - r.body_offset);
        std::memcpy(buf, r.body.data() + r.body_offset, n);
        r.body_offset += n;
        if (r.body_offset == r.body.size()) {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        }
        return static_cast<nghttp2_ssize>(n);
    }

    static int on_header(nghttp2_session* session, const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
                         const uint8_t* value, size_t valuelen, uint8_t, void*)
    {
        Request* r = request_of(session, frame->hd.stream_id);
        if (r && std::string_view(reinterpret_cast<const char*>(name), namelen) == ":status") {
            r->status.assign(reinterpret_cast<const char*>(value), valuelen);
        }
        return 0;
    }

    static int on_data_chunk_recv(nghttp2_session* session, uint8_t, int32_t stream_id, const uint8_t* data, size_t len, void*)
    {
        if (Request* r = request_of(session, stream_id)) {
            r->response.append(reinterpret_cast<const char*>(data), len);
        }
        return 0;
    }

    static int on_stream_close(nghttp2_session* session, int32_t stream_id, uint32_t error_code, void* ud)
    {
        H2Client* c = self(ud);
        if (Request* r = request_of(session, stream_id)) {
            r->done = true;
            r->error_code = error_code;
            if (++c->completed == c->requests.size()) {
                nghttp2_session_terminate_session(session, NGHTTP2_NO_ERROR);
                c->kick();
            }
        }
        return 0;
    }
};


int spike_main()
{
    ShutdownOnScopeExit shutdown;
    set_reactor_thread(std::this_thread::get_id());

    // Before this, on the same thread, OpenSSL initialized itself in main().
    const uint64_t openssl_init_allocs = openssl_allocs().elsewhere.load();

    CertAndKey cert = check_ok(make_self_signed("localhost"), "self-signed certificate");
    TlsContext server_ctx = check_ok(TlsContext::server(cert, {"h2"}), "server TLS context");
    TlsContext client_ctx = check_ok(TlsContext::client(cert.cert.get(), {"h2"}), "client TLS context");

    ServerSocket listener = check_ok(ServerSocket::create(IPAddress(127, 0, 0, 1), 0), "server socket");
    check_ok(listener.listen(), "listen");
    uint16_t port = listener.port();

    Watchdog watchdog;
    auto t0 = std::chrono::steady_clock::now();

    // Static: OpenSSL frees some blocks allocated during a connection's SSL
    // calls only at OPENSSL_cleanup() (they went into shared tables), and the
    // free is charged back to these counters.
    static AllocCounters server_ssl_allocs;
    static AllocCounters client_ssl_allocs;

    std::size_t server_max_concurrent{}, slow_max_pending{}, slow_received{};
    std::chrono::steady_clock::duration server_longest_flush{};
    std::string server_alpn;
    std::string server_nghttp2;
    uint64_t server_nghttp2_foreign{};
    uint64_t server_nghttp2_allocs{};

    fibers::fiber server_fiber([&]() -> Expected<void> {
        LOGOS_TRY(auto data, listener.accept());
        LOGOS_TRY(auto conn, ServerSocketConnection::create(std::move(data)));
        LOGOS_TRY(auto tls, TlsStream::create(server_ctx, true, conn.input(), conn.output(), "", &server_ssl_allocs, "server"));
        MEMORIA_TRY_VOID_CONTEXT(tls->handshake(), "server handshake");
        server_alpn = tls->alpn();

        H2Server server(*tls);
        LOGOS_TRY_VOID(server.init());
        auto ran = server.run([&]{ (void)conn.close(); });
        server.wait_handlers();

        server_max_concurrent = server.max_concurrent;
        slow_max_pending = server.slow_max_pending;
        slow_received = server.slow_received;
        server_longest_flush = tls->stats().longest_flush;
        server_nghttp2 = server.nghttp2_allocs().summary();
        server_nghttp2_foreign = server.nghttp2_allocs().foreign_thread.load();
        server_nghttp2_allocs = server.nghttp2_allocs().allocs.load();
        (void)conn.close();
        return ran;
    });

    ClientSocket socket = check_ok(ClientSocket::create(IPAddress(127, 0, 0, 1), port), "connect");
    auto tls = check_ok(TlsStream::create(client_ctx, false, socket.input(), socket.output(), "localhost", &client_ssl_allocs, "client"), "client TLS stream");
    auto hs0 = std::chrono::steady_clock::now();
    check_ok(tls->handshake(), "client handshake");
    auto hs_time = std::chrono::steady_clock::now() - hs0;
    check(tls->alpn() == "h2", "ALPN selected h2 (client side)");

    H2Client client(*tls);
    check_ok(client.init(), "client session");
    client.requests = {
        {.method = "GET",  .path = "/hello"},
        {.method = "POST", .path = "/echo", .body = make_body(ECHO_BODY, 11)},
        {.method = "POST", .path = "/slow-echo", .body = make_body(SLOW_BODY, 5)},
        {.method = "GET",  .path = "/stream"},
        {.method = "GET",  .path = "/big"},
        {.method = "POST", .path = "/echo"},
    };
    client.requests[4].response.reserve(BIG_RESPONSE);
    check_ok(client.submit_all(fmt::format("localhost:{}", port)), "submit requests");

    // The client's reader starts late, so the server's 32 MiB fill the TCP
    // buffers and its writer blocks (check d).
    client.reader_delay = 300ms;

    auto ran = client.run([&]{ (void)socket.close(); });
    check_ok(std::move(ran), "client connection");
    auto server_ran = server_fiber.join();
    check_ok(std::move(server_ran), "server connection");

    auto elapsed = std::chrono::steady_clock::now() - t0;
    watchdog.stop();

    // Responses.
    auto& rq = client.requests;
    check(client.completed == rq.size(), fmt::format("all {} streams completed", rq.size()));
    check(rq[0].status == "200" && rq[0].response == "hello over h2", "GET /hello");
    check(rq[1].response == rq[1].body, fmt::format("POST /echo, {} bytes", ECHO_BODY));
    check(rq[2].response == rq[2].body, fmt::format("POST /slow-echo, {} bytes", SLOW_BODY));
    check(rq[3].response == "chunk-0\nchunk-1\nchunk-2\nchunk-3\n", "GET /stream: 4 deferred chunks");
    bool big_ok = rq[4].response.size() == BIG_RESPONSE;
    for (std::size_t c = 0; big_ok && c < BIG_RESPONSE; c += 4093) {
        big_ok = static_cast<uint8_t>(rq[4].response[c]) == pattern(c);
    }
    check(big_ok, fmt::format("GET /big, {} bytes", BIG_RESPONSE));
    check(rq[5].status == "200" && rq[5].response.empty(), "POST /echo with an empty body");
    check(server_alpn == "h2", "ALPN selected h2 (server side)");
    check(server_max_concurrent >= 4, fmt::format("streams open at once on the server: {}", server_max_concurrent));

    // (a)
    timing_check(watchdog.max_late_on_cpu() < WATCHDOG_LIMIT,
          fmt::format("(a) reactor thread not held over {} ms: {}",
                      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), watchdog.summary()));

    // (b)
    const OpenSslAllocs& ossl = openssl_allocs();
    check(server_nghttp2_allocs > 0 && server_nghttp2_foreign == 0, "(b) server nghttp2 allocations through nghttp2_mem, all on the connection's thread");
    report("server nghttp2: " + server_nghttp2);
    report("client nghttp2: " + client.nghttp2_allocs().summary());
    check(client.nghttp2_allocs().foreign_thread == 0, "(b) client nghttp2 allocations on the connection's thread");
    check(ossl.elsewhere == openssl_init_allocs, fmt::format("(b) OpenSSL allocations: {} on the reactor thread, {} on other threads (initialization in main(): {})",
                                           ossl.on_reactor_thread.load(), ossl.elsewhere.load() - openssl_init_allocs, openssl_init_allocs));
    check(server_ssl_allocs.allocs > 0 && client_ssl_allocs.allocs > 0, "(b) OpenSSL allocations charged to their connection during SSL calls");
    report("server OpenSSL (charged): " + server_ssl_allocs.summary());
    report("client OpenSSL (charged): " + client_ssl_allocs.summary());
    report("OpenSSL process total:    " + ossl.total.summary());

    // (d)
    check(slow_received == SLOW_BODY && slow_max_pending <= static_cast<std::size_t>(SERVER_WINDOW),
          fmt::format("(d) flow control: the slow handler held at most {} unconsumed bytes, window {}", slow_max_pending, SERVER_WINDOW));
    check(server_longest_flush > 0ms,
          fmt::format("(d) TCP back-pressure: the server's longest flush took {} us (its writer fiber blocked)",
                      std::chrono::duration_cast<std::chrono::microseconds>(server_longest_flush).count()));
    report("longest library calls: " + longest_calls());
    report(fmt::format("client writer wakeups: {}", client.writer_wakeups));
    report(fmt::format("handshake: {} us", std::chrono::duration_cast<std::chrono::microseconds>(hs_time).count()));
    report(fmt::format("total: {} ms for {} bytes of responses",
                       std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                       BIG_RESPONSE + SLOW_BODY + ECHO_BODY));

    check_ok(listener.close(), "close listener");
    std::printf("%s\n", failures() == 0 ? "PASSED" : "FAILED");
    return failures() == 0 ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    // Process-wide, before OpenSSL allocates anything; and OpenSSL's
    // initialization (it reads openssl.cnf) happens here, not on the
    // reactor thread.
    if (!install_openssl_alloc_hooks()) {
        std::printf("FAIL CRYPTO_set_mem_functions was refused\n");
        return 1;
    }
    OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG, nullptr);

    return Application::run(argc, argv, [] {
        return spike_main();
    });
}
