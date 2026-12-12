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

// The HTTP/2 client: the server's structure mirrored (a reader and a writer
// fiber over nghttp2, callbacks that only record and notify, windows that
// open as the caller reads), with the streams owned by the callers.

#include <memoria/http/h2_client.hpp>

#include "h2_common.hpp"
#include "out_queue.hpp"

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>

namespace memoria::http {

namespace {

constexpr std::size_t READ_BUFFER = 16 * 1024;
constexpr std::size_t WRITE_GATHER = 16 * 1024;

uint64_t switches() noexcept {
    return fibers::Scheduler::current().stats().switches;
}

}

struct Http2Stream::State {
    // The client: a stream may outlive it (M-R20, M-R7's open item: a raw
    // pointer, a use-after-free in read(), write() or response() after the
    // client was destroyed). Each operation holds it while it runs.
    std::weak_ptr<Http2Client::Impl> c;
    int32_t id{-1};
    bool open{true};

    // The request body.
    OutQueue out;
    bool out_eof{false};
    bool deferred{false};
    Headers out_trailers;

    // The response.
    bool head_done{false};
    bool in_trailers{false};
    std::size_t head_bytes{0};      // of the head, then of the trailers
    bool head_too_large{false};
    ClientResponse head;
    std::string in_pending;
    std::string in_current;
    bool remote_closed{false};
    bool reset{false};
    uint32_t reset_code{0};
    std::string reason;

    fibers::condition_variable cv;

    std::size_t out_size() const noexcept {return out.size();}
};

struct Http2Client::Impl {
    Http2ClientConfig config;
    std::unique_ptr<Stream> stream;
    TlsStream* tls{};
    std::string authority;
    std::string scheme;

    H2Memory memory;
    nghttp2_session* session{};
    std::unique_ptr<uint8_t[]> buffer;

    fibers::mutex mutex;
    fibers::condition_variable writer_cv;
    fibers::condition_variable closed_cv;
    bool kick_{false};
    bool reader_done{false};
    bool writer_done{false};
    bool aborted{false};
    bool closing{false};
    std::optional<Error> failure;

    bool goaway{false};
    uint32_t goaway_error{0};
    int32_t goaway_last{0};

    std::unordered_map<int32_t, std::shared_ptr<Http2Stream::State>> streams;
    fibers::fiber reader;
    fibers::fiber writer;

    std::size_t budget_bytes{0};
    uint64_t budget_switches{0};

    ~Impl() noexcept
    {
        if (session) {
            nghttp2_session_del(session);
        }
    }

    void kick() noexcept {
        kick_ = true;
        writer_cv.notify_one();
    }

    void account(std::size_t bytes)
    {
        if (!config.yield_after_bytes) {
            return;
        }
        if (switches() != budget_switches) {
            budget_bytes = 0;
        }
        budget_bytes += bytes;
        if (budget_bytes >= config.yield_after_bytes) {
            budget_bytes = 0;
            fibers::this_fiber::yield();
        }
        budget_switches = switches();
    }

    Unexpected closed_error(const Http2Stream::State& s) const {
        return make_error(s.head_too_large ? ErrorCode::OUT_OF_SPACE : ErrorCode::CLOSED,
                          "HTTP/2 stream {} to {}: {}", s.id, stream->peer(), s.reason);
    }

    Http2Stream::State* state_of(int32_t id) noexcept {
        return static_cast<Http2Stream::State*>(nghttp2_session_get_stream_user_data(session, id));
    }

    void close_all(std::string_view reason) noexcept
    {
        for (auto& [id, s]: streams) {
            if (!s->reset && !(s->remote_closed && s->out_eof && s->out_size() == 0)) {
                s->reset = true;
                s->reason = reason;
            }
            s->open = false;
            s->cv.notify_all();
        }
        streams.clear();
    }

    void abort() noexcept
    {
        if (aborted) {
            return;
        }
        aborted = true;
        stream->abort();
        writer_cv.notify_one();
        close_all("the connection closed");
    }

    Expected<void> init();
    Expected<void> reader_loop();
    Expected<void> writer_loop();

    static Impl& self(void* ud) noexcept {return *static_cast<Impl*>(ud);}

