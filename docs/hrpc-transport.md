# HRPC transports

HRPC is Memoria's RPC protocol: sessions of calls, each call with a request, a response and any
number of message channels in both directions. Its code has three layers:

- the protocol (`runtimes/include/memoria/hrpc/`, `runtimes/hrpc_impl_*.cpp`): sessions, calls,
  contexts, channels, the message header, the Writ records of `schema.hpp`, and the validation of
  what the peer sends. It knows nothing of sockets.
- the runtime (`runtimes/reactor/include/memoria/reactor/hrpc/` and `reactor/hrpc/`): the
  reactor's fibers, which wait for a response, a negotiation, a channel's next message.
- the transport: TCP (`tcp.hpp`, `tcp.cpp`), HTTP/2 and HTTP/3 (`http.hpp`,
  `reactor/hrpc/http/http.cpp`, the library `HRPCHttpLib` over `runtimes/http`; section
  "HTTP/2 and HTTP/3"), and QUIC (`quic.hpp`, `reactor/hrpc/quic/quic.cpp`, the library
  `HRPCQuicLib` over `runtimes/quic`; section "QUIC" and docs/hrpc-quic.md).

A new transport implements two interfaces of `hrpc.hpp` and nothing else; sessions, calls and
channels do not change.


## MessageProvider: the transport of one session

```
class MessageProvider {
    bool needs_session_id();
    Expected<RawMessagePtr> read_message();
    Expected<void> write_message(const MessageHeader& header, const uint8_t* data);
    Expected<void> write_message(const MessageHeader& header, MessageBuffer&& buffer);
    Expected<void> close();
    bool is_closed();
    U8String peer();

    // hooks with defaults, for transports with a stream per call and channel
    Expected<Optional<CallID>> new_call_id();
    void consumed(CallID call_id, ChannelCode code, ChannelSide side, uint64_t bytes);
    bool has_channel_flow_control();
    bool has_call_flow_control();
    void set_events(TransportEvents* events);
    void declare_channels(CallID call_id, ChannelSide side, ChannelCode peer_channels);
    bool refuse_call(CallID call_id);
    void set_close_reason(ErrorCode reason);
    Optional<PeerIdentity> peer_identity();
};

class TransportEvents {         // the session
    void transport_call_failed(CallID call_id, Error&& error);
    void transport_channel_failed(CallID call_id, ChannelCode code, ChannelSide side, Error&& error);
    void transport_closed(Error&& error);
};
```

A provider is an ordered, reliable stream of whole messages in both directions for one session.

- `read_message()` returns the next message in one buffer of `header.message_size()` bytes: the
  header (`MessageHeader`, at least `MessageHeader::basic_size()` bytes, 8-aligned) and then the
  message's Writ document, if it has one. An empty pointer is the orderly end of the stream
  between messages. The provider checks only the framing: a size below the basic header or above
  `ProtocolConfig::max_message_bytes()` (64 MiB by default, at most `MESSAGE_SIZE_LIMIT`, 256
  MiB) is `ErrorCode::PARSE_ERROR`, checked before anything is allocated, and a message's buffer
  grows with the bytes that arrive, so a size field alone does not make this side allocate what
  it says. A stream that ends inside a message is
  `ErrorCode::END_OF_FILE`; the transport's own failures are `ErrorCode::IO`. Everything after the
  framing (the header's fields, the message type, the document's image and its records) the
  session validates, for every transport the same way.
