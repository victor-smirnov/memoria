# HTTP on the reactor

Status: 2026-11-27. Built: the TLS stream, HTTP/1.1 on llhttp, HTTP/2 on nghttp2, HTTP/3 on
ngtcp2 and nghttp3, and a server per CPU, in `runtimes/http` (sections "The server" and
"HTTP/3"). The evidence for the library choices is in `spikes/http` (programs run as tests,
label `spike`); the numbers come from runs on this machine, often while other builds loaded
it.

Memoria needs an HTTP/1.1, HTTP/2 and HTTP/3 server on its own reactor and fibers, then HRPC
over HTTP/2 and HTTP/3, and datascope's MCP over HTTP. The owner's rule: reuse a library if it
integrates well with our fibers and memory management; otherwise read it as an oracle of
completeness and write our own. This note records which libraries pass, with the evidence,
and describes the server built on them.

The candidates are Ubuntu 26.04 system packages, linked through pkg-config and optional in
the build: OpenSSL 3.5.5, nghttp2 1.68, ngtcp2 1.16 with libngtcp2_crypto_ossl (OpenSSL 3.5's
QUIC TLS API), nghttp3 1.12, llhttp 9.3. All five are installed here; the HTTP library needs
all of them.


## How the spikes check a library

Each spike runs a server and a client in one process on one reactor thread, so every fiber of
both sides shares the thread, the scheduler and OpenSSL's per-thread state.

- (a) Not blocking the reactor. A watchdog fiber sleeps 1 ms in a loop and records how late it
  wakes. The reactor polls epoll with a zero timeout, so its thread is on the CPU whenever the
  kernel does not preempt it; the thread's CPU time over a tick, less the 1 ms, is lateness the
  thread itself spent running, and that is what the checks bound: 10 ms, since blocking shows
  as tens of milliseconds and a parallel ctest run slows execution itself. Wall-clock lateness
  is reported too. Under strace, after the reactor starts, the thread makes only
  `epoll_pwait` (timeout 0), `io_getevents`, non-blocking `recvfrom`/`sendto` (4208
  `EAGAIN` in the HTTP/2 run) or `recvmmsg`/`sendmmsg`, `mmap`/`munmap` of fiber stacks, `brk`,
  `getpid` and writes to stdout: no file opens, no futex waits, no `getrandom`.
- (b) Allocations. Each library's allocator hook goes to a counting `std::pmr::memory_resource`
  per connection (where a per-CPU heap or an arena would go) that records allocations made on
  another thread. OpenSSL's hooks (`CRYPTO_set_mem_functions`) count per thread and charge a
  block to the connection whose SSL call made it.
- Library calls must not suspend the fiber: their callbacks run with the library's state half
  updated. `NoSwitchScope` and `SslCall` compare the scheduler's switch count before and after
  each call and terminate if it changed. They also record the longest call per name.


## Verdicts

### OpenSSL 3.5: integrates, through memory BIOs and a call guard

TLS over a reactor TCP stream (`spikes/http/common/tls.*`) keeps two memory BIOs per
connection. An SSL call reads and writes only the BIOs, so it never suspends; the socket I/O,
which blocks the fiber, happens between SSL calls. A reader that needs more bytes reads the
socket into the input BIO and calls again; a writer drains the output BIO to the socket.