    static int on_begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* ud)
    {
        Impl& c = self(ud);
        if (frame->hd.type == NGHTTP2_HEADERS) {
            if (Http2Stream::State* s = c.state_of(frame->hd.stream_id)) {
                if (s->head_done) {
                    s->in_trailers = true;
                    s->head_bytes = 0;
                }
            }
        }
        return 0;
    }

    static int on_header(nghttp2_session*, const nghttp2_frame* frame, const uint8_t* name, std::size_t namelen,
                         const uint8_t* value, std::size_t valuelen, uint8_t, void* ud)
    {
        Impl& c = self(ud);
        Http2Stream::State* s = c.state_of(frame->hd.stream_id);
        if (!s || frame->hd.type != NGHTTP2_HEADERS) {
            return 0;
        }
        std::string_view n = as_view(name, namelen);
        std::string_view v = as_view(value, valuelen);
        s->head_bytes += n.size() + v.size() + 32;
        if (s->head_bytes > c.config.max_head_bytes) {
            // The stream is reset (M-R7).
            s->head_too_large = true;
            if (!s->reset) {
                s->reset = true;
                s->reason = fmt::format("the response's head is larger than {} bytes", c.config.max_head_bytes);
            }
            return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        }
        if (s->in_trailers) {
            s->head.trailers.emplace_back(n, v);
        }
        else if (n == ":status") {
            int status = 0;
            for (char ch: v) {
                status = status * 10 + (ch - '0');
            }
            s->head.status = status;
        }
        else {
            s->head.headers.emplace_back(n, v);
        }
        return 0;
    }

    static int on_frame_recv(nghttp2_session*, const nghttp2_frame* frame, void* ud)
    {
        Impl& c = self(ud);
        switch (frame->hd.type)
        {
            case NGHTTP2_HEADERS:
                if (Http2Stream::State* s = c.state_of(frame->hd.stream_id))
                {
                    if (!s->head_done && !s->in_trailers)
                    {
                        if (s->head.status >= 200) {
                            s->head_done = true;
                        }
                        else {
                            // 1xx: the final head follows.
                            s->head = ClientResponse{};
                        }
                    }
                    if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
                        s->remote_closed = true;
                    }
                    s->cv.notify_all();
                }
                break;
            case NGHTTP2_DATA:
                if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
                    if (Http2Stream::State* s = c.state_of(frame->hd.stream_id)) {
                        s->remote_closed = true;
                        s->cv.notify_all();
                    }
                }
                break;
            case NGHTTP2_RST_STREAM:
                if (Http2Stream::State* s = c.state_of(frame->hd.stream_id)) {
                    s->reset_code = frame->rst_stream.error_code;
                }
                break;
            case NGHTTP2_GOAWAY:
                c.goaway = true;
                c.goaway_error = frame->goaway.error_code;
                c.goaway_last = frame->goaway.last_stream_id;
                break;
            default:
                break;
        }
        return 0;
    }

    static int on_data_chunk_recv(nghttp2_session* session, uint8_t, int32_t stream_id, const uint8_t* data,
                                  std::size_t len, void* ud)
    {
        Impl& c = self(ud);
        Http2Stream::State* s = c.state_of(stream_id);
        if (!s) {
            nghttp2_session_consume_connection(session, len);
            return 0;
        }
        s->in_pending.append(reinterpret_cast<const char*>(data), len);
        s->cv.notify_all();
        return 0;
    }

    static int on_stream_close(nghttp2_session* session, int32_t stream_id, uint32_t error_code, void* ud)
    {
        Impl& c = self(ud);
        auto it = c.streams.find(stream_id);
        if (it == c.streams.end()) {
            return 0;
        }
        Http2Stream::State& s = *it->second;
        s.open = false;
        if (error_code != NGHTTP2_NO_ERROR || !s.remote_closed) {
            if (!s.reset) {
                s.reset = true;
                s.reason = fmt::format("the stream was reset ({})", h2_error_name(error_code));
            }
            if (s.reset_code == 0) {
                s.reset_code = error_code;
            }
        }
        // The unread bytes go back to the connection window at the close:
        // read() returns only an open stream's (M-R7: a response that ended
        // before it was read kept its bytes from the window for good, and
        // the connection stalled).
        if (!s.in_pending.empty()) {
            nghttp2_session_consume_connection(session, s.in_pending.size());
        }
        s.deferred = false;
        s.cv.notify_all();
        c.streams.erase(it);
        return 0;
    }

    static nghttp2_ssize read_body(nghttp2_session* session, int32_t stream_id, uint8_t* buf, std::size_t length,
                                   uint32_t* data_flags, nghttp2_data_source* source, void*)
    {
        auto& s = *static_cast<Http2Stream::State*>(source->ptr);
        std::size_t n = s.out.take(buf, length);
        if (n > 0) {
            s.cv.notify_all();
        }
        if (s.out_eof && s.out_size() == 0)
        {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            if (!s.out_trailers.empty())
            {
                *data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
                std::vector<nghttp2_nv> nva;
                for (auto& [name, value]: s.out_trailers) {
                    nva.push_back(make_nv(name, value));
                }
                if (nghttp2_submit_trailer(session, stream_id, nva.data(), nva.size()) != 0) {
                    return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
                }
            }
            return static_cast<nghttp2_ssize>(n);
        }
        if (n == 0) {
            s.deferred = true;
            return NGHTTP2_ERR_DEFERRED;
        }
        return static_cast<nghttp2_ssize>(n);
    }

    void resume(Http2Stream::State& s) noexcept
    {
        if (s.deferred && s.id > 0) {
            s.deferred = false;
            nghttp2_session_resume_data(session, s.id);
        }
        kick();
    }
};