- `write_message()` sends `header.message_size()` bytes at `data`, the header first. A stream that
  closes while writing is `ErrorCode::CLOSED`. The session calls the overload with a
  `MessageBuffer`: the buffer the message was framed in (the compactified document, or a
  header-only message's buffer), handed over. A transport that sends after the call returns keeps
  it instead of copying the bytes; the default overload writes at once, which is what TCP does.
- `peer()` names the other side for error messages: the transport, the address and, for a
  multiplexed transport, the stream (`"tcp 127.0.0.1:3145"`, `"h2 10.0.0.5:443 stream 7"`). Every
  error the provider returns has it in its message.
- `needs_session_id()` is true for a transport that carries more than one session over one
  stream; each message then has the session ID in its header, and the session rejects a message
  without it.
- `close()` closes the transport. A fiber blocked in `read_message()` must return, with an error
  or the end of the stream; the session ignores that error when it closed the transport itself.

The hooks below have defaults that TCP and HTTP use; the QUIC transport (docs/hrpc-quic.md, "The
HRPC side") overrides them:

- `new_call_id()` gives the ID of a call this side is about to make. The default returns none, and
  the session takes the next ID of its counter (even on the client, odd on the server). A
  transport that names calls by their streams returns the new call stream's ID, 0 included, and
  may wait there for the peer's credit to open one. An ID already in use in the session
  terminates (a transport bug).
- `consumed()` is called by `pop()` with each message it takes out of an input channel: the
  call, the channel, the side (`ChannelSide::CALL` for a channel of a call this side made,
  `CONTEXT` for one of a context serving the peer) and the message's framed size. A transport
  with its own flow control turns it into credit for the channel's sender. It is called on every
  transport, before the session's own credit logic. A channel message the session drops is
  reported too (its call or context is gone, the channel was closed here, or it was released with
  messages unread), so that a transport gets back as credit every byte it delivered; the
  session's own window does not count those.
- `has_channel_flow_control()`, read once when the session is made, turns the session's channel
  window off: `push()` does not wait for credit, no credit messages are sent, the receiver checks
  no window, and a credit message from the peer is `PARSE_ERROR`. TCP and HTTP return false and
  keep the window of protocol version 2.
- `has_call_flow_control()`, read once when the session is made, says the transport limits the
  peer's calls in flight itself (QUIC's call stream credit). Its default is
  `has_channel_flow_control()`. When false (TCP, HTTP) the session limits them: it sends
  `ProtocolConfig::max_concurrent_calls()` in its SESSION_START, waits in `call()` at the peer's
  limit, and parks a CALL past its own (docs/hrpc-quic.md, "Calls in flight on TCP").
- `set_events()` gives the provider the session's `TransportEvents`, when the session is made
  (and nullptr when it goes). A transport with a stream per call learns of ends that are not
  messages: the callee reset a call of this side (`transport_call_failed()`: the call fails, with
  `CLOSED`), the sender reset an input channel (`transport_channel_failed()`: `pop()` returns
  `CLOSED` once the channel is drained). The provider calls them from `read_message()`, in their
  place among the messages. `transport_closed()` (default: nothing) is for a transport that
  closes itself outside a read: TCP's write timeout. The session wakes its waiting fibers and its
  loop ends with that error if it was not reading at the time.
- `declare_channels()` tells the provider how many channels of a call the peer sends on (our
  call's input channels, before its CALL goes out; the peer's call's output channels, when its
  CALL is handled). QUIC treats a channel stream for another channel as the peer's protocol
  error (HRPC_STREAM_CREATION_ERROR).
- `refuse_call()`: the session does not run a peer's call because this side drains. True means
  the transport has told the peer (QUIC resets the call stream with HRPC_REFUSED); the default,
  false, makes the session answer with a response of `HrpcErrors::REFUSED`.
- `set_close_reason()` comes before `close()` when the session ends for a reason the peer
  should learn: `UNSUPPORTED` (the peer's protocol version), `PARSE_ERROR` (a malformed message
  the session found). QUIC closes with HRPC_VERSION_ERROR and HRPC_PROTOCOL_ERROR then.
- `peer_identity()` is the peer's certificate as this side's TLS verified it (`PeerIdentity`:
  subject, issuer, subject alternative names, SHA-256 fingerprint), and `Session::peer_identity()`
  returns it, for a handler's authorization. The default has none; QUIC has the server's on a
  client and, on a port that requires client certificates, the client's on a server
  (docs/hrpc-quic.md, "Security").

A call stays registered in its session until its response has arrived and each of its input
channels has ended (closed by the peer, closed here, or failed when the session ends), because a
transport with a stream per channel may deliver the response before the channels' last messages.
The response completes the call for `wait()`; the input channels keep delivering. A handler's
output channels that are still open when it returns are closed toward the peer then, before the
response, so that the caller's input channels always end; on TCP the closes arrive before the
response, and the call is released with it.

`HRPCSessionImpl` reads the provider in its `handle_messages()` loop and writes through it from
any fiber of the session's thread. Calls into a provider come from one thread.

### TCP's limits

The TCP provider works with `TCPLimits`, taken from the session's `ProtocolConfig`
(`TCPClientSocketConfig`, `TCPServerSocketConfig`):

| | default | past it |
|---|---|---|
| `max_message_bytes` | 64 MiB | `PARSE_ERROR`, before the body is read; the buffer starts at 1 MiB at most and doubles as bytes come |
| `message_timeout` | 10 s (0: off) | a message that has begun and gets no byte for that long closes the connection; `IO` |
| `write_timeout` | 30 s (0: off) | a write whose current piece of 256 KiB does not go out for that long (the peer does not read) closes the connection; the writer and the session fail with `IO` |
| `max_concurrent_calls` | 100 (0: off) | sent in SESSION_START; the peer's `call()` waits at that many calls without a response; a CALL past it from a peer that does not wait is parked and the read loop stops until a handler finishes (TCP, HTTP/2, HTTP/3) |
| `max_channels_per_call` | 16 each way | the session answers with `HrpcErrors::LIMIT` without running the handler (every transport) |

Between messages nothing is read-timed: an idle session stays. One reactor timer (a timerfd) per
thread looks at the thread's TCP providers every 100 ms, for the message timeout and the write
timeout; a fiber that waits with a deadline would make the fiber scheduler read the clock at
every switch, which cost about 1 us per call round trip. The provider writes one message at a
time (a fiber mutex), so messages of several fibers never interleave in the stream and at most
one writer waits on the socket. docs/hrpc-quic.md, "Limits and attack surface", says which QUIC
limits do not apply to TCP and why; "The write timeout on TCP" and "Calls in flight on TCP" there
describe the two last limits, and why the caller waits rather than the reader (the reader alone
would deadlock).

HTTP sessions take `HttpSessionOptions::max_concurrent_calls` (100) the same way; a session there
is one ordered stream of messages, as on TCP. Their writes are bounded by the HTTP layer's own
write timeout. QUIC limits calls by its stream credit (`MessageProvider::has_call_flow_control()`
is true), and the session's limit is off there.


## Server: where sessions come from

```
class Server {
    Expected<void> listen();
    Expected<PoolSharedPtr<Session>> new_session();
    Expected<void> stop(std::chrono::milliseconds drain);
};
```

`new_session()` waits for the next peer and returns a session over a new provider. `stop()` is
the graceful end on every transport: new sessions are refused (`new_session()` returns
`CLOSED`), each open session drains (section "The graceful end"), and after `drain` the sessions
still open are closed, their calls failing with `CLOSED`. TCP makes a
session per accepted connection. The HTTP/2 and HTTP/3 server makes a session per HRPC stream: the
client opens one long-lived request stream (a POST whose body does not end) and the HRPC messages
go in its DATA frames, framed by their own size field as on TCP. The provider of such a session
reads and writes that one stream; flow control of the HTTP layer sits under HRPC's own channel
windows and does not replace them.


## HTTP/2 and HTTP/3

`http.hpp` (library `HRPCHttpLib`, with `HttpLib`) carries HRPC sessions over HTTP/2, with TLS
(ALPN `h2`) or as h2c with prior knowledge, and over HTTP/3. There is no HTTP/1.1 transport: a
session needs a stream that both sides keep open, and HTTP/1.1 has one request at a time.

```
// client
LOGOS_TRY(auto connection, HttpConnection::connect_h2(address, port, h2_config));   // or connect_h3()
LOGOS_TRY(auto session, open_http_session(connection, endpoints));                  // a stream
fibers::fiber loop([&] { return session->handle_messages(); });

// server, on one reactor CPU
LOGOS_TRY(auto server, make_http_server(config, endpoints, routes));    // routes: the caller's own
LOGOS_TRY_VOID(server->listen());
LOGOS_TRY(auto session, server->new_session());                          // a session per stream
```

### Wire mapping

A session is one request stream. The client sends

```
:method POST
:path /hrpc                              (HttpSessionOptions::path)
content-type: application/x-memoria-hrpc
x-hrpc-version: 1                        (PROTOCOL_VERSION)
```

with a body that does not end, and the server answers `200` with the same `content-type` and
`x-hrpc-version`, with a body that does not end either. From then on the request body carries the
client's HRPC messages and the response body the server's, each message as on TCP: the header,
then the document, framed by the header's size field. The transport checks only that size (below
the basic header or above 256 MiB is `PARSE_ERROR`); the session validates the rest, the same way
for every transport. DATA frame boundaries mean nothing: a message may span frames and a frame may
hold several messages.