- (a) Holds: the HTTP/2 run moves 34.7 MB with the longest SSL call at 0.5 to 1.2 ms (the
  handshake's P-256 signature on a loaded machine). OpenSSL reads `openssl.cnf` and the FIPS
  flag files at initialization; `OPENSSL_init_ssl()` runs in `main()` before the reactors
  start, and nothing reads a file afterwards.
- (b) Holds: 32280 OpenSSL allocations on the reactor thread, none on another thread after
  initialization (3128 were made in `main()`, the same thread before the reactor ran). Three
  consequences of how OpenSSL allocates:
  - `CRYPTO_set_mem_functions` is process-wide, and OpenSSL refuses it after its first
    allocation, so it is set first thing in `main()`, and one set of functions serves every
    thread. The functions find their target through a thread-local, like any per-CPU malloc.
    With the planned malloc replacement (docs/memory-design.md) OpenSSL's default `malloc`
    already lands on the CPU heap, so the hook is needed only for per-connection accounting.
  - Blocks allocated during a connection's SSL calls outlive the connection: OpenSSL frees some
    at `OPENSSL_cleanup()` (they went into shared tables), and the first version of the spike,
    whose per-connection counters lived on the stack, crashed in the exit-time free. OpenSSL's
    memory can come from the CPU heap, never from a connection's arena.
  - A memory BIO reallocates as it grows and shrinks: the HTTP/2 server made 14289 OpenSSL
    allocations for 33 MB out, about seven per 16 KiB record. The library's BIO over two fixed
    buffers removes those; what is left is libssl's own (section "TLS").
- (c) Holds with the guard, fails without it. OpenSSL's error queue is per thread, so every
  fiber of a reactor shares it. `tls_errors_spike` first shows the hazard with OpenSSL's real
  queue: a fiber that leaves its error in the queue across a fiber switch reads the other
  fiber's error, and the other finds its own gone. Then it runs two failing handshakes at once
  on one thread (four fibers, 11 switches, the handshakes overlapping in time): client A without
  a trust anchor gets `certificate verify failed`, server A the client's `unknown ca` alert,
  client B (offering only http/1.1 to an h2 server) the `no application protocol` alert, server
  B `no application protocol`; each connection has only its own error, and the queue is empty
  after every wrapped call. `SslCall` clears the queue before the call and takes it right after,
  before anything can switch, and charges allocations to the connection through a thread-local,
  which is exact for the same reason.
  A BIO whose read callback blocks the fiber on the socket would be simpler and is wrong: the
  fiber would suspend inside `SSL_read` with its errors in the shared queue.
- (e) Effort, ours regardless: the TLS stream (done in the spike, about 350 lines), a ring-buffer
  BIO, a TLS error code in the IO category, session tickets, certificate reload.

### nghttp2 1.68: integrates well

`nghttp2_session_mem_recv2` and `nghttp2_session_mem_send2` do no I/O; `nghttp2_mem` takes our
allocator; the library has no threads and no thread-locals. `h2_spike` runs six streams at once
(a 32 MiB response, a deferred streaming response, a 1 MiB body consumed slowly, a 100 KB echo,
empty bodies) between a server and a client on one thread.

- (a) Holds: watchdog lateness on the CPU at most 1.7 to 3.2 ms over about a second (34.7 MB of
  responses, a deliberate 300 ms stall of the client's reader); the longest
  `nghttp2_session_mem_recv2` 0.3 to 0.7 ms, `mem_send2` 0.2 to 0.3 ms.
- (b) Holds: the server session made 99 allocations (35 KB, peak 24 KB live) and the client 38,
  all through `nghttp2_mem`, all on the connection's thread.
- (d) Holds. With `nghttp2_option_set_no_auto_window_update`, the window opens only when the
  handler calls `nghttp2_session_consume`: the slow handler, taking 16 KiB per millisecond, held
  at most 47454 unconsumed bytes against a 65535 window, so the peer's sending follows the
  handler's pace. A response whose data is not ready returns `NGHTTP2_ERR_DEFERRED` and resumes
  with `nghttp2_session_resume_data`. TCP back-pressure blocks the writer fiber: with the
  client's reader stalled, the server's longest flush took 300 ms while the watchdog stayed
  under 3 ms. The pointer from `mem_send2` stays valid until the next `mem_send2`, so the writer
  may suspend on the socket while other fibers submit frames.
- (e) Effort: the connection loops (reader and writer fibers, about 150 lines in the spike), the
  stream-to-handler dispatch, the request/response API. HPACK, framing, flow control, priorities
  and the state machines are nghttp2's.

### ngtcp2 1.16 with libngtcp2_crypto_ossl: integrates well

ngtcp2 does no I/O and keeps no timers of its own: `ngtcp2_conn_read_pkt` takes a datagram,
`ngtcp2_conn_write_aggregate_pkt` fills a buffer with packets of one size for GSO, and
`ngtcp2_conn_get_expiry` says when to call `ngtcp2_conn_handle_expiry`. The expiry becomes a
fiber deadline: `UdpSocket::receive(datagrams, deadline)` on the client, a condition variable's
`wait_until` on the server; no timerfd is involved.

- (a) Holds after the fairness budget below: on-CPU lateness 0.2 to 1.7 ms while 32 MiB go
  through in 50 to 180 ms; the longest `ngtcp2_conn_read_pkt` 0.3 to 1.2 ms (the handshake),
  `ngtcp2_conn_write_aggregate_pkt` 0.3 to 1 ms.
- (b) Holds for ngtcp2 itself: the server connection made 206 allocations (274 KB, peak 249 KB)
  through `ngtcp2_mem`, the client 60, all on the connection's thread. libngtcp2_crypto_ossl
  allocates its context and its crypto buffers with plain `malloc` (read in its source,
  `crypto/ossl/ossl.c`), outside `ngtcp2_mem`; the malloc replacement covers them.
  `ngtcp2_crypto_ossl_init()` fetches the ciphers into globals once, in `main()`.
- OpenSSL inside ngtcp2: the crypto callbacks call `SSL_do_handshake` and `SSL_read` inside
  `ngtcp2_conn_read_pkt` and the write calls. Every ngtcp2 call therefore runs under `SslCall`,
  which also gives the TLS text of an `NGTCP2_ERR_CRYPTO`.
- UDP: the server sent 24075 packets in 571 GSO buffers (one `sendmmsg` each); the client's
  GRO socket received them as 571 coalesced datagrams in 101 `recvmmsg` calls; ECN marks
  arrived on all of them.
- (e) Effort: the connection-ID router and the per-connection fibers (about 400 lines in the
  spike, both sides), version negotiation, Retry and address validation tokens, the draining
  period, connection migration across CPUs (see the architecture). Loss recovery, congestion
  control, pacing, key updates and the packet formats are ngtcp2's.

### nghttp3 1.12: integrates well

`nghttp3_conn_read_stream2` and `nghttp3_conn_writev_stream` sit between ngtcp2's stream
callbacks and its write calls; `nghttp3_mem` takes our allocator (server 40 allocations, client
45, on the connection's thread). A data reader returns pointers that must stay valid until the
peer acknowledges them (`acked_stream_data`); the spike's 32 MiB response points into a static
pattern, a real server into body chunks it keeps until the acknowledgement. QPACK is
nghttp3's.

### llhttp 9.3: integrates well

The parser is a 96-byte struct the connection owns. The library imports no allocator and no
system call (`nm -D`: `abort`, `__fprintf_chk`, `stderr` only); callbacks get spans of the
caller's buffer. `h1_spike` covers keep-alive, pipelining, chunked requests and responses with
extensions and trailers, a request fed one byte at a time, a 4 MiB body, `Connection: close` and
HTTP/1.0. It is strict by default: Content-Length with Transfer-Encoding fails as
`HPE_INVALID_TRANSFER_ENCODING`, a bare LF after a chunk size as `HPE_CR_EXPECTED`; the server
answers 400 and closes.

- (a) Holds: four connections with 10000 pipelined requests each, 40000 requests in 40 ms,
  on-CPU lateness under 1.2 ms, the longest `llhttp_execute` 30 to 90 us. With a 4 MiB body the
  longest `llhttp_execute` is about 1 ms, which is the body string growing inside `on_body`.
- (e) Effort: HTTP/1.1 semantics on top of the parser's events (message framing rules on
  responses, `Expect: 100-continue`, HEAD, limits), the response writer.


## Findings for all protocols

**A fiber that never blocks holds the thread.** Scheduling is cooperative. A connection whose
socket always has data reads, parses and writes without ever reaching a wait, and the other
fibers of the CPU starve: the HTTP/2 run without a budget had the watchdog 25 to 46 ms late,
HTTP/3 2.4 to 5.5 ms on the CPU. A connection loop yields after a budget (256 KiB read or
written for HTTP/2, 64 KiB for HTTP/1.1 where every byte costs more, 64 QUIC packets, and in
the test clients too); with it the lateness stayed under 3 ms on a quiet machine. The budget belongs in the
server's connection loops; the reactor's sockets could also yield after a number of reads that
did not wait.

**Library callbacks must not suspend.** nghttp2, ngtcp2, nghttp3 and llhttp call back with
their state in the middle of an update, and OpenSSL's error queue would be shared. Callbacks
only record, queue and notify (posting a fiber or `notify_one()` does not switch); handlers run
in their own fibers. The spikes check it on every call.

**Application buffers inside callbacks.** A 32 MiB string grown by doubling in `on_data_chunk_recv`
or `recv_data` copies and faults tens of MiB inside one library call (7 to 8 ms in
`ngtcp2_conn_read_pkt` before the spike reserved the string). Bodies move as chunks, not as one
growing buffer.

**TCP_NODELAY.** The reactor's sockets did not set it. One write per HTTP/1.1 response met
Nagle's algorithm and the peer's delayed ACK: 2000 pipelined requests took 371 ms, and 2 ms once
the responses to one read went out in one write. Client sockets and accepted connections set it
now, and the server still writes once per batch.

**`ServerSocket::close()` did not wake a fiber blocked in `accept()`.** It does now (`accept()`
returns `ErrorCode::CLOSED`); the server's graceful stop relies on it.

**The reactor polls epoll with a zero timeout,** so an idle reactor uses a full CPU (strace: 7002
`epoll_pwait` calls with timeout 0 in about 1.5 s). It does not change the verdicts; a server
running all the time will want the long timeout path that `Reactor::event_loop` has commented
out.


## UDP

`UdpSocket` (`runtimes/reactor/include/memoria/reactor/udp_socket.hpp`) is ours, needed for QUIC
regardless of the libraries:

- `create(address, port, options)`, IPv4 or IPv6 by the address, `Expected` results, made by the
  error-holder constructor and `make_local_shared_init`;
- `receive(span<RecvDatagram>)` blocks the fiber until at least one datagram is there and fills
  as many as are ready, through `recvmmsg`; `receive(span, deadline)` returns 0 at the deadline;
  `try_receive` does not wait;
- `send(span<SendDatagram>)` sends in order through `sendmmsg`, blocking the fiber while the
  send buffer is full, and returns how many were sent; `send_all` loops;
- options: `SO_REUSEPORT`, `UDP_GRO` (a received datagram reports its segment size,
  `for_each_segment` cuts it), `UDP_SEGMENT` for GSO when the kernel has it (the socket cuts a
  buffer itself when it does not, when the option is off, or after an `EIO` from a device
  without checksum offload), ECN read and set per datagram on both families, buffer sizes,
  `IPV6_V6ONLY`, the batch size;
- readers and writers wait in separate FIFO queues of the scheduler; a timed wait leaves its
  queue when the deadline passes; `close()` wakes every waiter, which then returns 0.

Its tests are in tests-rr (`udp_socket_test.cpp`, always built). Not done: `IP_PKTINFO` (the
local address of a datagram on a socket bound to a wildcard, which QUIC needs on a multihomed
server), `IP_RECVERR` (ICMP errors, path MTU), `SO_TXTIME` pacing.


## The server (`runtimes/http`)

The library is `runtimes/http` (CMake target `HttpLib`, namespace `memoria::http`), beside
`runtimes/fibers` and `runtimes/reactor`. It sits in `runtimes` because it is a runtime facility
built on the reactor's sockets and fibers, as the reactor is built on the fibers; HRPC's
HTTP/2 and HTTP/3 transports will depend on it from `runtimes/reactor/hrpc`, and nothing in core,
the containers or the stores should. It is built with `-fno-exceptions`, returns `Expected`
everywhere, and is built only when pkg-config finds OpenSSL 3.5, llhttp, nghttp2, ngtcp2 (with
crypto_ossl) and nghttp3. It is built on `runtimes/quic` (CMake target `QuicLib`, namespace
`memoria::quic`, docs/hrpc-quic.md, "Refactor"), which has the QUIC layer under HTTP/3 and the TLS
core (OpenSSL's initialization, `SslCall`, `TlsContext`); `memoria/http/tls.hpp` names those in
`memoria::http` too.

| Header | What it has |
|---|---|
| `stream.hpp` | `Stream`, the byte stream of one connection; `TcpStream` over a reactor socket |
| `tls.hpp` | `TlsStream`; and QuicLib's `init_tls()`, `SslCall`, `TlsContext` |
| `message.hpp` | `Method`, `Request`, `Response`, `Headers`, `OwnedBytes` |
| `server.hpp` | `Routes`, `Handler`, `StreamHandler`, `SessionHandler`, `BodyReader`, `ResponseWriter`, `SessionStream`, `ServerConfig`, `SessionConfig`, `Server`, `ServerGroup` |
| `client.hpp` | `Client`, a small HTTP/1.1 client over TCP or TLS |
| `h2_client.hpp` | `Http2Client`, `Http2Stream`: HTTP/2 over TLS or h2c, many streams on one connection |
| `h3_client.hpp` | `Http3Client`, `Http3Stream`: HTTP/3 over QUIC, many streams on one connection |

The connections (`http/h1_connection.*`, `http/h2_connection.*`) and HTTP/3's application on a
QUIC connection (`http/h3_connection.*`) are private; `http/server_core.hpp` has what the server's
timer fiber and `stop()` see of a TCP connection (`Connection`). They reach QUIC connections
through the endpoint of the CPU (`QuicEndpoint::check_deadlines()`, `drain_connections()`,
`abort_connections()`), which tells the server when one ends (`QuicHost`).

```
Routes routes;
routes.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
    return Response::text(200, "hello\n");
});
routes.add_streaming(Method::POST, "/upload", [](Request&, BodyReader& body, ResponseWriter& out) -> Expected<void> {
    while (true) {
        LOGOS_TRY(auto piece, body.read());     // empty at the end
        if (piece.empty()) break;
        ...
    }
    LOGOS_TRY_VOID(out.start(200, {{"Content-Type", "text/plain"}}));   // no length: chunked
    LOGOS_TRY_VOID(out.write("done\n"));
    return out.finish();
});

ServerConfig config;                        // 127.0.0.1, a free port, plain TCP
config.tls = tls_context;                   // or TLS
LOGOS_TRY(auto group, ServerGroup::start(config, routes));     // a server on every CPU
...
LOGOS_TRY_VOID(group->stop());
```

A `Handler` gets the request with its whole body (at most the route's limit) and returns a
`Response`; a `StreamHandler` reads the body piece by piece and writes the response itself, with
a length or chunked, trailers included. An error before the response starts is a 500; after it
the connection is cut, since the client can't be told. Routes are exact path and method; HEAD
finds GET; a known path with another method gets 405 with `Allow`, an unknown one 404, unless
`Routes::fallback()` takes them. HTTP/1.1 handlers run in the connection's fiber, so a handler
that waits holds only its connection; HTTP/2 handlers run in a fiber of their stream.

### TLS

What the spike's findings became:

- The BIO is ours, over two fixed buffers of the stream (32 KiB in, 64 KiB out). The socket is
  read into the input buffer directly, OpenSSL reads records out of it, and writes records into
  the output buffer, which a flush sends to the socket. An empty input buffer is a "retry read"
  and a full output buffer a "retry write"; the stream does the socket I/O between SSL calls.
  Measured over 16 MiB (`tls_bulk_transfer_allocations`): the BIO allocates nothing; libssl
  still makes one 40-byte allocation per record read and three per record written, its WPACKET
  bookkeeping (the TLS 1.3 record header built as AEAD additional data among them), which no BIO
  can remove. The memory BIO of the spike made about seven per record.
- `SslCall` guards every SSL call: it clears the thread's error queue before, the caller takes
  the errors right after, and it terminates if the scheduler's switch count changed during the
  call. It charges the call's OpenSSL allocations to the stream through a thread-local.
  `tls_error_queue_interleaving` repeats the spike's check with the library: four failing
  handshakes of two connections on one thread, each with its own error, the queue empty after
  every call.
- One fiber may read while another writes (HTTP/2's reader and writer). While a flush waits on
  the socket, an SSL call of the other fiber may append to the output buffer but never moves
  its bytes. With one fiber doing both (HTTP/1.1), `read()` flushes what its SSL calls produced
  (tickets, key updates) before it blocks; HTTP/2's reader turns that off
  (`set_flush_on_read(false)`) and leaves it to the writer.
- Failures are `ErrorCode::TLS` (new, in the IO category) with OpenSSL's text and the
  verification result; a connection that ends without close_notify is `END_OF_FILE`; a closed
  peer on write is `CLOSED`. `shutdown()` sends close_notify, flushes and ends the TCP output.
- `TlsContext::server()` loads the chain and key from PEM files (and checks that they match),
  selects certificates by SNI (exact names before `*.` wildcards, the default otherwise),
  negotiates ALPN in the server's order (a client that offers none of its protocols gets
  no_application_protocol; one that offers no ALPN gets HTTP/1.1), refuses renegotiation, and
  turns OpenSSL's session cache off: the cache is shared by all threads under a lock, and TLS
  1.3 and 1.2 resumption work with stateless tickets without it. `TlsContext::client()` verifies
  the server's DNS name or IP address against the trust anchors it loads at once (a lookup
  directory would read files during handshakes). Contexts are made at startup: they read files,
  which blocks the thread.
- Init: `init_tls()` first thing in `main()`, before `Application::run()`. It installs the
  counting allocation hooks if asked (OpenSSL refuses them after its first allocation) and runs
  `OPENSSL_init_ssl()` with the configuration file, so nothing reads `openssl.cnf` once the
  reactors run. The hooks record allocations made off the reactor threads; none happen during
  a transfer.

### HTTP/1.1

A fiber per connection reads into a 16 KiB buffer and runs llhttp over it. llhttp is paused at
the end of the header fields (the server looks at the head before the body is parsed) and at the
end of each message, so the connection handles one request at a time and a pipelined request
waits unparsed in the buffer. After a pause llhttp must run once more even with no bytes left: a
request without a body completes only then. The parser's callbacks only record: the head into
the request's text buffer, the body into the request or, for a streaming handler, as spans of the
read buffer that `BodyReader::read()` hands out before the buffer is read into again. A check
around `llhttp_execute()` terminates if a callback switched fibers.

Answers collect in an output buffer and leave when a read would block or 64 KiB are pending; a
body piece of 16 KiB or more goes to the stream directly. The response head has `Date`, the
framing (`Content-Length` or `Transfer-Encoding: chunked`; until the close for HTTP/1.0) and
`Connection: close` or, for HTTP/1.0 keep-alive, `Connection: keep-alive`. A handler's
`Content-Length`, `Transfer-Encoding`, `Connection` and `Date` are dropped; a header with CR, LF
or NUL is a handler error (no response splitting). 1xx, 204 and 304 have no body; HEAD gets the
length without the body.

llhttp is strict (no lenient flag is set): Content-Length with Transfer-Encoding, duplicate
Content-Length, a bare LF, a space before a colon, obsolete line folding, bad chunk framing are
400 and close. The server adds what llhttp leaves:

- the protocol must be HTTP (llhttp also parses RTSP and ICE request lines) and the version
  1.0 or 1.1 (llhttp accepts `HTTP/2.0` and HTTP/0.9 lines): 400 or 505;
- exactly one `Host` in HTTP/1.1, at most one in HTTP/1.0: 400;
- `Transfer-Encoding` in an HTTP/1.0 request is faulty framing (RFC 9112, 6.1): 400;
- CONNECT: 501; an Upgrade is not taken, and the connection closes after the answer;
- `Expect: 100-continue` sends 100 when the handler first reads the body (a buffered handler's
  body is read at once); a body over the limit gets 413 instead of 100; other expectations 417;
- limits (`ServerLimits`): the target (8 KiB, 414), the head (32 KiB, 431), the fields (100,
  431), the body (1 MiB by default, per route otherwise; 413, before the body when
  Content-Length says so). A body the handler did not read is read and dropped up to 64 KiB;
  past that, or after an unanswered 100-continue, the connection closes.

Every rejection is answered (status, reason, llhttp's error name) and the connection closes.
Closing after the server's last answer ends its output (TLS close_notify, then FIN) and reads
and drops what the client still sends, for up to 2 s and 1 MiB, before it closes the socket: a
close with unread data in the receive buffer is a reset, and a reset can destroy the answer
before the client reads it.

Timeouts (`ServerTimeouts`): the head (10 s, from the connection or from a keep-alive request's
first byte, the TLS handshake included), the body (30 s between reads), an idle keep-alive
connection (60 s), a write the client does not take (30 s). This changes the plan above: the
reactor's socket reads take no deadline, so a timer fiber per server wakes every 100 ms
(`resolution`), walks the connections' deadlines and closes the sockets of the expired ones,
which wakes their fibers. No answer is sent, as nginx does for 408. A deadline is cleared while
a handler runs.

Fairness: a connection counts the bytes it read and wrote and the requests it answered since
it last waited (the scheduler's switch count tells: while a fiber runs, nothing else does), and
yields after 64 KiB or 32 requests (`yield_after_bytes`, `yield_after_requests`).
`server_fairness_budget` floods one connection with 40000 pipelined requests from another CPU:
with the budget the connection yielded 1321 times and a 1 ms watchdog on the server's CPU was
at most 22 us late; without it 9.9 ms.

Memory: a request's text, fields and body are `std::pmr` containers on `Request::resource()`, the
seam for the per-request arena of docs/memory-design.md ("Pools"). Today it is the default
resource and the connection reuses the request's buffers for the next request; the arena will
be a `monotonic_buffer_resource` over the CPU heap, released when the request ends. OpenSSL's
and llhttp's state stay out of arenas (see the OpenSSL verdict).

### A server per CPU

`Server` runs on one reactor CPU: a listening socket, an acceptor fiber, the timer fiber, a
fiber per connection, counters (`ServerStats`). `ServerGroup` starts one on each of the first N
CPUs on one port with `SO_REUSEPORT` (a new `ServerSocketOptions` of the reactor), each made and
stopped on its own CPU; the kernel spreads connections, 64 connections over four CPUs gave 18,
15, 21 and 10. A connection stays on the CPU that accepted it.

`stop(drain)` closes the listener (the acceptor wakes), closes idle keep-alive connections,
lets busy ones finish the current request with `Connection: close`, closes what is left after
`drain`, and returns when every connection fiber has finished. A group closes all its listeners
first, then the servers drain at once. A handler that never returns holds `stop()`: there is no
cancellation yet.

### Tests

`tests/http` (`http_tests NAME`, one CTest test per case, label `http`; `http.all_listed`
checks that the CMake list and the sources agree). Each test runs in its own process with the
reactor threads it asks for; the certificates (a CA, an unrelated CA, leaves for `localhost`
with `IP:127.0.0.1`, `a.test`, `b.test`) are made at start in a temporary directory, so no key is
committed. Timing checks warn unless `MEMORIA_SPIKE_STRICT_TIMING=1`, as in the spikes; the
other checks are functional.

- TLS: handshake, data, close_notify (DNS and IP verification); the end without close_notify;
  an untrusted CA; a wrong host name; ALPN mismatch; SNI (exact, wildcard, default); unusable
  certificate and key files; the error queue with interleaved failing handshakes; allocations
  per record, and a stream read and written by two fibers.
- HTTP/1.1: round trips and keep-alive, HEAD, 404, 405, 204; pipelining (3 requests in one
  write, 1000 in batches); a request one byte at a time; chunked bodies both ways with
  extensions and trailers; a 4 MiB body read in pieces; an 8 MiB response; unread bodies;
  100-continue; `Connection: close`, HTTP/1.0 with and without keep-alive; 23 malformed
  requests; the limits; the four timeouts; handler errors; the fallback route; all of it over
  TLS in part.
- Server: the fairness budget; `SO_REUSEPORT` over four CPUs; the graceful stop.

### Benchmark

`benchmarks/http_bench`: GET `/hello` (6-byte body) over keep-alive connections, one request at
a time per connection, servers on CPUs 0..N-1 and the load on N more reactor CPUs of the same
process. 64 connections, 3 s, this machine (24 cores) with other builds running (load 7):

| | req/s | p50 | p99 | p99.9 |
|---|---|---|---|---|
| TCP, 1 server CPU | 193 k | 302 us | 486 us | 757 us |
| TCP, 4 server CPUs | 766 k | 80 us | 141 us | 179 us |
| TLS, 1 server CPU | 124 k | 461 us | 737 us | 977 us |
| TLS, 4 server CPUs | 451 k | 141 us | 243 us | 309 us |

One connection: 8.4 us p50 over TCP, 9.6 us over TLS. With wrk (`http_bench --serve PORT`, `wrk
-t4 -c64 -d8s`): 770 k req/s on four CPUs over TCP, 405 k over TLS, 172 k on one CPU over TCP.
The budget never triggered: with one request in flight per connection every read waits.

### HTTP/2

`http/h2_connection.*` is the server side, `h2_client.hpp` the client; both on nghttp2 1.68
(`libnghttp2-dev`, required with OpenSSL and llhttp). The handler API is the one of HTTP/1.1:
`Request`, `Handler`, `StreamHandler`, `BodyReader`, `ResponseWriter`. A handler learns the
version only from `Request::version_major()` (2 here); `:authority` also appears as a `host`
field when the request has none, so handlers that read `Host` work unchanged.

Protocol selection. Over TLS, ALPN decides: `TlsServerConfig::alpn` is now `{"h2", "http/1.1"}`
by default, in that order of preference; a client that offers no ALPN gets HTTP/1.1. On plain
TCP the server reads the first bytes: a connection that starts with the 24-byte preface is h2c
with prior knowledge, anything else is HTTP/1.1 and gets the bytes read so far (no HTTP/1.1
request line starts like the preface; one that begins like it and then differs is an HTTP/1.1
request, which llhttp rejects: `PRI` is not a method there). The handshake and the preface
read run under the header timeout. `Http2Config::enabled = false` turns HTTP/2 off; the TLS
context must then not offer `h2`, since the handshake has chosen before the server sees it.

No h2c Upgrade. RFC 9113 (3.1) deprecates the `Upgrade: h2c` mechanism of RFC 7540: clients
moved to prior knowledge or TLS, and the upgrade turns the first request into an HTTP/1.1
request answered on stream 1 with HTTP/2 framing, a second code path for one request that
nothing uses. A request with `Upgrade: h2c` is an HTTP/1.1 request; the server answers it with
HTTP/1.1 and closes, as for every Upgrade (curl `--http2` on an `http://` URL shows it).

Fibers. The connection's fiber is the reader: stream, then `nghttp2_session_mem_recv2`. A
second fiber is the writer: `nghttp2_session_mem_send2`, then the stream, woken by a condition
variable whenever anything submits a frame. The reader never writes (`set_flush_on_read(false)`
on TLS), so a client that stops reading cannot stop the server from reading its RST_STREAM or
GOAWAY. The writer gathers small frames into 16 KiB before a stream write (one TLS record, one
system call) and writes frames of 16 KiB or more directly. Each request stream gets a handler
fiber when its header block is complete; nghttp2's callbacks only record (the request into its
stream, body bytes into the stream's buffer), post handler fibers and notify, and `NoSwitch`
checks every `mem_recv2` and `mem_send2` call for a switch.

The handler fibers of one connection are bounded by `Http2Config::max_concurrent_streams`
(default 100, also the SETTINGS_MAX_CONCURRENT_STREAMS the server sends). A stream the client
reset may still have its handler running, so nghttp2's count of open streams is not enough: a
new stream beyond the limit of live handler fibers is refused with RST_STREAM REFUSED_STREAM.
Handler stacks are `Http2Config::handler_stack_bytes`, 64 KiB by default. `h2_handler_stack`
measures them with `mincore()` on the fresh mapping: a streaming exchange (read a body, write
a response with trailers) touches 8 KiB; making and describing an `Error`, which captures a
stack trace in this build, 24 KiB. Stacks of a size other than the reactor's 16 MiB default
bypass the scheduler's stack cache, so each stream maps and unmaps its own (measured below as
part of the per-request cost); a cache per size belongs in the fiber scheduler.

Flow control. Automatic WINDOW_UPDATE is off (`nghttp2_option_set_no_auto_window_update`).
Received body bytes wait in their stream unconsumed; `BodyReader::read()` takes all of them at
once, calls `nghttp2_session_consume` for them and wakes the writer, which sends the
WINDOW_UPDATE when nghttp2 decides (half the window consumed). A stream holds at most its window
(`stream_window_bytes`, 256 KiB) unread, plus the piece the handler has; the connection's
window (`connection_window_bytes`, 1 MiB) bounds all streams together. Bytes left unconsumed on
a stream that closes go back to the connection's window (`nghttp2_session_consume_connection`),
which `h2_reset_returns_window` checks: ten streams reset with 200 KiB unread each, then a 4 MiB
upload on the same connection. A response goes through a buffer per stream that nghttp2's data
source reads when the client's window allows (`NGHTTP2_ERR_DEFERRED` when the buffer is empty,
`nghttp2_session_resume_data` when the handler adds to it); `ResponseWriter::write()` blocks
while the buffer holds `stream_output_bytes` (64 KiB), `flush()` until it is empty. A whole
`Response` body is moved into the buffer, not copied. Trailers go out after the body with
`NGHTTP2_DATA_FLAG_NO_END_STREAM` and `nghttp2_submit_trailer` (any response may have them in
HTTP/2, not only one without a length). HEAD and 1xx/204/304 get a HEADERS frame with
END_STREAM; HEAD keeps the length. A response that ends before its request does is followed by
RST_STREAM NO_ERROR once its END_STREAM is out (RFC 9113, 8.1), and what the client still sends
is consumed and dropped. `Expect: 100-continue` is not acted on: flow control already bounds
what a client sends before the handler reads.

Memory per stream (`h2_concurrent_streams`, `h2_large_bodies`): nghttp2's session, through
`nghttp2_mem` with a counter per connection, peaked at 79.6 KB for 100 streams in flight, about
800 bytes a stream. The server's own: the `H2Stream` with its `Request`, the input of at most
the window (the slow handler of `h2_large_bodies` held at most 256 KiB, its window), the output
of at most `stream_output_bytes` plus one write (64 KiB plus the 16 KiB pieces of the test,
while the client did not read for 300 ms), and the handler's stack (8 to 24 KiB touched).

Cancellation. When a stream closes before its exchange completed (RST_STREAM from the client,
a reset by the server for a timeout, the connection's end), the stream is marked reset and its
handler woken. Its next `read()`, `write()`, `flush()` or `finish()` returns `ErrorCode::CLOSED`,
with the reason in the message (`HTTP/2 stream 5 of tcp 127.0.0.1:41234: the stream was reset
(CANCEL)`). CLOSED is the error-model's code for a session, channel or connection that is
gone, which a reset stream is to the handler; a new code would make handlers test two codes
for the same thing. The connection waits for every handler fiber before it frees its streams;
a handler that never calls into its stream and never returns still holds the connection.

Errors from handlers: an error before the response head is 500, as for HTTP/1.1; after it, the
stream is reset with INTERNAL_ERROR, which the client sees (HTTP/1.1 can only close the
connection). A Content-Length the body does not reach is INTERNAL_ERROR too.

Lifecycle and timeouts, on the server's timer fiber (`Connection::check_deadlines()`, which
the HTTP/1.1 connection implements as well, every `resolution`):

- header: from the connection (TLS handshake included) to the first complete request header
  block, and for any header block that arrives in pieces (a HEADERS without END_HEADERS holds
  the whole connection, nothing may come between its frames); the connection closes;
- idle: no open stream for `idle` after a request: GOAWAY NO_ERROR, then the close;
- body: a handler waiting in `read()` for `body`: the stream is reset with CANCEL;
- write: a stream whose queued response does not move for `write` (a client window that stays
  shut) is reset with CANCEL; a writer fiber blocked on the socket for `write` (a client that
  does not read at all) closes the connection;
- linger: after the server's output ended (close_notify, FIN) the reader reads and drops what
  the client still sends, until it closes or `linger` passes, so the close does not reset the
  last frames away. The client closes its socket when it reads the server's end, which ends
  the linger at once.

`stop()` drains: a connection with no open stream gets GOAWAY at once; a busy one gets the
shutdown notice (GOAWAY with the largest stream ID) and a PING, and when the PING's ACK comes
(or after a second) the GOAWAY with the last stream nghttp2 processed (RFC 9113, 6.8). The
open streams finish, then the connection closes; after `drain` the rest are aborted.
`h2_goaway_drain` has a 300 ms request in flight through it.

Protocol errors are nghttp2's: a connection error is a GOAWAY with its code and the close; a
stream error a RST_STREAM. nghttp2 1.68 turns most of RFC 9113's stream errors into connection
errors (a malformed request, an uppercase field name, a stream window past 2^31-1, DATA on a
half-closed stream: all GOAWAY), which section 5.4 allows. nghttp2 keeps no closed streams, so
it ignores frames on them and ignores PRIORITY frames; the server checks what RFC 9113 makes
errors there before nghttp2 sees a frame: DATA or HEADERS on a stream the client ended
(STREAM_CLOSED), HEADERS on a stream ID below one the client used (PROTOCOL_ERROR), PRIORITY on
stream 0 or on itself (PROTOCOL_ERROR). It follows the frame headers of the incoming bytes and
cuts `mem_recv2`'s input before a DATA or PRIORITY frame it has to judge, so nghttp2's state is
current there; it remembers the last 128 streams that ended and who ended them. When
`mem_recv2` fails outright (its errors are fatal: the session allows nothing but
`nghttp2_session_del`), the writer sends a GOAWAY of its own (17 bytes, at a frame boundary,
since `mem_send2` hands out whole frames) and closes.

### Attacks

| Attack | Limit | Answer | Test |
|---|---|---|---|
| Rapid reset (CVE-2023-44487): streams opened and reset at once | `reset_burst` 1000, `reset_rate` 33/s, a token bucket over RST_STREAM from the client (nghttp2's own at twice that stays behind it); live handler fibers at most `max_concurrent_streams`, beyond that REFUSED_STREAM | GOAWAY ENHANCE_YOUR_CALM | `h2_rapid_reset`: 3000 HEADERS+RST_STREAM pairs to a 300 ms handler; 100 handler fibers at most, 801 streams refused, GOAWAY after 1001 resets |
| CONTINUATION flood (CVE-2024-27316 and kin): a header block that never ends | `max_continuations` 8 (nghttp2), the header list limit (`max_head_bytes`), the header timeout for a block in pieces | GOAWAY ENHANCE_YOUR_CALM; 431 for a block within the frame count but over the list size | `h2_continuation_flood`: 1000 CONTINUATION frames; five 12 KB fields |
| SETTINGS flood | `control_burst` 1000, `control_rate` 100/s over SETTINGS and PING; `max_outbound_ack` 1000 ACKs queued for a client that does not read (nghttp2) | GOAWAY ENHANCE_YOUR_CALM | `h2_settings_flood`: 5000 SETTINGS, never reading |
| PING flood | the same bucket | GOAWAY ENHANCE_YOUR_CALM | `h2_ping_flood`: PINGs in batches of 100 with a reader taking the ACKs; 1000 ACKs, then GOAWAY |
| HPACK bomb: small blocks that decode large | the header list (`max_head_bytes`, 32 KiB, also SETTINGS_MAX_HEADER_LIST_SIZE, counted as RFC 9113 6.5.2 does: name, value and 32 per field) and `max_headers` (100); past them the block is decoded (HPACK's state must stay in step) but nothing is kept | 431, the connection goes on | `h2_hpack_bomb`: a 3000-byte field in the dynamic table named 4000 times in one 4 KB block (12 MB decoded); nghttp2 held less than 1 MiB |
| Zero-window stall: a client that never opens its window | `timeouts.write` on a stream's queued response, and on the writer's socket writes | RST_STREAM CANCEL (the handler gets CLOSED); the close when the socket stalls | `h2_zero_window_stall`: INITIAL_WINDOW_SIZE 0; a raw client that never reads |
| Slow headers, idle connections | `timeouts.header`, `timeouts.idle` | close; GOAWAY NO_ERROR | `h2_timeouts` |
| Glitches (empty DATA frames and other useless frames) | `glitch_burst` 1000, `glitch_rate` 33/s (nghttp2) | GOAWAY | not tested separately |

The fairness budget is the connection's: the reader and the writer count bytes into one budget
that a switch of the scheduler resets (while one of them runs nothing else does), and the
connection yields after `yield_after_bytes` or `yield_after_requests` (streams dispatched).
`h2_fairness_budget` sends one 128 MiB body from another CPU with a 16 MiB window, so the
server's reader always finds data: with the budget a 1 ms watchdog on the server's CPU was at
most 23 us late (53 to 1717 yields, as far as the client got ahead), without it 1 ms.

### The client

`Http2Client::connect()` runs the TLS handshake (ALPN must select `h2`, else
`ErrorCode::UNSUPPORTED`) or starts h2c with prior knowledge, and starts a reader and a writer
fiber. `open()` submits a request's HEADERS and returns an `Http2Stream`: `write()` and
`finish(trailers)` send the request body, `response()` waits for the final head, `read()` hands
out the response body piece by piece and opens the server's window as it goes, `reset()` sends
RST_STREAM. Reading and writing a stream from two fibers at once works; nghttp2 holds a stream
beyond the server's SETTINGS_MAX_CONCURRENT_STREAMS until another one closes. `request()` and
`get()` are a whole exchange. `goaway_received()`, `goaway_error()` and `wait_closed()` are for
tests. Destroying a stream resets it unless both sides ended.

### Tests

`tests/http/h2_test.cpp`, 22 cases: round trips (bodies, HEAD, 404, 405, 204, Host from
:authority, handler errors before and after the head) over h2c and over TLS; ALPN fallback (h2,
http/1.1 and no ALPN on one server; an h2-only client against an HTTP/1.1-only context); h2c
and HTTP/1.1 on one port; 100 and 250 concurrent streams on one connection; 32 MiB up and down,
a slow handler, a client that does not read; the window returned after resets; trailers both
ways; RST_STREAM cancelling a handler in `read()` and one in `write()`; GOAWAY drain on stop;
timeouts; protocol errors; limits (431, 413); the attacks above; fairness; the handler stack;
curl. Raw frames for the attacks come from a small h2c client in the test file, with nghttp2's
HPACK encoder or hand-made HPACK where the dynamic table must be known.

curl interop (`h2_curl_interop`, skipped without `/usr/bin/curl`; curl 8.18 with nghttp2
1.68): `--http2` over TLS selects h2 by ALPN; `--http2` on an `http://` URL sends
`Upgrade: h2c` and gets HTTP/1.1; `--http2-prior-knowledge` gets HTTP/2; a 1 MiB upload with
prior knowledge, a 16 MiB download and a streamed response with trailers over TLS, four
parallel requests on one connection (`-Z`).

### Conformance: h2spec

h2spec, built from source with Go 1.26 into a scratch directory and run only as a client
against the server on 127.0.0.1. The release tags (v2.x) carry a `go.mod` without the `/v2`
module suffix, so `go install` refuses them; the pinned commit is the last one,
`af83a65f0b62` (2022-06-25, the content of v2.6.0, 146 cases):

    GOPATH=$PWD/gopath GOFLAGS=-modcacherw GOBIN=$PWD/bin \
        go install github.com/summerwind/h2spec/cmd/h2spec@af83a65f0b62
    build/dev/benchmarks/http_bench --serve 18080 --cpus 1 --seconds 60 < /dev/null &
    build/dev/benchmarks/http_bench --serve 18443 --tls --cpus 1 --seconds 60 < /dev/null &
    bin/h2spec -h 127.0.0.1 -p 18080 -o 2          # h2c
    bin/h2spec -h 127.0.0.1 -p 18443 -t -k -o 2    # TLS

`http_bench --serve` answers every path (h2spec requests `/`). Results:

| | passed | failed |
|---|---|---|
| TLS | 145 of 146 | 6.9.1/3 |
| h2c | 144 of 146 | 3.5/2, 6.9.1/3 |

- 6.9.1/3, WINDOW_UPDATEs that take a stream's window past 2^31-1: h2spec wants RST_STREAM
  FLOW_CONTROL_ERROR, nghttp2 sends GOAWAY FLOW_CONTROL_ERROR. RFC 9113 (5.4) lets an endpoint
  treat a stream error as a connection error. Making it a stream error would need the server to
  hold WINDOW_UPDATE frames back from nghttp2 and reset the stream itself.
- 3.5/2, an invalid preface, on h2c only: on a port that serves HTTP/1.1 too, bytes that are
  not the preface are an HTTP/1.1 request, answered 400. Over TLS (ALPN h2) the server sends
  GOAWAY PROTOCOL_ERROR and passes.

Before the frame checks of the server (on nghttp2 alone) 137 and 138 passed: the 7 others were
5.1/8, 9, 11, 12 (frames on closed streams), 5.1.1/2 (a lower stream ID), 5.3.1/2 (PRIORITY on
itself) and 6.3/1 (PRIORITY on stream 0).

### Benchmark

`benchmarks/http_bench` runs HTTP/2 next to HTTP/1.1: GET `/hello` one request at a time per
stream, servers on CPUs 0..N-1, the load on N more CPUs of the process; one HTTP/2 connection
with 64 streams (it lives on one server CPU), and 64 connections with 1 or 8 streams each.
3 s per run, four server CPUs, load average 11 to 15 on 24 cores:

| | req/s | p50 | p99 |
|---|---|---|---|
| HTTP/1.1, TCP, 64 conns, 1 CPU | 201 k | 245 us | 571 us |
| HTTP/1.1, TCP, 64 conns, 4 CPUs | 710 k | 98 us | 156 us |
| HTTP/1.1, TLS, 64 conns, 1 CPU | 106 k | 587 us | 844 us |
| HTTP/1.1, TLS, 64 conns, 4 CPUs | 545 k | 126 us | 175 us |
| h2c, 1 conn x 64 streams, 1 CPU | 102 k | 600 us | 1052 us |
| h2c, 64 conns x 1 stream, 1 CPU | 70 k | 872 us | 1265 us |
| h2c, 64 conns x 1 stream, 4 CPUs | 225 k | 300 us | 608 us |
| h2c, 64 conns x 8 streams, 4 CPUs | 105 k | 4832 us | 9188 us |
| h2 TLS, 1 conn x 64 streams, 1 CPU | 100 k | 612 us | 1046 us |
| h2 TLS, 64 conns x 1 stream, 1 CPU | 62 k | 1015 us | 1400 us |
| h2 TLS, 64 conns x 1 stream, 4 CPUs | 218 k | 268 us | 625 us |
| h2 TLS, 64 conns x 8 streams, 4 CPUs | 88 k | 5494 us | 12733 us |

What the numbers say, without a profile behind them yet:

- A request costs HTTP/2 about three times what it costs HTTP/1.1 on one CPU (70 k against
  201 k over TCP): a handler fiber per stream (created, its stack mapped, scheduled, freed), a
  wake of the writer fiber per response, HPACK, and nghttp2's frame work, against HTTP/1.1's
  handler call inside the connection's fiber. Over TLS the gap is smaller (62 k against
  106 k), since the record work is the same.
- One connection with 64 streams does better than 64 connections with one each (102 k against
  70 k): the writer gathers the responses of many streams into one write.
- The stack mappings cost: with `--handler-stack 0` (the reactor's 16 MiB default, which the
  scheduler's stack cache reuses) the 4-CPU runs gave 309 k (h2c) and 361 k (TLS) instead of
  225 k and 218 k; presumably because an `munmap` on one reactor thread makes the others of
  the process flush their TLBs. A stack cache per size in the fiber scheduler would keep the small stacks.
  On one CPU the two were within the noise (one run each, 70 k and 62 k against 84 k with one
  connection).
- 8 streams per connection over 64 connections (512 at once) does worse than 1 per connection
  and does not scale from one CPU to four (67 k to 105 k): p50 of 5 ms says requests queue,
  on the load side or in the server; not investigated.
- The budget did not trigger in any run: with one request in flight per stream every read
  waits.

An earlier run of the same binary during a load spike (load 21 to 29) gave h2c 18 k and 71 k
for 64 connections on one and four CPUs, HTTP/1.1 over TLS on one CPU 14 k: on this machine a
run means something only next to its neighbours.

### Next

HRPC over HTTP/2 is built (docs/hrpc-transport.md, "HTTP/2 and HTTP/3"): a session is a POST
stream of a session route (section "Session routes"). What is left of the notes that were here:
nghttp2's `NGHTTP2_DATA_FLAG_NO_COPY` would remove the copy from a handed-over buffer into DATA
frames, but it needs a send callback, which `mem_send2` does not use; an extended CONNECT (RFC
8441's `:protocol`) instead of a POST is not done.

HTTP/3 reuses the handler API, the stream object (body in, response out, cancellation as
CLOSED), the attack limits that carry over and the timer fiber's deadlines (section "HTTP/3").


## HTTP/3

HTTP/3 is nghttp3 1.12 on the QUIC layer of `runtimes/quic` (`QuicLib`, ngtcp2 1.16 with
libngtcp2_crypto_ossl; docs/hrpc-quic.md, "Refactor"). QuicLib has the endpoint of a CPU and its
connections (`memoria/quic/endpoint.hpp`: `QuicEndpoint`, `QuicServerConnection`), the client's
connection (`client.hpp`: `QuicClientConnection`), the connection IDs and the router
(`router.hpp`), the application interface and the registry that chooses an application by ALPN
(`application.hpp`), and the TLS core (`tls.hpp`). Everything in "Structure" below about sockets,
packets, the connection's fiber, the closing and draining periods, Retry, Version Negotiation,
stateless reset, forwarding and the QUIC limits is there. HttpLib keeps HTTP/3 itself:
`http/h3_connection.*` (`Http3Application`, the nghttp3 connection of a server connection, its
request streams and handlers), `http/h3_client.cpp` (`Http3Client` as the application of a
`QuicClientConnection`) and `http/h3_common.*` (the HTTP/3 codes, QPACK fields). The server's
port is a `QuicEndpoint` per CPU whose registry has "h3" first and then
`Http3Config::applications`, so other QUIC protocols can share the port. The handler API is the
one of HTTP/1.1 and HTTP/2; `Request::version_major()` is 3, `:authority` appears as `host`.
`Http3Config` turns it on:

```
ServerConfig config;
config.http3.enabled = true;
config.http3.tls = h3_context;      // a server context with ALPN "h3" (TLS 1.3)
LOGOS_TRY(auto group, ServerGroup::start(config, routes));
// group->h3_port(): UDP, by default the TCP port's number
```

`init_tls()` now also runs `ngtcp2_crypto_ossl_init()`, so the ciphers are fetched in `main()`.

### Structure

The spike's design with one change: packets are not queued per connection.

- The endpoint of a CPU (`QuicEndpoint`) owns a UDP socket (GRO, GSO, ECN, 4 MiB buffers,
  `SO_REUSEPORT` in a group) and a receiver fiber. The receiver reads batches of 16 datagrams
  (64 KiB buffers with GRO), cuts the coalesced ones, decodes each packet's destination
  connection ID and calls the connection's `on_packet()`, which runs `ngtcp2_conn_read_pkt`
  in the receiver's fiber. The spike copied each packet into a queue for the connection's
  fiber; reading in place saves the copy and the queue, and nothing is lost: one CPU runs one
  fiber at a time either way, and no ngtcp2 call switches. The receiver yields after 64
  packets without a wait.
- A fiber per QUIC connection writes: `ngtcp2_conn_write_aggregate_pkt` into a 64 KiB buffer
  (nghttp3's streams through `write_pkt` and the application's `next_data()`), one send per
  buffer of packets of one size (GSO),
  until ngtcp2 has nothing; then it waits on a condition variable with ngtcp2's expiry (loss
  detection, ACK delay, pacing, idle, handshake timeout) as the deadline, and runs
  `ngtcp2_conn_handle_expiry` when it passes. Anything that gives ngtcp2 or nghttp3 output
  (a packet read, a handler's write, a window opened) kicks it.
- A handler fiber per request stream (64 KiB stacks, `handler_stack_bytes`) starts when the
  request's header section is complete. The client's stream credit bounds them: MAX_STREAMS
  grows by one only when a stream has closed and its handler has returned
  (`max_concurrent_streams`, default 100), so a client that resets streams as fast as it opens
  them cannot pile up fibers; HTTP/2 needed REFUSED_STREAM for that.
- Every ngtcp2 call runs under `SslCall` (OpenSSL runs inside ngtcp2's crypto callbacks), which
  also takes the TLS errors of a failed handshake. Callbacks only record, post and notify.

Flow control, as for HTTP/2. Body bytes wait in their stream unconsumed (nghttp3's framing and
QPACK bytes are consumed at once); `read()` takes them and extends the stream's and the
connection's limits (`ngtcp2_conn_extend_max_stream_offset`, `_max_offset`), so a stream
holds at most `stream_window_bytes` (256 KiB) unread and the connection
`connection_window_bytes` (1 MiB). ngtcp2's window auto-tuning is held at these sizes
(`max_stream_window`, `max_window`). Bytes left unread on a stream that ends go back to the
connection. A response is a list of chunks that nghttp3 points into until the client
acknowledges them (`acked_stream_data`); `write()` blocks while `stream_output_bytes`
(64 KiB) are unacknowledged, and `flush()` until nghttp3 has taken everything. A whole
`Response` body is moved into one chunk, not copied. Trailers go both ways
(`nghttp3_conn_submit_trailers`). A handler that answers before the request ended stops
reading it with STOP_SENDING H3_NO_ERROR (RFC 9114, 4.1).

Cancellation. RESET_STREAM from the client, or a STOP_SENDING, marks the stream reset and wakes
its handler, whose next call returns `ErrorCode::CLOSED` with the reason; the server resets
its own side with H3_REQUEST_CANCELLED. ngtcp2 1.16 has no callback for a STOP_SENDING it
receives (its `stream_stop_sending` is called when this side stops reading); one shows as
`NGTCP2_ERR_STREAM_SHUT_WR` when the server next writes on the stream, or as a stream that
closes before its exchange completed. Timeouts reset streams as for HTTP/2: a header section
not complete within `timeouts.header` (H3_REQUEST_INCOMPLETE), a body read waiting
`timeouts.body`, a response the client does not acknowledge for `timeouts.write`
(H3_REQUEST_CANCELLED). Handler errors are 500 before the head and H3_INTERNAL_ERROR after.

The connection's end. An error closes it with CONNECTION_CLOSE (ngtcp2's transport error, a TLS
alert, or an HTTP/3 code from nghttp3) and enters the closing period: three PTOs in which
packets are answered with the same CONNECTION_CLOSE, at every second, fourth, eighth packet
(RFC 9000, 10.2.1). The client's CONNECTION_CLOSE starts the draining period: three PTOs of
silence, with the connection IDs still routed to it. QUIC's idle timeout (`max_idle_timeout`,
`timeouts.idle` by default) and the handshake timeout (`timeouts.header`) end a connection
silently. `stop()` refuses new connections (stateless CONNECTION_CLOSE with
CONNECTION_REFUSED), sends each connection a GOAWAY with the largest stream ID
(`nghttp3_conn_submit_shutdown_notice`), after two PTOs (at least 100 ms) the real one
(`nghttp3_conn_shutdown`), lets the open streams finish and then closes with H3_NO_ERROR; after
`drain` it aborts the rest. The endpoint's socket closes when every connection has ended.

QPACK: the client's encoder may use a 4 KiB dynamic table and leave 16 streams blocked on it
(`qpack_table_bytes`, `qpack_blocked_streams`); the server's encoder uses 4 KiB of the client's.
The field section limit is `max_head_bytes` (32 KiB, also SETTINGS_MAX_FIELD_SECTION_SIZE),
counted as for HTTP/2; past it the section is still decoded (QPACK's state must stay in step)
and nothing is kept, and the answer is 431.

Memory: ngtcp2 and nghttp3 allocate through a counting `ngtcp2_mem`/`nghttp3_mem` per
connection (`h3_max_session_bytes`): 60 KB for a connection with one 32 MiB transfer at a time,
118 KB after a round of requests with a 100 KB body, 247 KB with 100 streams in flight.

### Connection IDs and forwarding

The server's connection IDs are 16 bytes, one AES-128 block:

```
CID = AES-128-ECB(cid_key, cpu (2 bytes, big-endian) | random (10 bytes) | zero (4 bytes))
cid_key = SHA-256("memoria quic cid" | secret)[0..16)
```

Any CPU decrypts a destination ID it does not know: four zero bytes at the end say it is the
server's (a random or forged ID passes with probability 2^-32), and the first two say which CPU
owns the connection. The CPU is not visible on the wire, and the IDs of one connection are not
linkable to each other. `secret` (`Http3Config::secret`, 32 bytes or more; random per group if
empty) also keys the stateless reset tokens (`ngtcp2_crypto_generate_stateless_reset_token`
over `SHA-256("memoria quic tokens" | secret)`) and the Retry tokens, so a server restarted
with the same secret resets the connections of its predecessor and takes its tokens. A
`ServerGroup` makes one `QuicRouter` (the keys and each CPU's endpoint) for all its servers.

The kernel's REUSEPORT hash of the 4-tuple picks the socket, so a client stays on one CPU until
its address changes (a NAT rebinding, a migration); then its packets may arrive at another
CPU's socket. That CPU finds the owner from the ID and forwards: a copy of the packet, a one-way
reactor message to the owner, a fiber there that hands it to the connection (as if its own
socket had read it), and a remote free of the copy. The answers leave from the owner's socket,
which has the same address and port. The cost falls on every packet of a client the hash sends
elsewhere, for as long as it keeps that address; `h3_wrong_cpu_forwarding` moves two clients
over four CPUs and counted 46 to 66 packets forwarded, none dropped. At most 256 forwarded
packets per CPU are in flight; past that they are dropped (QUIC recovers them), so forwarding
never fills a CPU's message queue, where two CPUs forwarding to each other would wait for each
other. A program attached with `SO_ATTACH_REUSEPORT_EBPF` could pick the owner's socket in the
kernel from the same ID; not done.

### Retry, Version Negotiation, refusal, stateless reset

What the endpoint answers without a connection:

- A long header of a version ngtcp2 does not speak, 1200 bytes or more: Version Negotiation with
  a random reserved version (RFC 9000, 15), QUIC v1 and v2. A v2 client (RFC 9369) is served.
- An Initial without a token, when `retry` is `ALWAYS`, or `UNDER_LOAD` (the default) and
  `retry_above_handshakes` (64) handshakes run on the CPU: a Retry with a token bound to the
  client's address and the original destination ID (`ngtcp2_crypto_generate_retry_token2`,
  valid 10 s, the wall clock so another process can read it), at most three times the size of
  what arrived. The second Initial carries it; a token that decrypts but does not verify (another
  address, expired) gets CONNECTION_CLOSE with INVALID_TOKEN, one that does not decrypt counts
  as none. A ClientHello with a post-quantum key share (OpenSSL 3.5 offers X25519MLKEM768 first)
  takes two Initials, and each gets a Retry; the client takes the first.
- An Initial while the server stops, or past `max_connections` (4096) on the CPU: CONNECTION_CLOSE
  with CONNECTION_REFUSED, no state.
- A short header for no connection, 38 bytes or more: a stateless reset smaller than the packet
  (at most 43 bytes), at most `stateless_reset_burst` (100) at once and
  `stateless_reset_rate` (100) per second per CPU.

Before the client's address is validated, ngtcp2 sends at most three times what it received;
`h3_amplification_limit` sends one first flight (two Initials, 2400 bytes) and never answers:
4284 bytes came back in 2 s, retransmissions included.

### Limits

| Attack | Limit | Answer | Test |
|---|---|---|---|
| Initial flood: handshakes that hold state | Retry past `retry_above_handshakes` (64) handshakes on the CPU; the handshake timeout (`timeouts.header`) | Retry; the half-open ones end silently | `h3_initial_flood`: 200 first flights with a threshold of 8: 8 handshakes held state, 192 Retry, a real client still connected through a Retry, the 8 ended at the timeout |
| Connection flood | `max_connections` (4096) per CPU | CONNECTION_CLOSE CONNECTION_REFUSED, stateless | `h3_connection_limit`: with 2, a third client is refused |
| Amplification (a spoofed source) | ngtcp2's three-times limit before validation; a Retry is smaller than the Initial | | `h3_amplification_limit` |
| Rapid reset: streams opened and abandoned | the stream credit bounds the handler fibers (`max_concurrent_streams`); `reset_burst` 1000, `reset_rate` 33/s over streams the client reset or stopped reading, each counted once | CONNECTION_CLOSE H3_EXCESSIVE_LOAD | `h3_stream_reset_flood`: batches of 100 `/slow` requests reset once they reached their handlers; 100 handlers at most, closed after 207 resets with a burst of 200 |
| Stream Cancellation flood on the QPACK decoder stream | nghttp3: 4 KiB of decoder instructions between two field sections the server encodes | CONNECTION_CLOSE QPACK_DECODER_STREAM_ERROR | seen in an earlier version of the reset flood test, where 1400 resets without answers hit it before the reset budget |
| QPACK bomb: small sections that decode large | `max_head_bytes` (32 KiB) and `max_headers` (100); nghttp3's references into its table cost no copy | 431, the connection goes on | `h3_qpack_bomb`: one 3000-byte field in the dynamic table named 4000 times, 10.5 KB on the wire, 12 MB decoded; ngtcp2 and nghttp3 held 60 KB |
| PING flood | `ping_burst` 1000, `ping_rate` 100/s over the PINGs of an idle connection (no stream, nothing of the server's unacknowledged) | CONNECTION_CLOSE H3_EXCESSIVE_LOAD | `h3_ping_flood`: a client that PINGs every millisecond is closed; one that PINGs every 100 ms stays |
| ACK abuse | ngtcp2: an ACK of a packet number never sent is a PROTOCOL_VIOLATION, and it skips packet numbers to catch optimistic ACKs | CONNECTION_CLOSE | not tested (the client cannot be made to send one) |
| Useless frames (duplicate MAX_STREAM_DATA, frames on closed streams, empty or unknown HTTP/3 frames and streams) | ngtcp2's and nghttp3's glitch limits, `glitch_burst` 1000, `glitch_rate` 33/s | CONNECTION_CLOSE | not tested separately |
| Slow header sections, slow bodies, a client that does not acknowledge | `timeouts.header`, `.body`, `.write` per stream | the stream is reset | not tested separately (the same deadlines as HTTP/2) |
| Packets of one connection that never stop | the receiver yields after 64 packets, a connection's fiber after `yield_after_bytes` written | | `h3_large_bodies` (budget yields counted) |

The PING limit counts only an idle connection's PINGs because ngtcp2 makes some of a client's
ACK-only packets ack-eliciting with a PING (RFC 9000, 13.2.4): a busy client PINGs in
proportion to its requests, and the benchmark's 64 clients, at 300 requests per second each,
ran into a plain PING rate within seconds. A PING flood during traffic costs what any packet
costs; the receiver's budget keeps it from holding the CPU.

### What ngtcp2 1.16 and nghttp3 1.12 showed

- `ngtcp2_callbacks::stream_stop_sending` is for this side's STOP_SENDING, not the peer's (above).
- `active_connection_id_limit` is at most 8 (an assertion in `ngtcp2_conn_server_new`).
- A client that changes its address by a NAT rebinding and, within the few seconds the server
  still validates the old path (`3 * max(PTO, initial PTO)`), migrates actively, gets
  CONNECTION_ID_LIMIT_ERROR from the server once it replaces a connection ID the server retired:
  the server counts the ID it retired as the fallback of the validation the migration aborted.
  Repeated NAT rebindings alone, and repeated migrations alone, work (20 moves each in a row).
  The forwarding test moves one client one way and another the other way.
- nghttp3's encoder puts only some fields into the dynamic table (`:authority`, `host`,
  `content-type` and the like); others, a custom field name among them, need
  `NGHTTP3_NV_FLAG_TRY_INDEX` (`Http3ClientConfig::qpack_index_all`, for the bomb test).
- A free TCP port can have its UDP number taken; a server on port 0 with HTTP/3 on the same
  number tries another port, up to eight times.
- After a migration the client keeps its last three sockets open, as ngtcp2's example client
  keeps its old endpoints: the server validates the old path too, and a socket closed at once
  leaves that validation to time out.

### The client

`Http3Client::connect()` runs the handshake (ALPN must select `h3`; a Retry is followed), and
starts a reader fiber per socket and a writer fiber with ngtcp2's expiry as its deadline.
`open()`, `request()`, `get()`, `Http3Stream::write()`, `finish(trailers)`, `response()`,
`read()` and `reset()` are those of `Http2Client`; `open()` waits for stream credit when the
server gives none. `migrate(nat_rebinding)` moves to a new socket on a new port, as a NAT
rebinding (`ngtcp2_conn_set_local_addr`) or an active migration
(`ngtcp2_conn_initiate_immediate_migration`, waiting up to a second for a spare connection ID).
Test knobs: `set_drop_incoming()` (a lossy path, a lost CONNECTION_CLOSE), `keep_alive` (PINGs),
`qpack_index_all`, `version`. `stateless_reset()`, `idle_closed()`, `close_error_code()`,
`closed_by_application()`, `goaway_received()` and `stats()` report what happened.

### Alt-Svc

With HTTP/3 on (and `Http3Config::advertise`), HTTP/1.1 and HTTP/2 responses carry
`Alt-Svc: h3=":port"; ma=86400` (`alt_svc_max_age`), unless the handler set its own.

### Tests

`tests/http/h3_test.cpp`, 21 cases: round trips (bodies, HEAD, 404, 405, 204, 413, 431, a
handler error, Host from :authority, version 3.0); 250 streams on one connection with handlers
bounded at 100, and 50 with a credit of 10; 32 MiB up and down (39 ms and 52 ms on loopback,
both sides on one CPU), a slow handler that held at most its 256 KiB window unread, a client
that did not read for 300 ms (at most 80 KB unacknowledged); trailers both ways; a reset that
cancels a handler in `read()` and one in `write()`; Retry, and a Retry token sent from another
port; Version Negotiation (a raw packet of version 0x0a0a0a0a) and a QUIC v2 client; a stateless
reset after a restart with the same secret; the idle timeout; GOAWAY and drain on stop with a
request in flight; an 8 MiB transfer across a migration and across a NAT rebinding; forwarding
over four CPUs; the floods of the table; GSO and GRO off (4 MiB both ways; with them on, 3017
packets left in 133 sends); Alt-Svc; curl. The raw Initials come from an ngtcp2 client in the
test that is dropped after its first flight. All of them pass unchanged on QuicLib, with the
same numbers (60 KB of ngtcp2 and nghttp3 memory in the QPACK bomb, 207 resets seen in the reset
flood, 3017 packets in 133 sends, 32 MiB in 39 ms and 54 ms).

`tests/http/quic_test.cpp` has the port's other applications (docs/hrpc-quic.md, step 4):
`quic_alpn_dispatch`, `quic_unknown_alpn`, `quic_two_endpoints`.

curl interop (`h3_curl_interop`) is skipped: the system curl (8.18) is built without HTTP/3
(`curl -V` does not list HTTP3). The test runs it with `--http3-only` when it does.

### Interop: ngtcp2's example client

ngtcp2's example client, `osslclient` from the v1.16.0 release tarball, built in a scratch
directory against the system's OpenSSL 3.5 and nghttp3 1.12 with libev 4.33 from its tarball
(neither is installed here), against `http_bench --serve PORT --cpus 2`:

    cmake ngtcp2-1.16.0 -DENABLE_SHARED_LIB=OFF -DBUILD_TESTING=OFF \
        -DLIBEV_INCLUDE_DIR=prefix/include -DLIBEV_LIBRARY=prefix/lib/libev.a && ninja
    osslclient --exit-on-all-streams-close 127.0.0.1 PORT https://localhost:PORT/hello

All of these completed, each ending with the client's CONNECTION_CLOSE H3_NO_ERROR: one GET
(TLS_AES_256_GCM_SHA384, X25519MLKEM768, ALPN h3); 50 streams (`-n 50`); a 500 KB POST; a 3 MB
POST over the route's 1 MiB limit (413 before the body ended, STOP_SENDING H3_NO_ERROR, the
client's RESET_STREAM); key updates (`--key-update`, packets in the new key phase);
a migration (`--change-local-addr`) and a NAT rebinding (`--nat-rebinding`), with path
validation; QUIC v2 (`-v 0x6b3343cf`); version 0x1a2a3a4a, which got Version Negotiation
offering v1 and v2; 5% loss each way (`-t 0.05 -r 0.05`, 10 streams). The first endpoint sent
0x1a2a3a4a as its reserved version every time, so this client saw its own version offered; the
reserved version is random now.

### Benchmark

`benchmarks/http_bench` runs HTTP/3 next to HTTP/1.1 and HTTP/2: GET `/hello` one request at a
time per stream, servers on CPUs 0..N-1, the load on N more CPUs of the process. One run of the
binary, 3 s each, load average 9 to 13 on 24 cores:

| | req/s | p50 | p99 |
|---|---|---|---|
| HTTP/1.1, TCP, 64 conns, 1 CPU | 233 k | 249 us | 503 us |
| HTTP/1.1, TCP, 64 conns, 4 CPUs | 733 k | 89 us | 154 us |
| HTTP/1.1, TLS, 64 conns, 1 CPU | 120 k | 563 us | 776 us |
| HTTP/1.1, TLS, 64 conns, 4 CPUs | 565 k | 119 us | 205 us |
| h2 TLS, 1 conn x 64 streams, 1 CPU | 105 k | 580 us | 990 us |
| h2 TLS, 64 conns x 1 stream, 1 CPU | 53 k | 1140 us | 1932 us |
| h2 TLS, 64 conns x 1 stream, 4 CPUs | 209 k | 296 us | 625 us |
| h2 TLS, 64 conns x 8 streams, 4 CPUs | 106 k | 4672 us | 7945 us |
| h3, 1 conn x 64 streams, 1 CPU | 88 k | 691 us | 1348 us |
| h3, 64 conns x 1 stream, 1 CPU | 43 k | 1403 us | 2625 us |
| h3, 64 conns x 1 stream, 4 CPUs | 144 k | 440 us | 702 us |
| h3, 64 conns x 8 streams, 1 CPU | 51 k | 10002 us | 14654 us |
| h3, 64 conns x 8 streams, 4 CPUs | 100 k | 4359 us | 10654 us |

An earlier two-second run gave 106 k for one HTTP/3 connection with 64 streams. What the
numbers say, without a profile:

- HTTP/3 costs a little more than HTTP/2 over TLS per request: 43 k against 53 k on one CPU with
  64 connections, 144 k against 209 k on four. Each request is three packets in (the request
  and ACKs) and two out, each packet its own `sendmmsg` of one datagram: a response leaves as
  soon as it is written, and small responses never fill a GSO buffer. TCP gathers the same
  responses into segments and the kernel's ACKs cost the server nothing in user space.
  Gathering the packets of several connections into one `sendmmsg` per receiver batch would
  cut the system calls; not tried.
- One connection with many streams does better than many connections (88 k against 43 k), as
  for HTTP/2: the connection's fiber writes the responses of many streams into one buffer.
- 8 streams over 64 connections does no better than 1 and does not scale to four CPUs, with
  p50 in milliseconds, the same as HTTP/2: requests queue, on the load side or in the server;
  not investigated.
- The 1-CPU runs with 64 connections yielded by the budget 5175 times: the receiver always found
  packets.
- Forwarding was not measured as a rate: in these runs no client moved.

### Next: HRPC over HTTP/3

HRPC's HTTP/3 transport is built with the HTTP/2 one (docs/hrpc-transport.md, "HTTP/2 and
HTTP/3"; section "Session routes" here): a session's stream gives its credit back when the
session starts, so sessions are counted apart from requests, and a message of 16 KiB or more is
a chunk that points into the HRPC message's own buffer (`write_owned()`). What is left:

- QUIC's own streams could carry HRPC channels without HTTP/3 framing (WebTransport, or raw QUIC
  streams with an HRPC ALPN); the HTTP/3 path keeps the HTTP semantics, Alt-Svc and the
  existing limits, and is the first step.
- 0-RTT for session resumption and NEW_TOKEN for returning clients (no Retry when under load)
  are not done; HRPC clients reconnect often enough to want both.
- A session that migrates is forwarded on every packet while the client keeps its new address;
  for long-lived HRPC sessions the eBPF socket selection becomes worth it.


## Session routes

A session route (`Routes::add_session(method, path, SessionHandler)`) is a streaming route whose
stream both sides keep open for as long as a session lasts: HRPC over HTTP/2 and HTTP/3
(docs/hrpc-transport.md). Its handler gets a `SessionStream`, a `BodyReader` and a
`ResponseWriter` in one, read by one fiber while another writes, with:

- `protocol()` (`"h2"`, `"h2c"`, `"h3"`), `address()` (the client's) and `stream_id()`, for the
  session's `peer()`;
- `write_owned(OwnedBytes)`: a write without the copy into the stream's buffer (below);
- `set_observer(fn)`: `fn` is called, without a fiber switch, when the server begins to stop
  (`draining()`), when the stream is reset (`is_reset()`) and when the connection ends. The
  server clears it when the handler returns;
- `close_now()`: ends the stream at once. HTTP/2 resets it (NO_ERROR once the response has ended,
  CANCEL before); HTTP/3 sends STOP_SENDING H3_NO_ERROR, or resets an unfinished response. The
  peer's answer to it is not counted as a reset of its own against the rapid-reset budget.

An HTTP/1.1 request for a session route gets 505 and the connection goes on.

What a session stream is exempt from, and what it is counted against. The request body limit
(`ServerLimits::max_body_bytes`, the route's) and the body timeout (`ServerTimeouts::body`) do
not apply: a session sends as long as it lives and may say nothing for minutes. On HTTP/2 the
write timeout runs for a session's response only while bytes of it wait, not between messages
(other streaming routes keep the old rule, under which it also runs while the handler is
between writes; HTTP/3 always had the first rule). The header timeout, the header and field limits, the flow-control windows, the flood limits and the
fairness budget apply as for any stream. Sessions are counted against `ServerConfig::sessions`
(`SessionConfig`), not against the request limits:

- `max_per_connection` (16) and `max_per_server` (4096, one CPU): a session past either gets a
  503 with no body (`ServerStats::sessions_refused`);
- HTTP/2 announces `max_concurrent_streams + max_per_connection` as
  SETTINGS_MAX_CONCURRENT_STREAMS when the routes have a session route, and bounds the handler
  fibers of requests and of sessions separately (a request past its bound is still
  REFUSED_STREAM);
- HTTP/3 gives a session's stream credit back (MAX_STREAMS + 1) when the session's handler
  starts, so the client's request credit stays `max_concurrent_streams` however many sessions
  run; the handler bound counts requests only;
- `ServerStats::sessions` and `live_sessions` count them.

Keep-alive. A session may be silent while the peer is gone without a word. HTTP/2: a connection
with sessions and nothing read for `SessionConfig::keepalive` (15 s) gets a PING; no ACK within
`keepalive_timeout` (10 s) closes it (`keepalive_pings`, `keepalive_timeouts`), which resets its
streams and tells their observers. The idle timeout stays as it was: a connection with an open
stream is not idle. HTTP/3: while a connection has sessions, ngtcp2's keep-alive timeout is
`keepalive`, so the server PINGs a quiet connection, and QUIC's idle timeout ends one whose PINGs
go unacknowledged.

Stop. `Server::stop()` drains as before (GOAWAY, the open streams finish, then the close; after
`drain` the rest are aborted) and calls the observer of every session stream after its GOAWAY;
the handler ends its session. A session handler that does not, holds the drain until `drain`.

`OwnedBytes` (`message.hpp`) is a byte span with its owner and a release function, move-only.
`SessionStream::write_owned()`, `Http2Stream::write_owned()` and `Http3Stream::write_owned()`
keep it in the stream's queue of pieces instead of copying (`http/out_queue.hpp`): HTTP/2's data
source copies from it into nghttp2's DATA frames and releases it once taken; HTTP/3 hands nghttp3
a pointer into it and releases it when the peer has acknowledged it. A `Response` body is one
piece, as before; small `write()`s go into the last piece while it is under 16 KiB.

Tests (`tests/http/session_test.cpp`): `session_h2_routes` and `session_h3_routes` (8 KiB through
a session whose route limit is 1 KiB, a 500 ms pause past a 200 ms body timeout, two sessions
and a request with a request limit of one, the third session 503, SETTINGS_MAX_CONCURRENT_STREAMS
3, HTTP/1.1 505, the ends from either side); `session_h2_keepalive` (PINGs on an idle connection;
a client whose thread stops is closed after its PING timeout and the handler's observer runs);
`session_drain_on_stop` (h2c and h3: the observer sees the drain and stop() does not wait for its
drain time).


## Ours to write regardless

- Done: UDP sockets; `TCP_NODELAY`, `SO_REUSEPORT` and `ServerSocket::close()` waking
  `accept()` on the reactor's TCP sockets; the TLS stream with its own BIO and `SslCall`; the
  HTTP/1.1 connection loop with its fairness budget, limits, deadlines and graceful stop; the
  request/response API with streamed bodies; routing, HEAD, `Expect: 100-continue`; HTTP/2's
  connection fibers, stream dispatch and its limits, back-pressure in both directions per
  stream, cancellation when a stream resets, GOAWAY on stop, the flood limits, the client;
  HTTP/3's endpoint per CPU, the connection-ID router and cross-CPU forwarding, Retry, Version
  Negotiation, stateless resets, the closing and draining periods, stream dispatch bounded by
  the stream credit, flow control, cancellation, GOAWAY on stop, its flood limits, the client.
- IPv6 TCP sockets; `IP_PKTINFO` on UDP (HTTP/3 on a wildcard address of a multihomed host).
- Session ticket key rotation and certificate reload (a new `TlsContext` for new connections).
- A stack cache per size in the fiber scheduler for the handlers' small stacks.
- NEW_TOKEN for returning QUIC clients; `SO_ATTACH_REUSEPORT_EBPF` to route by connection ID in
  the kernel; 0-RTT.
- HRPC framing over HTTP/2 and HTTP/3 streams; MCP's HTTP transport (POST with streamed
  responses) for datascope.
- Introspection: connections and streams per CPU as datascope relations; `ServerStats` and the
  TLS streams' counters per connection.

The rough size from the spikes held for the first part (the TLS stream, HTTP/1.1 with the
request/response API, the per-CPU server and the client are about 4400 lines, with 1800 lines of
tests). HTTP/2 on nghttp2 added about 3100 lines (server, client, the frame checks), with 1500
lines of tests. HTTP/3 on ngtcp2 and nghttp3 added about 4800 lines (the endpoint and the
router, the connection and its streams, the client), with 1200 lines of tests.


## Conformance: the HTTP Garden

The HTTP Garden (`https://github.com/narfindustries/http-garden`) is a differential harness: it sends one payload to many HTTP
servers and proxies and shows where their interpretations differ. An origin answers each
request it accepts with 200 and a JSON echo of what it parsed (`headers` as pairs, `body`,
`uri`, `method`, `version`, each base64); any other status counts as a rejection.
`tests/http/http_garden_origin` is our server in that format: every request goes to a fallback
route that echoes it, trailer fields after the header fields. Its answers parse with the
garden's own `tools/http1.py` (`parse_response`, `parse_response_json`), which was checked
without Docker; nothing was run against the garden's other servers.

The garden itself needs Docker: its targets are containers built from source, and
`tools/targets.py` asks the Docker daemon for the `http-garden_default` network when it is
imported, so the repl fails without a reachable daemon even when only external origins are
used (with the daemon up and no garden network, it lists the external ones only). To run it:

1. Python 3.12 or newer with `docker`, `pyyaml` and `tqdm` (`tqdm` is missing here:
   `python3 -m pip install --user tqdm`, or the distribution's `python3-tqdm`).
2. Our origin, on the address and port the garden already names (`external-services.yml`:
   `logos`, 127.0.0.1:18081, timeout 0.5 s):

       cmake --build --preset dev --target http_garden_origin
       build/dev/tests/http/http_garden_origin --port 18081 --cpus 1 < /dev/null

3. Reference origins, built and run as Docker containers (this builds the `http-garden-soil`
   image and the targets from source, so it waits for the owner):

       cd http-garden
       ./garden.sh start --build gunicorn hyper nginx haproxy

4. In another shell, `./garden.sh repl`, then for example:

       payload 'GET / HTTP/1.1\r\nHost: a\r\n\r\n' | fanout | grid
       payload 'POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n0\n\r\n' | fanout logos gunicorn hyper nginx | grid
       payload 'GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n' | fanout | grid
       payload 'GET / HTTP/1.1\r\nHost: a\r\n\r\n' | transduce haproxy | fanout | grid

   `fanout` with no names sends to every origin, `grid` marks the pairs that disagree,
   `unparsed_fanout` shows the raw answers, `transduce NAME` puts a proxy in front.
5. Optionally `./garden.sh probe_quirks` records the benign quirks of every origin, ours
   included, in `quirks.yml` (it rewrites that file in the garden's checkout). `logos` has none
   recorded; it rejects a missing `Host`, which some origins accept
   (`allows-missing-host-header`).
6. For a fuzzing loop, `tools/mutations.py` (`mutate()`) mutates a payload; a script feeds the
   mutants to `fanout` and reports the grids that are not all agreement.
7. `./garden.sh stop` removes the containers.

The origin now speaks h2c with prior knowledge on the same port; `h2fanout` sends only to
origins marked `allows_http_2` in the garden's configuration, which `logos` is not yet (not
tried).