Expected<void> Http2Client::Impl::init()
{
    nghttp2_session_callbacks* callbacks;
    if (int rv = nghttp2_session_callbacks_new(&callbacks); rv != 0) {
        return nghttp2_failure(rv, "session_callbacks_new", stream->peer());
    }
    nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, on_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback(callbacks, on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, on_frame_recv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, on_data_chunk_recv);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, on_stream_close);

    nghttp2_option* option;
    nghttp2_option_new(&option);
    nghttp2_option_set_no_auto_window_update(option, 1);
    int rv = nghttp2_session_client_new3(&session, callbacks, this, option, &memory.mem);
    nghttp2_option_del(option);
    nghttp2_session_callbacks_del(callbacks);
    if (rv != 0) {
        session = nullptr;
        return nghttp2_failure(rv, "session_client_new3", stream->peer());
    }

    nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, std::min<uint32_t>(config.stream_window_bytes, 0x7FFFFFFF)},
    };
    rv = nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, settings, std::size(settings));
    if (rv != 0) {
        return nghttp2_failure(rv, "submit_settings", stream->peer());
    }
    uint32_t window = std::min<uint32_t>(config.connection_window_bytes, 0x7FFFFFFF);
    if (window > NGHTTP2_INITIAL_CONNECTION_WINDOW_SIZE) {
        rv = nghttp2_session_set_local_window_size(session, NGHTTP2_FLAG_NONE, 0, static_cast<int32_t>(window));
        if (rv != 0) {
            return nghttp2_failure(rv, "set_local_window_size", stream->peer());
        }
    }
    return {};
}

Expected<void> Http2Client::Impl::reader_loop()
{
    while (true)
    {
        auto n = stream->read(buffer.get(), READ_BUFFER);
        if (!n) {
            if (aborted || closing) {
                return {};
            }
            return std::unexpected(std::move(n.error()));
        }
        if (*n == 0) {
            return {};
        }
        if (!nghttp2_session_want_read(session)) {
            continue;
        }
        nghttp2_ssize rv;
        {
            NoSwitch guard("nghttp2_session_mem_recv2");
            rv = nghttp2_session_mem_recv2(session, buffer.get(), *n);
        }
        if (rv < 0) {
            nghttp2_session_terminate_session(session, NGHTTP2_PROTOCOL_ERROR);
            kick();
            return nghttp2_failure(static_cast<int>(rv), "mem_recv2", stream->peer());
        }
        kick();
        account(*n);
    }
}