`open_http_session()` waits for the answer's head, so a wrong server shows at once: no route at
the path (404, 405) is `NOT_FOUND`; another HRPC version (400, with the server's
`x-hrpc-version`), another content type (415) or a server that takes HTTP/1.1 only (505) is
`UNSUPPORTED`; a server out of sessions (503) or a closed connection is `CLOSED`; any other status
is `IO`. Then `handle_messages()` sends the session start as on TCP.

Several sessions share one connection, a stream each, and ordinary requests go on the same
connection beside them (`connection->h2()->get()`, `h3()->request()`): an `HttpConnection` is the
`Http2Client` or `Http3Client` of `runtimes/http`, kept alive by its sessions.

### The server's side

`make_http_server()` runs an `http::Server` on the calling reactor CPU (sessions belong to one
thread) with the caller's routes and a session route (`Routes::add_session()`,
docs/http-design.md, "Session routes") at the path. The route's handler checks the two header
fields, answers 200, makes the session over a provider of its stream and queues it for
`new_session()`. Then it waits in its own fiber until the session has closed its side and no fiber
is inside the stream: the stream lives only while the handler runs. A session stream is exempt from
the request body limit and the body timeout; the limits of sessions are the server's
`SessionConfig`:

| | default | past it |
|---|---|---|
| `max_per_connection` | 16 | 503 |
| `max_per_server` (one CPU) | 4096 | 503 |
| `keepalive` | 15 s | a PING on a connection with sessions and nothing received for that long |
| `keepalive_timeout` | 10 s | HTTP/2: a PING without its ACK closes the connection |

Sessions are counted apart from requests: HTTP/2 announces `max_concurrent_streams +
max_per_connection` in SETTINGS_MAX_CONCURRENT_STREAMS and bounds request handlers and session
handlers separately; HTTP/3 gives a session's stream credit back as soon as the session starts,
so sessions never take the credit of requests. The other limits and attack protections of the
server stay as they are, the header timeout and the write timeout (a response with bytes waiting
that does not move) included.

Keep-alive. HTTP/2 sends its own PINGs (`SessionConfig::keepalive`) and closes a connection whose
PING goes unanswered for `keepalive_timeout`. HTTP/3 turns on ngtcp2's keep-alive while sessions
run; a peer that stops answering is ended by QUIC's idle timeout. `connect_h3()` sets the client's
`keep_alive` to half its idle timeout when the caller left it 0, so an idle session keeps its
connection from the client's side too.

### Closing

- A session closed by either side sends SESSION_CLOSE and ends its stream: END_STREAM on HTTP/2,
  FIN on HTTP/3. The peer's session reads the SESSION_CLOSE (or the end between messages) and ends
  its side; both `handle_messages()` return normally. HTTP/2 follows the server's END_STREAM with
  RST_STREAM NO_ERROR when the client's side is still open (RFC 9113, 8.1), so a client writing at
  that moment gets `CLOSED`.