Expected<void> Http2Client::Impl::writer_loop()
{
    std::string gather;
    gather.reserve(2 * WRITE_GATHER);
    while (true)
    {
        {
            std::unique_lock<fibers::mutex> lock(mutex);
            writer_cv.wait(lock, [this] { return kick_ || reader_done || aborted; });
            kick_ = false;
        }
        if (aborted) {
            return {};
        }
        while (true)
        {
            const uint8_t* data{};
            nghttp2_ssize n;
            {
                NoSwitch guard("nghttp2_session_mem_send2");
                n = nghttp2_session_mem_send2(session, &data);
            }
            if (n < 0) {
                return nghttp2_failure(static_cast<int>(n), "mem_send2", stream->peer());
            }
            if (n == 0) {
                break;
            }
            std::size_t size = static_cast<std::size_t>(n);
            if (gather.empty() && size >= WRITE_GATHER) {
                LOGOS_TRY_VOID(stream->write(data, size));
                account(size);
            }
            else {
                gather.append(reinterpret_cast<const char*>(data), size);
                if (gather.size() >= WRITE_GATHER) {
                    LOGOS_TRY_VOID(stream->write(gather));
                    account(gather.size());
                    gather.clear();
                }
            }
            if (aborted) {
                return {};
            }
        }
        if (!gather.empty()) {
            LOGOS_TRY_VOID(stream->write(gather));
            account(gather.size());
            gather.clear();
        }
        LOGOS_TRY_VOID(stream->flush());
        if (reader_done || (!nghttp2_session_want_read(session) && !nghttp2_session_want_write(session))) {
            return {};
        }
    }
}


// ---------------------------------------------------------------- Http2Client

Http2Client::Http2Client(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}

Http2Client::~Http2Client() noexcept
{
    Impl& c = *impl_;
    c.abort();
    if (c.writer.joinable()) {
        (void)c.writer.join();
    }
    if (c.reader.joinable()) {
        (void)c.reader.join();
    }
}

Expected<std::unique_ptr<Http2Client>> Http2Client::connect(const reactor::IPAddress& address, uint16_t port,
                                                            Http2ClientConfig config)
{
    LOGOS_TRY(auto tcp, TcpStream::connect(address, port));
    auto impl = std::make_unique<Impl>();
    std::string name = config.server_name.empty() ? address.to_string() : config.server_name;
    impl->authority = !config.authority.empty() ? config.authority
                    : !config.server_name.empty() ? config.server_name
                    : fmt::format("{}:{}", address, port);
    if (config.tls)
    {
        LOGOS_TRY(auto t, TlsStream::client(config.tls, std::move(tcp), name));
        LOGOS_TRY_VOID(t->handshake());
        if (t->alpn() != "h2") {
            return make_error(ErrorCode::UNSUPPORTED, "{}: ALPN selected '{}', not h2", t->peer(), t->alpn());
        }
        t->set_flush_on_read(false);
        impl->tls = t.get();
        impl->stream = std::move(t);
        impl->scheme = "https";
    }
    else {
        impl->stream = std::move(tcp);
        impl->scheme = "http";
    }
    impl->config = std::move(config);
    impl->buffer = std::make_unique<uint8_t[]>(READ_BUFFER);
    LOGOS_TRY_VOID(impl->init());
    impl->budget_switches = switches();

    Impl* c = impl.get();
    c->kick_ = true;        // the preface and SETTINGS
    c->writer = fibers::fiber(fibers::attributes{"http2 client writer"}, [c] {
        auto r = c->writer_loop();
        if (!r && !c->failure && !c->aborted) {
            c->failure = std::move(r.error());
        }
        c->writer_done = true;
        if (!r) {
            c->abort();
        }
    });
    c->reader = fibers::fiber(fibers::attributes{"http2 client reader"}, [c] {
        auto r = c->reader_loop();
        if (!r && !c->failure && !c->aborted) {
            c->failure = std::move(r.error());
        }
        c->reader_done = true;
        // The server ended its side: close ours, so its lingering close
        // ends at once.
        c->abort();
        c->closed_cv.notify_all();
    });
    return std::unique_ptr<Http2Client>(new Http2Client(std::move(impl)));
}