- A side that closed waits `HttpSessionOptions::linger` (2 s) for the peer's end of the stream,
  then resets the stream, so a peer that never answers cannot hold a reader.
- A stream reset by the peer, or a connection that is lost, is `CLOSED` for the calls waiting for
  a response and for the channels; `handle_messages()` returns the `CLOSED` error with the stream
  in its message; the handlers of the peer's calls are cancelled. A stream that ends inside a
  message is `END_OF_FILE`, as on TCP.
- `HttpServer::stop(drain)` first drains the sessions (SESSION_DRAIN in their streams, section
  "The graceful end") and closes those still open after `drain`, then stops the `http::Server`
  with what is left of `drain`: GOAWAY on every connection, and each session handler is told
  (the stream's observer), closes its session if it is still open (SESSION_CLOSE, then the end
  of the stream) and returns. What is left after that is reset. Sessions that `new_session()`
  never handed out are closed, and `new_session()` returns `CLOSED` from then on.

### peer()

The transport, the address and the stream: `"h2 127.0.0.1:443 stream 5"`, `"h2c 10.0.0.5:3147
stream 1"`, `"h3 127.0.0.1:3148 stream 0"`. On the server the address is the client's, on the
client the server's. Every error the provider returns has it.

### Copies

Reading: the HTTP layer keeps a stream's received bytes in a buffer (they are its flow-control
window), and the provider copies them into the message's buffer, so a message is copied once more
than on TCP. Writing: a message of `HttpSessionOptions::owned_write_bytes` (16 KiB) or more goes to
the stream with its `MessageBuffer` (`SessionStream::write_owned()`, `Http2Stream::write_owned()`,
`Http3Stream::write_owned()`, an `http::OwnedBytes` that releases it when done); HTTP/2 copies from
it into DATA frames when the peer's window allows, HTTP/3 points nghttp3 into it until the peer
acknowledges it. A smaller message is copied into the stream's buffer: handing it over costs a
heap allocation, which is more than the copy. The benchmark below found no difference for 64 KiB
messages: the copy is a few microseconds against tens to hundreds for the rest of the message's way.

### Tests

The four HRPC test suites (normal requests, errors, streams, cancellation) and the TCP failure
tests run over every transport: `run_client_server.sh` passes `--transport tcp|h2|h2c|h3|quic` to
both programs (`hrpc_test_transport.hpp`), the server makes the test certificates for h2, h3 and
quic in a temporary directory the client trusts, and ctest runs `hrpc.reactor` (TCP),
`hrpc.reactor.h2`, `hrpc.reactor.h2c`, `hrpc.reactor.h3` and `hrpc.reactor.quic`. `hrpc_limits_test.cpp` runs
over each of them (calls in flight) and over TCP alone (the write timeout, a peer that ignores
the call limit). Over QUIC the
client also runs `hrpc_quic_test.cpp` (docs/hrpc-quic.md, step 6). `MEMORIA_HRPC_CATCH_ARGS`
passes Catch options and test specs to the client program, to run one case. For an HTTP transport the client also runs
`hrpc_http_test.cpp` against servers and broken peers of its own process: a peer that
disconnects mid-call, a stream reset mid-call by the server and by the client, a malformed frame
inside the body to the client and to the server, the server's stop with sessions open on two
connections, eight sessions on one connection, a session beside ordinary requests on its
connection. `tests/http/session_test.cpp` tests the session routes themselves.

### Benchmark