Expected<std::unique_ptr<Http2Stream>> Http2Client::open(const ClientRequest& request, bool end_stream)
{
    Impl& c = *impl_;
    LOGOS_TRY_VOID(check_client_request(request, false));
    if (c.reader_done || c.aborted || c.closing) {
        return make_error(ErrorCode::CLOSED, "HTTP/2 connection to {} is closed", c.stream->peer());
    }
    if (c.goaway) {
        return make_error(ErrorCode::CLOSED, "HTTP/2 connection to {}: the server sent GOAWAY ({})",
                          c.stream->peer(), h2_error_name(c.goaway_error));
    }
    std::vector<nghttp2_nv> nva;
    nva.reserve(request.headers.size() + 4);
    nva.push_back(make_nv(":method", request.method));
    nva.push_back(make_nv(":scheme", c.scheme));
    nva.push_back(make_nv(":authority", c.authority));
    nva.push_back(make_nv(":path", request.target));
    for (auto& [name, value]: request.headers) {
        nva.push_back(make_nv(name, value));
    }

    auto state = std::make_shared<Http2Stream::State>();
    state->c = impl_;
    state->out_eof = end_stream;
    nghttp2_data_provider2 provider{};
    provider.source.ptr = state.get();
    provider.read_callback = Impl::read_body;
    int32_t id = nghttp2_submit_request2(c.session, nullptr, nva.data(), nva.size(), end_stream ? nullptr : &provider, state.get());
    if (id < 0) {
        return nghttp2_failure(id, "submit_request2", c.stream->peer());
    }
    state->id = id;
    c.streams.emplace(id, state);
    c.kick();
    return std::unique_ptr<Http2Stream>(new Http2Stream(std::move(state)));
}

Expected<ClientResponse> Http2Client::request(const ClientRequest& request)
{
    bool has_body = !request.body.empty() || !request.trailers.empty();
    LOGOS_TRY(auto stream, open(request, !has_body));
    if (has_body)
    {
        std::size_t step = std::max<std::size_t>(request.chunk_bytes, 1);
        Expected<void> sent;
        for (std::size_t pos = 0; pos < request.body.size() && sent; pos += step) {
            sent = stream->write(std::string_view(request.body).substr(pos, step));
        }
        if (sent) {
            sent = stream->finish(request.trailers);
        }
        // A server may answer before it reads the whole body (and reset the
        // rest away): the answer counts.
        if (!sent && !has_error_code(sent.error(), ErrorCode::CLOSED)) {
            return std::unexpected(std::move(sent.error()));
        }
    }
    LOGOS_TRY(ClientResponse response, stream->response());
    while (true)
    {
        LOGOS_TRY(auto piece, stream->read());
        if (piece.empty()) {
            break;
        }
        if (response.body.size() + piece.size() > impl_->config.max_body_bytes) {
            return make_error(ErrorCode::OUT_OF_SPACE, "a response from {} is larger than {} bytes",
                              impl_->stream->peer(), impl_->config.max_body_bytes);
        }
        response.body.append(reinterpret_cast<const char*>(piece.data()), piece.size());
    }
    response.trailers = stream->trailers();
    response.version_minor = 0;
    return response;
}

Expected<ClientResponse> Http2Client::get(std::string target)
{
    ClientRequest r;
    r.target = std::move(target);
    return request(r);
}

bool Http2Client::goaway_received() const noexcept {return impl_->goaway;}
uint32_t Http2Client::goaway_error() const noexcept {return impl_->goaway_error;}
int32_t Http2Client::goaway_last_stream() const noexcept {return impl_->goaway_last;}
bool Http2Client::connection_closed() const noexcept {return impl_->reader_done;}

bool Http2Client::wait_closed(std::chrono::milliseconds timeout)
{
    Impl& c = *impl_;
    auto until = fibers::detail::deadline_after(timeout);
    std::unique_lock<fibers::mutex> lock(c.mutex);
    while (!c.reader_done && std::chrono::steady_clock::now() < until) {
        c.closed_cv.wait_until(lock, until);
    }
    return c.reader_done;
}