`benchmarks/hrpc_bench`: client and server in one process on one reactor CPU over loopback, best
of 5 runs, this machine (24 cores) with other builds running (load average 20 to 23):

| ns per operation | TCP | h2 (TLS) | h2c | h3 |
|---|---|---|---|---|
| call round trip, one session | 8 257 | 13 692 | 10 156 | 17 067 |
| call round trip, 4 sessions at once, per call | 6 892 | 7 756 | 5 073 | 10 859 |
| channel push, one integer | 1 013 | 481 | 437 | 582 |
| channel push, 64 KiB, buffer handed over | 10 508 | 42 658 | 23 172 | 78 622 |
| channel push, 64 KiB, copied into the stream | | 43 490 | 23 552 | 76 812 |

The 4 sessions run on 4 TCP connections and on one HTTP connection. 64 KiB pushes are 6.2 GB/s
over TCP, 2.8 over h2c, 1.5 over h2 and 0.85 over h3. An earlier run of the same binary at load
27 gave about 2.5 times these times for every line, in the same order; the table means
something only next to its own neighbours.

What makes the differences, from the structure of each path (no profile taken):

- A call round trip over HTTP costs 2 to 9 us more than over TCP. TCP writes a message from the
  calling fiber straight into the socket and reads it in the session's fiber. HTTP adds a fiber
  hop on each side and each direction: the message goes into the stream's buffer, the
  connection's writer fiber (HTTP/2) or connection fiber (HTTP/3) turns it into frames and
  writes them, and the reader fiber feeds nghttp2 or ngtcp2, which puts the body into the stream
  for the session's reader. TLS adds the record encryption both ways (h2 against h2c, 3.5 us).
  HTTP/3 adds QUIC packet encryption, a datagram per packet, and ACK frames that user space
  sends and processes.
- Small pushes are cheaper over HTTP than over TCP: TCP makes a `write()` system call per
  message, while HTTP's writer gathers the messages queued while it was busy into one 16 KiB
  write (HTTP/2) or into full packets sent with GSO (HTTP/3).
- Several sessions at once gain more on one HTTP connection (h2c 10.2 to 5.1 us per call) than on
  several TCP connections (8.3 to 6.9): their frames share the writer's writes and the reader's
  reads.
- Large pushes are bound by the bytes: over TCP the kernel's loopback copy; over HTTP also the
  copy out of the receive buffer, nghttp2's copy into DATA frames, TLS or QUIC encryption, and
  HTTP/3's packets of about 1.2 KB each with their ACKs. Handing the buffer over instead of copying
  it into the stream changed nothing that the noise shows: the copy it saves is a 64 KiB memcpy,
  a few microseconds against 23 to 79.

With QUIC, on a quiet machine (load average 2.7 to 4, best of three runs of `--rounds 5`, the
numbers of docs/hrpc-quic.md, step 6; TCP's small pushes now wait for credit, step 1):

| ns per operation | TCP | h2 (TLS) | h2c | h3 | QUIC |
|---|---|---|---|---|---|
| call round trip, one session | 7 992 | 13 151 | 10 303 | 17 214 | 20 494 |
| call round trip, 4 sessions at once, per call | 6 789 | 7 320 | 5 118 | 11 146 | 18 419 |
| channel push, one integer | 2 563 | 473 | 444 | 598 | 532 |
| channel push, 64 KiB, buffer handed over | 14 313 | 48 752 | 28 259 | 83 620 | 75 624 |
| channel push, 64 KiB, copied into the stream | | 49 793 | 28 822 | 83 491 | 75 456 |

QUIC's 4 sessions are 4 connections. A call over QUIC is a stream of its own, two packets each
way at the server against about one in and two out for HTTP/3's one session stream (the caller's
FIN after the response, and the MAX_STREAMS that returns the call's credit, with their
acknowledgements); that is its 3.3 us over HTTP/3. Pushes are cheaper than over HTTP/3: no HTTP/3
framing and no nghttp3, the same QUIC packets. Since step 11 of docs/hrpc-quic.md a call over QUIC
is one packet each way and 13.7 us, below HTTP/3's 16.0; that step has the table of every
transport with the newer rows (many calls at once, connection setup).

The write timeout, the write mutex and the call limit (docs/hrpc-quic.md, "The write timeout on
TCP", "Calls in flight on TCP") against the build before them, the same machine at load average
12 to 30, best of 5 rounds, two runs of each binary alternated; the range of the two runs:

| ns per operation | TCP before | TCP after | h2c before | h2c after |
|---|---|---|---|---|
| call round trip, one session | 7 570 to 7 608 | 7 529 to 7 583 | 9 676 to 9 679 | 9 589 to 9 625 |
| call round trip, 4 sessions at once, per call | 6 470 to 6 541 | 6 526 to 6 561 | 4 794 to 4 808 | 4 793 to 4 843 |
| channel push, one integer | 2 444 to 2 453 | 2 422 to 2 433 | 424 to 427 | 413 to 414 |
| channel push, 64 KiB | 13 245 to 13 663 | 13 451 to 13 466 | 26 995 to 27 045 | 26 869 to 30 367 |

The differences are within the noise. A write costs a mutex lock and unlock and three stores to the
watch, no clock read; a call costs two counter updates on each side; none of the bench's calls
reaches the limit.


## QUIC

`quic.hpp` (library `HRPCQuicLib`, with `QuicLib`) carries HRPC directly over QUIC, ALPN `hrpc/1`:
one session per connection, a bidirectional stream per call (the call ID is its stream ID), a
unidirectional stream per channel, whose QUIC credit is the channel's window. The design, the
wire mapping, the codes and the measurements are in docs/hrpc-quic.md (step 6).

```
// client
QuicClientOptions options;              // address, port, quic.tls (ALPN hrpc/1), session windows
LOGOS_TRY(auto session, open_quic_session(options, endpoints));
fibers::fiber loop([&] { return session->handle_messages(); });

// server on a UDP port of its own, on one reactor CPU
LOGOS_TRY(auto server, make_quic_server(config, endpoints));      // config.quic: the endpoint
LOGOS_TRY_VOID(server->listen());
LOGOS_TRY(auto session, server->new_session());                   // a session per connection

// or on an HTTP server's UDP port, beside HTTP/3
auto port = QuicSharedPort::make(options);
http_config.http3.applications.push_back(port->application());
LOGOS_TRY(auto server, make_quic_server(config, endpoints, port));
```

`peer()` is `"quic 127.0.0.1:4433"`, followed by the peer certificate's first DNS name (or its
CN) when this side verified one: `"quic 127.0.0.1:4433 node-3.cluster"`. The provider overrides
the hooks above. A malformed
preamble or frame closes the connection with the code of docs/hrpc-quic.md and ends the session
with `PARSE_ERROR`; a peer's CONNECTION_CLOSE with HRPC_NO_ERROR ends it in order, one with
HRPC_VERSION_ERROR is `UNSUPPORTED`, any other end is `CLOSED`. The limits of a session over QUIC
(call and channel credit, the reset budget, declared channels, `max_message_bytes`, the
partial-message budget, the header, message and write timeouts) are `QuicSessionOptions`;
docs/hrpc-quic.md, "Limits and attack surface", has the table with the defaults and the tests.
`QuicServer::stop()` drains as every server does, SESSION_DRAIN going on the control stream.
A cancel goes on the control stream too (CANCEL_CALL), and the CALL carries the caller's FIN, so a
call costs one packet each way (docs/hrpc-quic.md, step 11). With `options.quic.resumption` (a
`quic::QuicResumptionStore`) a new session resumes TLS with a ticket of an earlier one and skips
the Retry of a server under load with its NEW_TOKEN token; `QuicServerConfig::secret` keys a
server's tickets and tokens, so a server restarted with it takes them (docs/hrpc-quic.md, step
12).