uint32_t Http2Client::peer_max_concurrent_streams() const noexcept {
    return nghttp2_session_get_remote_settings(impl_->session, NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
}

Expected<void> Http2Client::close()
{
    Impl& c = *impl_;
    if (c.aborted || c.closing) {
        return {};
    }
    c.closing = true;
    if (!c.reader_done) {
        nghttp2_session_terminate_session(c.session, NGHTTP2_NO_ERROR);
        c.kick();
    }
    if (c.writer.joinable()) {
        (void)c.writer.join();
    }
    auto shut = c.stream->shutdown();
    // The server closes after our GOAWAY; don't wait for long.
    (void)wait_closed(std::chrono::milliseconds(2000));
    c.abort();
    if (c.reader.joinable()) {
        (void)c.reader.join();
    }
    if (c.failure && !has_error_code(*c.failure, ErrorCode::END_OF_FILE)) {
        return std::unexpected(std::move(*c.failure));
    }
    return shut;
}

Stream& Http2Client::stream() noexcept {return *impl_->stream;}
TlsStream* Http2Client::tls() noexcept {return impl_->tls;}


// ---------------------------------------------------------------- Http2Stream

Http2Stream::Http2Stream(std::shared_ptr<State> state) noexcept: state_(std::move(state)) {}

Http2Stream::~Http2Stream() noexcept {
    auto c = state_->c.lock();
    if (c && state_->open && !c->aborted) {
        reset();
    }
}

namespace {

Unexpected client_gone(int32_t id) {
    return make_error(ErrorCode::CLOSED, "HTTP/2 stream {}: its client is destroyed", id);
}

}

int32_t Http2Stream::id() const noexcept {return state_->id;}

Expected<void> Http2Stream::write(std::string_view data)
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http2Client::Impl& c = *client;
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    if (s.out_eof) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Http2Stream::write(): the request body is finished");
    }
    s.out.append(data);
    return wrote();
}

Expected<void> Http2Stream::write_owned(OwnedBytes bytes)
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http2Client::Impl& c = *client;
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    if (s.out_eof) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Http2Stream::write_owned(): the request body is finished");
    }
    s.out.push(std::move(bytes));
    return wrote();
}

Expected<void> Http2Stream::wrote()
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http2Client::Impl& c = *client;
    c.resume(s);
    std::size_t limit = std::max<std::size_t>(c.config.stream_output_bytes, 1);
    std::unique_lock<fibers::mutex> lock(c.mutex);
    while (s.out_size() >= limit && !s.reset && s.open) {
        s.cv.wait(lock);
    }
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    return {};
}

Expected<void> Http2Stream::finish(const Headers& trailers)
{
    State& s = *state_;
    if (s.out_eof) {
        return {};
    }
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    if (s.reset || !s.open) {
        return client->closed_error(s);
    }
    s.out_trailers = trailers;
    s.out_eof = true;
    client->resume(s);
    return {};
}

Expected<ClientResponse> Http2Stream::response()
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    {
        std::unique_lock<fibers::mutex> lock(client->mutex);
        while (!s.head_done && !s.reset && s.open) {
            s.cv.wait(lock);
        }
    }
    if (!s.head_done) {
        return client->closed_error(s);
    }
    ClientResponse head;
    head.status = s.head.status;
    head.headers = s.head.headers;
    head.version_minor = 0;
    return head;
}

Expected<std::span<const uint8_t>> Http2Stream::read()
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http2Client::Impl& c = *client;
    s.in_current.clear();
    {
        std::unique_lock<fibers::mutex> lock(c.mutex);
        while (s.in_pending.empty() && !s.remote_closed && !s.reset && s.open) {
            s.cv.wait(lock);
        }
    }
    if (!s.in_pending.empty())
    {
        s.in_current.swap(s.in_pending);
        if (s.open && !c.aborted) {
            nghttp2_session_consume(c.session, s.id, s.in_current.size());
            c.kick();
        }
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.in_current.data()), s.in_current.size());
    }
    if (s.remote_closed) {
        return std::span<const uint8_t>{};
    }
    return c.closed_error(s);
}

const Headers& Http2Stream::trailers() const noexcept {return state_->head.trailers;}

void Http2Stream::reset(uint32_t code) noexcept
{
    State& s = *state_;
    if (!s.open || s.reset) {
        return;
    }
    s.reset = true;
    s.reset_code = code;
    s.reason = fmt::format("reset by this side ({})", h2_error_name(code));
    auto client = s.c.lock();
    if (client && !client->aborted) {
        nghttp2_submit_rst_stream(client->session, NGHTTP2_FLAG_NONE, s.id, code);
        client->kick();
    }
    s.cv.notify_all();
}

uint32_t Http2Stream::reset_code() const noexcept {return state_->reset_code;}
bool Http2Stream::closed() const noexcept {return !state_->open;}

}