## The graceful end

docs/hrpc-quic.md, "Graceful end", has the design and the wire format. In short:

```
Expected<void> Session::drain();             // this side serves no new calls
bool Session::is_draining();
bool Session::peer_draining();               // the peer sent SESSION_DRAIN
void Session::set_drain_listener(std::function<void()> fn);
```

`drain()` sends SESSION_DRAIN (message type 13, the limit L in the call ID field) to a peer whose
SESSION_START announced it (`ConnectionMetadata::features()`, bit 0; the protocol version stays
2), refuses the peer's calls at L and above as they arrive, and makes no new calls. A refused call
fails at the caller with `ErrorCode::REFUSED`: over TCP and HTTP it is answered with a response of
`HrpcErrors::REFUSED`, which the caller's session turns into the error, over QUIC its stream is
reset with HRPC_REFUSED. The peer that receives SESSION_DRAIN fails its calls at L and above with
`REFUSED`, refuses new ones from `call()`, lets the others finish, and runs the drain listener.
A session closes itself (SESSION_CLOSE) once no handler runs and no call of its own waits, when
either it drains or its peer does. It closes on the peer's drain too for two reasons:

- No call can be made on the session any more. A call after the close is still `REFUSED`, not
  `CLOSED`.
- The draining side's close may be lost. Over QUIC it is a CONNECTION_CLOSE, one datagram, and
  the server answers it again only within a closing period of three PTOs, about 3 ms on a
  loopback. A client that waited for it would wait out its idle timeout (review M-R7, the flaky
  "drain under loss").

An HTTP/2 client does the same after GOAWAY once its streams end. `drain_sessions()` (`reactor/hrpc/session.hpp`) is the servers' common part of `stop()`.

Tests: `tests/hrpc/hrpc_drain_test.cpp` over tcp, h2, h2c, h3 and quic (a stop with calls running,
calls made while the drain goes on, a deadline that expires, a client that drains its side, the
channel limit); the TCP wire in `hrpc_failures_test.cpp` (SESSION_DRAIN to a peer that announced
it, none to one from before it, late calls refused); the QUIC wire in `hrpc_quic_test.cpp`.


## What stays out of the transport

The provider does not look into messages beyond their size, and it never sees calls, channels or
records. The session does not know the transport: it calls the provider, and its errors carry the
provider's `peer()`. TCP's own types (`TCPClientSocketConfig`, `TCPServer::port()`) appear only in
the TCP transport's header and in the functions that make its sessions (`open_tcp_session`,
`make_tcp_server`); HTTP's (`HttpConnection`, `HttpServerConfig`) only in `http.hpp`. A session
gets the transport-neutral `ProtocolConfig` part of the configuration.


## Errors

What a failure is, for every transport (`hrpc.hpp`, `docs/error-model.md`):

- the transport's I/O: `IO`, in the chain of the session's error, with the peer;
- a malformed or unexpected message from the peer: `PARSE_ERROR`; the session ends, and
  `handle_messages()` returns the error;
- a peer with another protocol version: `UNSUPPORTED`; the session ends (QUIC closes with
  HRPC_VERSION_ERROR, and a peer's HRPC_VERSION_ERROR is `UNSUPPORTED` too);
- a call that a draining peer did not run: `REFUSED`; it may be retried elsewhere;
- an operation on a closed session or channel, or a call whose session ended before the response:
  `CLOSED`, with the reason in the message;
- a handler's error: a response of `StatusCode::ERROR` with a `MemoriaError` record
  (`ErrorType::MEMORIA`, the error's one-line chain as the description, and the Memoria error code
  in field 3, `code`). A peer from before the error model ignores the field.
  `ResponseError::to_error()` makes a Memoria error of it on the caller's side.
- misuse by local code (a channel index out of range, reading a call's response before it
  completed): terminates.
