# HRPC over QUIC

Status: accepted 2026-11-28 (owner): HRPC directly over QUIC, TCP for compatibility,
WebTransport for browsers; see "Decisions".

HRPC gets a QUIC transport of its own: its own ALPN token, QUIC streams for calls and channels,
QUIC's per-stream credit for channel flow control, and the per-CPU UDP endpoints that HTTP/3
already has (docs/http-design.md, "HTTP/3"). The TCP transport stays for networks that drop UDP
and for peers without QUIC. This document is the design of that transport and the order of work
to build it. It builds on docs/hrpc-transport.md (the transport interface), the HRPC code
(`runtimes/include/memoria/hrpc/`, `runtimes/hrpc_impl_*.cpp`, `runtimes/reactor/.../hrpc/`), the
QUIC layer in `runtimes/quic` and the HTTP/3 code in `runtimes/http/http/h3_*`.

Sources are cited inline. RFC 9000 is QUIC, RFC 9001 QUIC's use of TLS, RFC 9002 its loss
recovery, RFC 9221 unreliable datagrams, RFC 9114 HTTP/3, RFC 9297 HTTP datagrams, RFC 9250 DNS
over QUIC (DoQ), RFC 9308 the applicability of QUIC, RFC 8446 TLS 1.3. The ngtcp2 API is that of
the installed 1.16.0 headers (`/usr/include/ngtcp2/ngtcp2.h`).


## Why HRPC directly on QUIC

Three ways were compared.

(a) HRPC in one HTTP/3 stream: a POST whose body does not end, HRPC messages framed by their size
inside it (docs/hrpc-transport.md; being built on branch `hrpc/http` with the HTTP/2 variant). It
reuses the HTTP server whole: routes, Alt-Svc, the limits, `Http3Client`. All calls and channels
of a session share one QUIC stream, so a lost packet stalls every call of the session until it is
retransmitted, as on TCP. There are two layers of flow control, HTTP/3's stream window under
HRPC's channel windows, and HRPC's own window is the one with the known bug (below). It works
through anything that passes HTTP/3, and a browser could reach it with `fetch()` only if the
browser streamed request bodies over HTTP/3, which is not something to build on.

(b) HRPC directly on QUIC with its own ALPN. Each call and each channel gets its own stream, so
loss on one stalls only that one (RFC 9000, 2.2: streams are ordered each on its own, with no
order between them). Channel flow control becomes QUIC's per-stream credit, which both ends count
the same way by construction. Cancellation is RESET_STREAM and STOP_SENDING. It reuses the QUIC
half of the HTTP/3 code (endpoint, connection-ID router, forwarding, Retry, the closing and
draining periods, the write loop, the limits), which was factored out of `H3Endpoint` and
`H3Connection` first (now `runtimes/quic`, section "Refactor"); nghttp3, QPACK and the HTTP
semantics are not used. Browsers cannot open a
raw QUIC connection, so there is no browser reach. Networks that drop UDP block it as they block
HTTP/3, which is why RFC 9308, section 2, tells applications to keep a TCP fallback; the TCP
transport is that fallback.

(c) WebTransport over HTTP/3 (draft-ietf-webtrans-http3-17, November 2026, still an
Internet-Draft): an extended CONNECT opens a session, and QUIC streams tagged with the session's
ID (stream type 0x54 for unidirectional, signal value 0x41 for bidirectional, the CONNECT stream's
ID after it; sections 4.2, 4.3) carry the application. It has the stream-per-call benefits of (b)
and browser reach. It also needs SETTINGS_ENABLE_CONNECT_PROTOCOL, HTTP datagrams, capsules,
WT_MAX_DATA and WT_MAX_STREAMS flow control at the session level and a mapping of error codes into
a reserved range (sections 3.1, 4.4, 5). nghttp3 1.12 has the settings for extended CONNECT and
HTTP/3 datagrams (`enable_connect_protocol`, `h3_datagram`) but no WebTransport stream handling,
so the stream types, the session flow control and the capsules would be ours; it also cannot
send the WebTransport SETTINGS a browser requires, and the browsers speak older drafts than -17
(step 15, section "WebTransport"). The draft forbids opening a session in 0-RTT (section 3.2).
It costs more than (b) for a peer that is never a browser, and it is not final.

Memoria's HRPC peers are its own processes: cluster nodes, tools, servers. None is a browser.
That makes (b) the choice: per-stream independence, flow control done once, no HTTP layer, and
the same endpoints as HTTP/3. If a browser client is wanted later, WebTransport can carry the same
stream mapping (section "Stream mapping" below maps onto WebTransport streams one to one: a call
is a bidirectional stream, a channel a unidirectional one), so that is an addition, not a
redesign. Option (a), once it lands, stays useful where only HTTP passes.


## Sessions and connections

One HRPC session per QUIC connection. `needs_session_id()` is false, as on TCP.

- The connection already is what a session needs: one peer, one TLS identity (with mTLS, the
  peer's certificate), one CPU (the connection ID names it), one idle timeout, one close.
- Several sessions per connection would need a session ID in every stream's preamble, a session
  handshake per session, and a way to close one session without the others; HTTP/3 and
  WebTransport need that because unrelated origins share connections (draft-ietf-webtrans-http3,
  4.1 and 8). HRPC sessions do not share connections across trust domains.
- A connection costs little: the HTTP/3 server measured 60 KB in ngtcp2 for a connection with one
  large transfer, 247 KB with 100 streams (docs/http-design.md, "HTTP/3", memory).

A client that wants several independent sessions to one server opens several connections. If a
proxy ever needs many sessions over one connection, the stream preamble has room for it (a new
stream type with a session ID), and the ALPN version changes.


## Stream mapping

The recommendation is a control stream in each direction, a bidirectional stream per call, and a
unidirectional stream per channel.

Alternatives and why not:

- One bidirectional stream for the whole session is option (a) without HTTP: head-of-line
  blocking across all calls, and HRPC's own window per channel.
- One bidirectional stream per call carrying the request, the response and all of the call's
  channel messages interleaved: calls are independent, but the channels of one call block each
  other, and QUIC's credit is per stream, so the channels would still need HRPC's own window.
- A stream per channel lets QUIC's per-stream credit be the channel's window, and a slow reader on
  one channel holds back only that channel's sender. HRPC channels are one-way (a call's output
  channel is its context's input channel, `HRPCContextImpl::post_create()`), so a unidirectional
  stream fits each.

### Who opens what

HRPC sessions are symmetric: either side may call the other (the client's call IDs are even, the
server's odd, `HRPCSessionBase::next_call_id()`). QUIC's stream IDs carry the same split (RFC 9000,
2.1: the low bit is the initiator, the next bit the direction). So:

- Control stream: each side opens one unidirectional stream at once after the handshake. A second
  control stream from the peer, or a control stream that ends, is a connection error
  HRPC_PROTOCOL_ERROR (as RFC 9114, 6.2.1, does for HTTP/3's control stream).
- Call stream: the caller opens a bidirectional stream. Client calls are on client-initiated
  bidirectional streams (IDs 0, 4, 8, ...), server calls on server-initiated ones (1, 5, 9, ...).
- Channel stream: the sender of a channel opens a unidirectional stream. A call's output channels
  are opened by the caller, its input channels (the context's output channels) by the callee.

The call ID is the call stream's QUIC stream ID. It is unique in the connection, the initiator is
in it, and a channel stream names its call by it. The session takes the call ID from the
transport instead of its counter (a new hook, below). Call ID 0 becomes a valid ID (the client's
first stream); nothing in the session treats 0 as special today, but the tests should check.

### Stream preambles

Every unidirectional stream starts with a 16-byte preamble, so that messages behind it keep the
8-byte alignment `MessageHeader` has on TCP:

```
uint8_t  type;          // 0 control, 1 channel
uint8_t  reserved[1];   // zero
uint16_t channel_code;  // channel streams; zero otherwise
uint32_t reserved;      // zero
uint64_t call_id;       // channel streams: the call stream's ID; zero otherwise
```

A call stream has no preamble: every bidirectional stream is a call stream. An unknown type, a
non-zero reserved field, or a call ID that the stream's opener could not have made (a channel
stream of a call whose ID neither side could own, or a call stream ID that is not bidirectional)
is a connection error HRPC_STREAM_CREATION_ERROR. A preamble that does not arrive within
`timeouts.header` resets the stream (STOP_SENDING HRPC_STREAM_CREATION_ERROR). Which side a channel
belongs to follows from the IDs: a channel stream opened by the side that opened the call stream is
the call's output channel (today's CALL_CHANNEL_MESSAGE), one opened by the other side is the
context's output channel (CONTEXT_CHANNEL_MESSAGE). The direction is checked against the
request's declared channel counts once the call is known.

Byte order on the wire: little-endian on both transports (decision 2). Since step 1,
`MessageHeader` holds its fields in wire order and its accessors convert (`hrpc::wire` in
`runtimes/include/memoria/hrpc/common.hpp`; a no-op on x86-64), the layout is checked by static
asserts, and `tests/hrpc/hrpc_wire_test.cpp` encodes and decodes known bytes. The preamble's
fields are little-endian too.

### Framing inside a stream

Messages inside every stream keep the TCP framing: a `MessageHeader` with its size, then the Writ
document. The provider reads whole messages per stream with the same checks as
`TCPMessageProviderBase::read_message()` (a size below the basic header or above the limit is
HRPC_PROTOCOL_ERROR on the connection), and the session validates them as for every transport
(`HRPCSessionBase::validate_header()`, `extract_ctr()`). The header's call ID and channel code
are now redundant with the stream; the provider checks that they match the stream and treats a
mismatch as HRPC_PROTOCOL_ERROR. Keeping the header unchanged keeps one validation path and lets
the provider hand the session the same messages it gets on TCP. A compact header for QUIC (no
call ID, no channel code, 8 bytes instead of 16) is possible later under a new ALPN version.

### How the message types map

What the session sends and what the QUIC provider does with it:

- SESSION_START: the first message on the control stream, both ways. It still carries the
  protocol version (in the call ID field) and the channel buffer size. On QUIC the buffer size
  becomes the stream window this side advertises for channel streams (below); the negotiation
  logic in `HRPCSessionBase::negotiate()` does not change.
- SESSION_CLOSE: CONNECTION_CLOSE with HRPC_NO_ERROR (RFC 9000, 10.2). The session ends at once,
  as it does on TCP.
- SESSION_DRAIN (step 8, section "Graceful end"): a message on the control stream after
  SESSION_START. A call the drained side refuses: RESET_STREAM and STOP_SENDING HRPC_REFUSED on
  its call stream.
- CALL: opens a call stream and is the only message on the caller's side of it. Since step 11
  its FIN goes with it; before, the caller kept its side open for a cancel and finished it when
  the response had arrived (section "Cancellation and error codes").
- RETURN: the callee's only message on its sending side of the call stream, followed by FIN.
- CALL_CHANNEL_MESSAGE and CONTEXT_CHANNEL_MESSAGE: written on the channel's stream, which is
  opened by the first push or the close, whichever comes first.
- CALL_CLOSE_INPUT_CHANNEL and CONTEXT_CLOSE_INPUT_CHANNEL (the sender closed its output channel):
  FIN on the channel stream. The receiver's provider turns the FIN into the same message for the
  session, after the stream's last message.
- CALL_CLOSE_OUTPUT_CHANNEL and CONTEXT_CLOSE_OUTPUT_CHANNEL (the receiver closed its input
  channel): STOP_SENDING HRPC_CHANNEL_CLOSED on the channel stream. The sender sees its stream
  reset (RFC 9000, 3.5) and the provider gives the session the close message; the next `push()`
  returns `ErrorCode::CLOSED`, as today.
- CALL_CHANNEL_CREDIT and CONTEXT_CHANNEL_CREDIT (BUFFER_RESET before protocol version 2): not
  sent. QUIC's MAX_STREAM_DATA replaces them (section "Channel flow control").
- CANCEL_CALL: since step 11 the message itself, on the caller's control stream, and RESET_STREAM
  HRPC_CANCELLED on the call's open output channel streams. The plan was RESET_STREAM and
  STOP_SENDING HRPC_CANCELLED on the call stream; step 6 built the RESET_STREAM (section
  "Cancellation and error codes").

Every declared channel gets exactly one stream. A side that finishes (the handler returns, the
caller gets its response or cancels) without having opened a channel's stream opens it and
finishes it at once: a preamble and a FIN. The receiver then always learns that each of its input
channels ended, which it needs because the streams arrive in no fixed order. An unused channel
costs one stream ID and 16 bytes.

### Ordering: what HRPC needs and where it comes from

On TCP every message of a session arrives in the order it was sent. On QUIC only the messages of
one stream do. What HRPC relies on, and how the mapping keeps it:

- Messages of one channel in order, and the close after the last message: one stream per
  channel, FIN after the last message (RFC 9000, 2.2).
- SESSION_START before anything else: the session already rejects other messages before the
  negotiation (`handle_message()`). The provider holds call and channel streams that arrive
  before the peer's SESSION_START (bounded, below) and delivers them after it.
- CALL before the call's channel messages: a caller's channel stream may arrive before the call
  stream. The provider holds a channel stream of an unknown call without reading past its
  preamble, so its data waits under the stream's credit, until the CALL arrives. At most
  `held_streams` (default 64) streams are held per connection, each for at most
  `timeouts.header`; past either, the stream is stopped with HRPC_STREAM_CREATION_ERROR. A
  channel stream for a call that has completed (its stream closed both ways) is stopped with
  HRPC_CHANNEL_CLOSED. The WebTransport draft has the same problem for streams that arrive before
  their CONNECT and buffers them with a limit (draft-ietf-webtrans-http3-17, section 4).
- RETURN and the callee's channel messages: on TCP, messages a callee pushes before it returns
  arrive before the RETURN. On QUIC the RETURN may come first. Today `handle_return()` removes the
  call from `calls_`, and later messages for it are dropped. The session changes so that a call
  stays registered until its response has arrived and every input channel has ended; the
  response completes the call for `wait()`, and its input channels keep delivering until their
  FIN. This is also correct on TCP, where it changes nothing once every channel is sure to end:
  since step 5 a handler's output channels that are still open when it returns are closed toward
  the caller then, before the RETURN, on every transport (the QUIC rule "a side that finishes
  opens and finishes each channel stream it has not used" below, applied to the session).
- No order between different channels, or between a channel and the response. HRPC's API does not
  promise one, but code written against the TCP transport may assume it (open question: check the
  callers).

### Cancellation and error codes

QUIC application error codes are the application's to define (RFC 9000, 20.2). HRPC over QUIC
defines, as varints:

- 0x00 HRPC_NO_ERROR: an orderly close of the connection; STOP_SENDING on a stream whose data is
  no longer wanted after a normal end.
- 0x01 HRPC_INTERNAL_ERROR: this side failed (out of a resource it should have had, a bug it
  caught).
- 0x02 HRPC_PROTOCOL_ERROR: a malformed or unexpected message, framing that cannot be a message,
  a second control stream, header fields that contradict the stream. The session's
  `ErrorCode::PARSE_ERROR`.
- 0x03 HRPC_VERSION_ERROR: the peer's SESSION_START has another protocol version.
  `ErrorCode::UNSUPPORTED`.
- 0x04 HRPC_CANCELLED: the caller cancelled the call, or a side ended a call it can no longer
  serve; on the call stream and on the call's channel streams.
- 0x05 HRPC_CHANNEL_CLOSED: the receiver of a channel closed it (STOP_SENDING on the channel
  stream).
- 0x06 HRPC_STREAM_CREATION_ERROR: a bad preamble, a stream of a type or direction that is not
  allowed, a held stream past its limit.
- 0x07 HRPC_REFUSED: the call was not run and may be retried: it arrived while the server
  drains, or in 0-RTT for an endpoint that is not replay-safe and cannot be held (section
  "0-RTT").
- 0x08 HRPC_EXCESSIVE_LOAD: the peer exceeded a budget (resets, pings, held streams); closes the
  connection.
- 0x09 HRPC_MESSAGE_TOO_LARGE: a message size above the limit.

A peer that receives an unknown code treats it as HRPC_INTERNAL_ERROR on a stream and as an
error close on the connection (RFC 9250, 4.3.4, does the same for DoQ).

Cancelling a call. The caller sends RESET_STREAM HRPC_CANCELLED on its sending side of the call
stream and STOP_SENDING HRPC_CANCELLED on its receiving side, and resets or stops each of the
call's channel streams with HRPC_CANCELLED. The caller keeps the sending side of the call stream
open until the response arrives, so that the cancel reaches the callee at once whatever the
callee is doing. What ngtcp2 1.16 does (step 2, `spikes/http/quic_checks_spike.cpp`):

- A RESET_STREAM arrives through `stream_reset` with its code as soon as the packet is read, also
  when the receiver already has all of the stream's data and its FIN (ngtcp2 reports it in "Data
  Recvd"). But once the sender's FIN has been acknowledged, `ngtcp2_conn_shutdown_stream_write()`
  sends nothing (`conn_shutdown_stream_write`, `lib/ngtcp2_conn.c`:12741-12746). Had the caller
  finished its side after the CALL, a later reset of it would usually not be sent at all.
- A received STOP_SENDING has no callback (`stream_stop_sending` fires on the side that sends
  one). ngtcp2 answers it with its own RESET_STREAM carrying the peer's code and shuts the
  stream for writing (`conn_recv_stop_sending`, 7773-7869). The application sees it on its next
  write (`NGTCP2_ERR_STREAM_SHUT_WR`), or, if the stream's read side is already done, in
  `stream_close` with the peer's code once its own RESET_STREAM is acknowledged, one round trip
  later. On a bidirectional stream whose read side is open, nothing shows until the next write.

So a callee whose caller had sent FIN after the CALL would learn of a STOP_SENDING in about one
round trip without writing; with the caller's side open, the RESET_STREAM is seen at once. The
design keeps the open side and the RESET_STREAM. DoQ, whose queries fit in one packet, cancels
with STOP_SENDING only (RFC 9250, 4.3.1); HRPC handlers run long, so the callee must learn of a
cancel without writing.

On `stream_reset` of a call stream, the callee runs `HRPCContextImpl::cancel_call()` (the context's
channels close, `is_cancelled()` turns true, the cancel listener runs), resets its sending side
with HRPC_CANCELLED if the RETURN has not gone out, and resets or stops the call's channel
streams. The call's stream credit comes back when the handler has returned (as for HTTP/3's
handlers, below). On the caller, a reset of the call stream by the callee fails the call with
`ErrorCode::CLOSED` and the code's name, as a session that ends does today.

A channel stream reset by its sender (RESET_STREAM HRPC_CANCELLED) fails the receiver's input
channel: `pop()` returns `ErrorCode::CLOSED` with the reason, the case `UnboundedChannel::fail()`
covers today for a session that ends.

As built in step 6, three things differ from the text above, because the code had to keep what
the API promises on every transport:

- The caller does not send STOP_SENDING on its receiving side. `Call::cancel()` asks the callee
  to cancel; the handler sees `is_cancelled()`, its listener runs, its input channels end, and the
  response it returns still reaches the caller, as on TCP (the shared suite's "Cancel request"
  expects that response). So a cancel is RESET_STREAM HRPC_CANCELLED on the caller's sending side
  of the call stream, and on each of the call's output channel streams that is open; the caller
  keeps reading the response and its input channels. Later pushes on the cancelled call's channels
  return `CLOSED`, and closing them sends nothing.
- The reset waits until the CALL is acknowledged: RESET_STREAM drops what the peer has not
  acknowledged, ngtcp2 1.16 has no RESET_STREAM_AT, and a cancel right after the call (the suite
  does that) would otherwise drop the CALL itself, so that the callee never saw the call. The
  cancel reaches the callee at most one round trip later.
- A channel stream that the caller resets with HRPC_CANCELLED cancels its call (once) and then
  ends the channel as a close, not as a failure, as a cancel ends a context's input channels on
  TCP: a handler that reads to the end of its input then returns normally, whichever of the
  call's resets arrives first. A reset of a channel with another code fails the channel. A reset
  of our call's stream by the callee before its RETURN, or a FIN without one, fails the call with
  `CLOSED` and the code's name ("... reset call 0 (HRPC_CANCELLED)"); the session learns of both
  through `TransportEvents` (docs/hrpc-transport.md), in their place among the messages.

A handler that waits in `push()` for stream credit returns when its caller cancels (the bytes it
appended still go out).

As built in step 11, the cancel moved to the control stream, so that a call stream costs no packet
after its CALL (section "Benchmarks" and step 11 have the packet counts):

- The caller's side of the call stream ends with the CALL: the FIN is in the CALL's packet.
  `Call::cancel()` sends CANCEL_CALL, a message of only the 16-byte header with the call's ID, on
  the caller's control stream, and resets the call's open output channel streams with
  HRPC_CANCELLED as before. The caller keeps reading the response and its input channels.
- The control stream is always open and ordered, so the cancel reaches the callee at once
  whatever its handler does, and it needs no wait for the CALL's acknowledgement, which the reset
  of step 6 had (a RESET_STREAM drops what is not acknowledged, and ngtcp2 1.16 has no
  RESET_STREAM_AT).
- The control stream and the call stream are not ordered with each other, so a cancel can come
  before its CALL. The callee keeps such a cancel when the call ID is one the peer may still
  open (a peer's call stream at or above the largest seen, or one below it not seen yet, within
  the call credit given), and cancels the call when its CALL arrives. A cancel for a call that
  has completed does nothing. One that names a call the peer cannot have opened (a stream that
  is not one of the peer's bidirectional streams, or past the call credit given) closes the
  connection with HRPC_PROTOCOL_ERROR. Cancels on the control stream count against the reset
  budget, as resets of call streams do.
- A RESET_STREAM HRPC_CANCELLED on a call stream is still taken as a cancel (a peer of the step 6
  mapping, a raw test peer).

This holds for calls with channels as well as for calls without: the channels are streams of
their own and keep their resets, so every CALL carries its FIN. The ALPN token stays `hrpc/1`: no
peer of the step 6 mapping was released, and the aioquic check does not exercise cancellation. A
callee of the step 6 mapping would close the connection with HRPC_PROTOCOL_ERROR on a CANCEL_CALL
on the control stream, so the two mappings do not mix.

### Graceful end

Before step 8 the TCP transport had no drain: SESSION_CLOSE ended the session at once. The HTTP/3
server drains on `stop()` with GOAWAY (RFC 9114, 5.2). HRPC gets the same on every transport
(decision 4), built in step 8 as follows.

SESSION_DRAIN is message type 13, a message of only the 16-byte header:

```
u32 message_size = 16
u32 bits: type 13 (bits 0-5), everything else zero
u64 call_id = L     // the limit
```

The sender serves the receiver's calls with IDs below L and refuses those at L or above. L is
the largest call ID of the peer that the sender had handled when it drained, plus one (0 when it
had handled none). Call IDs of one initiator only grow, on TCP (the session's counter) and on
QUIC (stream IDs), so a call below L that has not arrived yet (QUIC: its stream is late) is
still served. On QUIC the message goes on the control stream after SESSION_START; on TCP and in
the HTTP transports' stream it goes among the other messages.

The protocol version stays 2. An old version 2 peer would take type 13 for a malformed message,
so SESSION_DRAIN is optional and announced: SESSION_START's document has a new field 2,
`features`, a bit set (`SessionFeatures`, bit 0 SESSION_DRAIN; `ConnectionMetadata::features()`),
and a side sends SESSION_DRAIN only to a peer whose SESSION_START announced it. A peer without the
field has none. An old peer that is not told still gets the rest of the drain: its late calls
are refused with a response it can read, and the session closes when the running calls have
ended. Unknown bits are ignored, so later optional messages can be announced the same way. A
peer of another version is refused as before (`UNSUPPORTED`).

A refused call is not run and may be retried elsewhere:

- On QUIC the callee resets its call stream with HRPC_REFUSED both ways (RESET_STREAM and
  STOP_SENDING, so the stream closes and its credit returns) and stops the call's channel streams
  with HRPC_REFUSED. The caller's call fails with `ErrorCode::REFUSED`, a new code of the error
  model ("the peer did not do the operation and may be asked again").
- On TCP and HTTP the callee answers with a RETURN whose response is `StatusCode::ERROR` with an
  HRPC error of `HrpcErrors::REFUSED` (code 2). Every version 2 peer reads that as an error
  response; a peer of this version turns it into a failure of the call with `REFUSED`, as on
  QUIC.
- A side that has received SESSION_DRAIN fails its own calls at L and above with `REFUSED` at
  once, and `call()` returns `REFUSED` from then on; a side that drains makes no new calls
  either.

The API (`hrpc.hpp`): `Session::drain()` begins it on this side; `is_draining()`;
`peer_draining()` and `set_drain_listener()` report the peer's drain to the application (the
listener runs once, in a fiber of its own). A draining session closes itself (SESSION_CLOSE,
HRPC_NO_ERROR on QUIC) when no handler runs and no call of its own waits for a response or for
the end of an input channel. `Server::stop(drain)`, now on every server (TCP, QUIC, HTTP), refuses
new sessions, drains each open one, waits until all have closed or `drain` has passed, and closes
the rest; their calls fail with `CLOSED` and their handlers are cancelled. The QUIC server then
waits at most the session's linger for the connections to end; the HTTP server stops its
`http::Server` with what is left of `drain` (GOAWAY).

The version refusal now closes with its own code: the session tells the provider why it ends
(`MessageProvider::set_close_reason()`), and the QUIC provider closes with HRPC_VERSION_ERROR for
`UNSUPPORTED` and HRPC_PROTOCOL_ERROR for a `PARSE_ERROR` the session found (both closed with
HRPC_NO_ERROR before), after its own SESSION_START is acknowledged. A peer that closes with
HRPC_VERSION_ERROR ends this side's session with `UNSUPPORTED`.


## Channel flow control on stream credit

### The bug in the old scheme

Fixed in step 1 (below, "On TCP since step 1"). Before it,
`ReactorHRPCOutputChannel::wait_for_lease()` waited for `batch_size_ >= batch_size_limit_`, which
is already true when `push()` called it, so it returned at once and output flow control never
waited. The predicate had to be the opposite (`batch_size_ < batch_size_limit_ || closed_`).
Fixing the predicate alone was not enough:

- The sender counts the whole framed message (`send_message()` returns `data.size()`, header and
  image), the receiver counts `doc().blob_size()` in `ReactorHRPCInputChannel::pop()`. The two
  counts drift by the header and framing of every message.
- The grant is a reset, not a credit. The receiver sends BUFFER_RESET when it has consumed half
  the window, and the sender sets its count to zero when the reset arrives. Bytes the sender
  pushed after the receiver counted are forgotten, so the sender may have up to one and a half
  windows in flight, more if resets cross pushes.
- The receiver's `UnboundedChannel` is a list without a bound; nothing but the sender's
  cooperation limits it.

### On TCP since step 1

HRPC protocol version 2 (`PROTOCOL_VERSION`, decisions 1, 2 and 5):

- Both sides count the framed size of each channel message, `message_size()`, header and
  document. The sender (`HRPCOutputChannelImpl`) keeps the bytes sent and the last credit; the
  receiver (`HRPCInputChannelImpl`) the bytes received, consumed (taken out by `pop()`) and last
  reported.
- `push()` waits while the bytes in flight, sent minus credited, are at least the window, and the
  channel is open. A message that starts below the window is sent whole, so at most the window
  less one byte plus one message is in flight; a message larger than the window goes when
  nothing is in flight. The bytes are counted before the write, because the write may suspend the
  fiber and the credit for them may be handled first.
- The grant is a credit: CALL_CHANNEL_CREDIT and CONTEXT_CHANNEL_CREDIT (type codes 10 and 11,
  BUFFER_RESET in version 1) are messages of only a header with a new optional field, CREDIT
  (bit 3 of the optional-field bits, 8 bytes after the other optional fields), the total of
  framed bytes the receiver has consumed from the channel. It is absolute, like MAX_STREAM_DATA,
  so a credit that crosses a push does not inflate the window. A credit message is a 24-byte
  header:

  ```
  u32 message_size = 24
  u32 bits: type 10 or 11 (bits 0-5), channel code (bits 8-23), optional fields 0x8 (bits 24-27)
  u64 call_id
  u64 credit       // total bytes consumed
  ```

  The receiver sends one when the bytes consumed since its last credit reach half the window.
  The sender rejects a credit that goes back or passes the bytes sent (PARSE_ERROR), and a credit
  type without the field, or another type with it, is malformed.
- The receiver enforces the window: a channel message that starts while the bytes received and
  not yet reported consumed are at least the window is the peer's fault (PARSE_ERROR). The sender
  counts at least that much as in flight, so a correct peer never trips it, and the input channel
  holds at most the window less a byte plus one message.
- The window is the session's negotiated `channel_buffer_size` (the smaller of the two sides'),
  64 KiB by default (`ProtocolConfigDefaults::CHANNEL_BUFFER_SIZE`, set per side with
  `ProtocolConfig::set_channel_buffer_size()`). Both channel ends read it when they need it, not
  when they are made: a call's channels are made before the negotiation.
- A call's output channels close when its response arrives (the peer's context and its window
  are gone), and an input channel released before it ended sends the close of the peer's output
  channel, so a sender never waits for credit that cannot come.
- A peer with another protocol version is refused with `UNSUPPORTED`
  ("... speaks HRPC protocol version 1, this side speaks version 2; the session is refused");
  a server sends its own SESSION_START first, so an old client is refused the same way.

The receiver's credit at half the window and the sender's wait at a full window cannot deadlock:
a waiting sender has a full window in flight, and a receiver that consumes it reaches half a
window since its last credit.

### On QUIC

A channel's window is its stream's credit (RFC 9000, 4.1). The receiver advertises
`initial_max_stream_data_uni` for streams the peer opens, and extends a stream's limit with
`ngtcp2_conn_extend_max_stream_offset()` by the bytes the application has taken. The sender's
provider writes a message into the stream; when the stream's credit is spent
(`ngtcp2_conn_get_max_stream_data_left()` is zero, or a write returns
`NGTCP2_ERR_STREAM_DATA_BLOCKED`), the pushing fiber waits until `extend_max_stream_data` reports
more. Unacknowledged bytes per stream are bounded on the sending side too
(`stream_output_bytes`, as `H3Stream::write()` blocks today), so a peer that acknowledges
slowly holds back only that stream.

This fixes the three problems by construction:

- Both ends count stream offsets, the same bytes, in ngtcp2 on both sides. No HRPC code counts.
- MAX_STREAM_DATA carries an absolute offset, not a reset (RFC 9000, 4.1 and 19.10), so a grant
  that crosses a push cannot inflate the window.
- The receiver holds at most the window per channel: data beyond the advertised limit is a
  FLOW_CONTROL_ERROR for the sender's connection, enforced by ngtcp2. This holds while ngtcp2's
  window auto-tuning is held: `max_stream_window` 0 (the default) or not above the window. With
  a larger `max_stream_window`, ngtcp2 doubles a stream's window at each grant sent less than
  two smoothed RTTs after the previous one, up to `max_stream_window` (step 2: 64, 128, 256,
  512, 1024 KiB in back-to-back grants), and that is then the bound.

The receiver extends credit when `pop()` takes a message out of the input channel, not when the
provider reads it from the stream; otherwise the input channel's list would grow without bound
again. So the session gets a transport hook: `pop()` calls `consumed(call_id, channel, side,
bytes)` with the message's `message_size()`, and the provider extends the stream's limit by it.
On QUIC the output channel's own window is off and the credit messages are not sent; on TCP both
stay, as step 1 made them.

When MAX_STREAM_DATA goes out (step 2): ngtcp2 sends it in the next packet once the credit not
yet advertised is more than a quarter of the stream's window, `rx.window < 4 * (unsent_max_offset
- max_offset)` (`conn_should_send_max_stream_data`, `lib/ngtcp2_conn.c`:3134-3140); MAX_DATA uses
the same rule. Extensions add up: with a 64 KiB window, extensions of 1 B, 1 KiB and 16384 B sent
nothing within 200 ms, 16385 B went in the next packet, and 4 KiB steps went out on the fifth
step as one frame of 20480 bytes. There is no timer, and a received STREAM_DATA_BLOCKED does not
trigger a frame. So `consumed()` may extend per message; ngtcp2 batches the frames, and a sender
waits at most until a quarter of the window has been consumed, which cannot deadlock because a
waiting sender has a full window unread.

What step 6 added to this:

- A message larger than its stream's window could never arrive whole under the window, since
  credit comes only with consumption of whole messages. The receiver credits the bytes of such a
  message as they arrive and counts them as a debt that the next credits of the stream pay. The
  64 KiB pushes of `hrpc_bench` take this path (64 KiB of data plus the header is over a 64 KiB
  window). Requests and responses larger than the call window do too.
- The sender's `push()` returns once its message is appended and the stream's unsent bytes fit
  in the peer's credit (`ngtcp2_conn_get_max_stream_data_left()`), and waits otherwise. So a
  stalled consumer holds its producer at the window plus one message, and the bytes unread at the
  consumer never pass the window: 64 KiB in "QUIC: a stalled consumer holds the producer at the
  stream window", where the producer stops after 60 to 80 messages of 1 KiB.
- Every byte delivered comes back as credit, also for messages the session drops: their call or
  context is gone, the channel was closed here, or it was released with messages unread
  (`MessageProvider::consumed()` is now called for those too). When a channel stream has closed,
  what it delivered and was not yet consumed goes back to the connection at once (its own credit
  no longer matters); messages still queued in a closed channel are then bounded by the channel's
  window, not by the connection's.

### Connection credit and a starvation it could cause

QUIC also has connection credit, MAX_DATA (RFC 9000, 4.1). If unread channels hold all of it, a
reader waiting for a message on another channel waits forever: the sender of that channel has no
connection credit left. The defaults rule this out: the connection window is at least the number
of channel streams the peer may have open times the per-stream window, so channels that are full
cannot exhaust it.

- `channel_window_bytes` (per channel stream, the SESSION_START buffer size): 64 KiB (decision 1;
  the TCP default since step 1).
- `max_channel_streams` (MAX_STREAMS for unidirectional streams, control streams included): 32
  (decision 1).
- `connection_window_bytes`: at least `max_channel_streams * channel_window_bytes` plus room for
  call streams, so 2 MiB plus 1 MiB.
- Call streams: `initial_max_stream_data_bidi_*` 64 KiB (requests and responses are messages of
  their own size; a larger one flows under the credit), `max_concurrent_calls` (MAX_STREAMS for
  bidirectional streams) 100.

ngtcp2's window auto-tuning is held at these sizes, as in the HTTP/3 server (`max_window`,
`max_stream_window`). The worst case a connection holds unread is the connection window, 3 MiB
with the defaults. A cluster profile with larger windows is configured for peers that need
throughput (decision 1); the rule above keeps the two in step.

### Stream credit for opening streams

A side opens a call or a channel stream only while the peer's MAX_STREAMS allows. When it does
not, `call()` and the first `push()` on a channel wait for credit, as `Http3Client::open()` does
(`extend_max_local_streams_bidi`, `_uni`). A deadlock is possible if all channel stream credit is
held by channels whose readers wait for a channel that cannot be opened. The receiver returns
channel credit when a channel stream has closed both ways, so this needs the peer to hold 32
channels open and wait on a 33rd of the same calls; the limit on declared channels per call
(below) keeps one call from doing it alone.


## Limits and attack surface

QUIC-level attacks are the endpoint's, shared with HTTP/3 (docs/http-design.md, "Limits"): Initial
floods (Retry past `retry_above_handshakes`), connection floods (`max_connections`),
amplification (ngtcp2's three-times limit), PING floods, ACK abuse, ngtcp2's glitch limits, and
the receiver's and connection fiber's fairness budgets. HRPC-specific ones and their answers:

- Call floods: the bidirectional stream credit bounds the handler fibers, as for HTTP/3's
  handlers: MAX_STREAMS grows by one only when a call's handler has returned and the caller's
  side of its stream is complete (since step 11, with the RETURN; before, when the stream had
  closed, after the RETURN's acknowledgement). A peer cannot pile up fibers by opening calls
  faster than they finish. Streams whose credit came back before they closed are at most
  `max_concurrent_calls`; past that the credit waits for the close, so ngtcp2 keeps at most twice
  the credit of the peer's call streams.
- Rapid reset (calls opened and cancelled): a budget over the peer's resets of call streams,
  `reset_burst` 1000 and `reset_rate` 33/s, each stream counted once (a stream is reset once),
  as the HTTP/3 server does; past it, CONNECTION_CLOSE HRPC_EXCESSIVE_LOAD.
- Channel stream floods: the unidirectional stream credit (`max_channel_streams`); a channel
  stream for a channel the request did not declare, or a second stream for one channel, is
  HRPC_STREAM_CREATION_ERROR on the connection.
- Held streams (channel streams before their call, any stream before SESSION_START):
  `held_streams` and `timeouts.header`, above.
- Declared channels: a request declares up to 65535 channels (`Request::validate()`). A call may
  declare at most `max_channels_per_call` (default 16) in each direction; a larger count is
  answered with an error response (StatusCode::ERROR, an HRPC error record) without running the
  handler.
- Message size: before step 7 the provider allocated a message's buffer from its header
  (`MESSAGE_SIZE_LIMIT`, 256 MiB), so a peer could make this side allocate 256 MiB per stream
  before sending any of the body. A message larger than `max_message_bytes` (default 64 MiB, at
  most `MESSAGE_SIZE_LIMIT`) is HRPC_MESSAGE_TOO_LARGE, and the buffer grows with the bytes
  (below). Later, reading large messages into chunks instead of one buffer would remove the
  copies of the growth (docs/http-design.md, "Application buffers inside callbacks").
- Slow peers: a call stream whose CALL is not complete within `timeouts.header`, a response or
  channel data the peer does not acknowledge for `timeouts.write`, reset with HRPC_CANCELLED.
  Idle sessions end by QUIC's idle timeout (RFC 9000, 10.1), which for long-lived sessions the
  client keeps alive with PINGs below the server's PING budget.
- RFC 9000, 21.9, lists further peer denial-of-service vectors (many small stream frames, padding,
  frames that cause state changes); ngtcp2's glitch limits cover them as for HTTP/3.

### As built (step 7)

The limits of a session over QUIC (`QuicSessionOptions`, both sides; the QUIC-level ones are the
endpoint's `QuicConfig`), with the test of each in `tests/hrpc/hrpc_quic_test.cpp`:

| Limit | Default | Past it | Test ("QUIC limits: ...") |
|---|---|---|---|
| `max_concurrent_calls` (bidirectional credit, back with the RETURN once the caller's side of the stream is complete) | 100 | the peer cannot open a call stream | a call-stream flood: 40 calls over a credit of 4, at most 4 handlers at once, every call answered |
| `reset_burst`, `reset_rate` (QuicConfig) | 1000, 33/s | CONNECTION_CLOSE HRPC_EXCESSIVE_LOAD | cancelled calls: with 20 and 1/s, closed after 20 to 60 resets |
| `max_channel_streams` (unidirectional credit) | 32 | the peer cannot open a channel stream | channel streams past the credit: with 3, the third does not open |
| declared channels | the request's counts | HRPC_STREAM_CREATION_ERROR on the connection | undeclared channel streams, before and after the CALL |
| `max_channels_per_call` | 16 each way | error response HrpcErrors::LIMIT, not run | `hrpc_drain_test.cpp`, every transport |
| `max_message_bytes` | 64 MiB | HRPC_MESSAGE_TOO_LARGE before any allocation | huge declared sizes, second section |
| first buffer of a message | its window and 4 KiB | grows by doubling as bytes come | huge declared sizes: 20 headers of 32 MiB hold at most 20 windows |
| `partial_message_bytes` | connection window and 1 MiB (4 MiB) | the message waits, at most its window received | huge declared sizes (one in, 19 wait); six 2 MiB requests over a 3 MiB budget, all arrive |
| `held_streams`, `header_timeout` | 64, 10 s | STOP_SENDING HRPC_STREAM_CREATION_ERROR | the step 6 tests |
| `header_timeout` for a CALL | 10 s | the call stream stopped and reset, HRPC_CANCELLED | a CALL that does not complete |
| `message_timeout` | 10 s | the stream stopped with HRPC_CANCELLED; a channel fails, a response fails its call | a message that stops coming; a stalled consumer is not timed out |
| `write_timeout` | 30 s | the stream reset with HRPC_CANCELLED; a channel closes, a call fails | a reader that never gives credit |

How the budget and the buffer work. A message's buffer is allocated after its header: at most
its stream's window and 4 KiB (a message of a window's data and its header takes one
allocation), then doubled as its bytes arrive, up to its size. So a size field alone costs at
most a window per stream, and what a stream has received bounds its buffer; a stream receives
at most its window before the session consumes (ngtcp2 enforces the credit). The exception is a
message larger than its window, which could never arrive whole under it: its bytes are credited
as they arrive (step 6). That credit ahead is what the partial-message budget bounds. Each
message counts its declared size from its header until the session takes it from
`read_message()`; a message whose size would pass the budget gets no credit ahead and waits,
in order, until others are taken; when nothing is in the budget, one message is let in
whatever its size, so a single message up to `max_message_bytes` always gets through. A message
of at most its window never needs the budget to complete. Per stream, then: a buffer of at most
the window while it waits, the message's size while it is in the budget; per connection: the
budget, or one message of `max_message_bytes`, plus the windows.

The message timeout counts only while the peer surely may send: the stream and the connection
have credit left by this side's count. ngtcp2 advertises an extension only once more than a
quarter of the window is unadvertised, and has no getter for what it advertised, so a peer within
a quarter window of this side's limit counts as blocked. A consumer that stalls therefore never
times out its producer ("a consumer that stalls is not taken for a slow peer", with a 100 ms
timeout and a 500 ms stall). A peer that stops within that quarter window holds at most a window
per stream, as an open channel that sends nothing does.

The write timeout looks at a stream with bytes not yet acknowledged: when neither a byte went out
nor an acknowledgement came for `write_timeout` (the peer's window stays shut), the stream is
reset. A channel's sender sees its push fail with `CLOSED`; a callee whose response does not
move gets its handler's fiber back.

On TCP the same abuse is refused where it applies (`ProtocolConfig`, `TCPLimits`):

- `max_message_bytes` (64 MiB), checked before anything is allocated; the buffer starts at
  1 MiB at most and doubles as the bytes arrive. Test: "TCP: a message above the configured size
  ends the session before its body is read" (`PARSE_ERROR`), "an idle session is not timed out,
  and a large message arrives whole" (5 MiB).
- `message_timeout` (10 s): a message that has begun and gets no byte for that long closes the
  connection; the session ends with `IO`. Between messages nothing is timed. A reactor timer
  (a timerfd) per thread looks at its providers every 100 ms. Test: "a message that stops
  coming ends the session after the message timeout" (a header of 60 MiB and 10 bytes, 300 ms).
- `write_timeout` (30 s, 0: off): below, "The write timeout on TCP".
- `max_concurrent_calls` (100, 0: off): below, "Calls in flight on TCP". It applies to HTTP/2
  and HTTP/3 sessions too (`HttpSessionOptions::max_concurrent_calls`).
- `max_channels_per_call`: the session's, the same on every transport.

What does not apply to TCP: the channel and held-stream credit, the reset budget and the
partial-message budget. One connection carries one stream of messages read one at a time, so
there is no stream to hold, reset or stop, and one partial message at a time, bounded by
`max_message_bytes`.

### The write timeout on TCP

A peer that stops reading fills the kernel's socket buffers, and this side's writer then waits
in `send()` for as long as the peer likes. The TCP provider bounds that wait as the HTTP server
bounds its writes: a deadline per connection for the write in progress, looked at by the same
reactor timer as the message timeout, which closes the socket when it has passed. No fiber waits
with a deadline and no clock is read on a write (docs/performance-round.md, "A clock read per
fiber switch").

- A message is written in pieces of at most 256 KiB (`TCPLimits::WRITE_PIECE_BYTES`); a smaller
  message is one write, as before. Each piece begun adds one to the watch's sequence number.
- Each tick the timer compares the sequence number with the one it saw last. A new number
  restarts the deadline at that tick; the same number for `write_timeout` closes the connection.
  So the timeout is the time a piece of 256 KiB takes, give or take a tick: a peer that reads
  at all (more than 256 KiB per timeout, 8.7 KB/s with the default) is not timed out, however
  long the message.
- The blocked writer returns and fails with `IO` ("... read nothing of what this side wrote for
  N ms; the connection is closed"); so do the writers queued behind it and later writes. The
  session's read loop gets the same error from its read, or, if it is not reading at the time
  (it waits for a handler slot, below), from `TransportEvents::transport_closed()`; the session
  ends with `IO`, its calls fail and its handlers are cancelled.
- Writes are serialized by a fiber mutex in the provider. Before, every fiber wrote into the
  socket directly: two writers that both waited for the socket could interleave their bytes in
  the stream, and a fifth fiber waiting on one socket terminated the process (the reactor's
  `SocketIOMessage` takes at most four waiters, `MAX_WAITERS`). Eight handlers answering a peer
  that did not read hit that abort; now one writer waits on the socket and the others on the
  mutex.

Tests (`tests/hrpc/hrpc_limits_test.cpp`, over TCP, a raw socket as the peer, a timeout of
300 ms): "a peer that never reads fails the writer after the write timeout, and the session
ends" (a request of 32 MiB, more than both sides' socket buffers: `call()` fails with `IO` after
0.3 to 0.8 s, the loop ends with `IO`); "handlers that answer a peer that never reads write one
at a time and fail after the write timeout" (eight responses of 4 MiB, the peer then reads whole
frames up to where the connection was closed); "a peer that reads slowly is not timed out" (a
request of 24 MiB read 256 KiB every 25 ms, 2.6 s in all, answered).

### Calls in flight on TCP

On QUIC a call is a stream, and the peer cannot open more call streams than this side's
bidirectional credit allows (`max_concurrent_calls`, 100). TCP had no such limit: a peer could
send calls faster than they finished, each running a handler fiber. HTTP/2 and HTTP/3 sessions
are one ordered stream of messages too, read by the same loop, and had none either.

The decision was backpressure, no refusals: past a configurable number of handlers per session
(`ProtocolConfig::max_concurrent_calls()`, 100 by default), the read loop stops reading, so that
TCP's flow control slows the peer. Stopping the read loop alone deadlocks. Everything comes in
one ordered stream: responses, channel messages, channel credit and cancels for the running
calls are behind the CALL that waits. A handler that waits for channel data from the peer (an
input channel, or credit for its output channel), or for the response of a call it made to the
peer, can then never finish, and the read loop waits for it to finish. The peer cannot help: its
fibers push channel data that sits in the stream after the CALL. QUIC does not have this problem
because the calls, the channels and their credit are separate streams and the waiting happens
in the sender's `call()`, before the CALL is sent. Parking more CALLs and reading on does not
resolve it either: the data a handler needs may be behind any number of CALLs, so the parked
CALLs are unbounded, which is what the limit was for.

The resolution is QUIC's: the caller waits, not the reader.

- Each side sends its limit in its SESSION_START, a new optional field of `ConnectionMetadata`,
  `max_concurrent_calls` (code 3, an integer of at least 1; absent: no limit). The field is
  sent only when the transport has no call credit of its own
  (`MessageProvider::has_call_flow_control()`, false for TCP and HTTP, true for QUIC by its
  default, which follows `has_channel_flow_control()`) and the limit is not 0.
- A side whose peer sent a limit counts its calls sent whose RETURN has not arrived
  (`calls_in_flight()`). `call()` waits for the negotiation, then, at the limit, until a RETURN
  arrives or a drain refuses the call; it counts the call before anything can suspend the fiber.
  Every CALL gets one RETURN on these transports (a handler's response, an error response for
  a missing endpoint or too many channels, a refusal while draining), also when the call was
  released or cancelled here, so the count comes back down. A failed send gives the slot back.
- The receiver counts its running handlers and frees a handler's slot after the handler has
  returned and its output channels have ended, before the RETURN is written. So at every moment
  the receiver's running handlers, CALLs read less slots freed, are at most the sender's calls in
  flight, CALLs sent less RETURNs received: a CALL is read after it is sent, and a RETURN is
  received after its slot was freed. A peer that waits for its limit never makes the receiver
  run more handlers than the limit, and the receiver never has to stop reading for it.
- The read loop keeps the backpressure for a peer that does not wait (one from before the
  field, or a broken or hostile one): a CALL past the limit gets its context, is parked, and the
  loop reads nothing until a handler finishes, then runs the parked call and reads on. At most
  one CALL is parked. Such a peer can deadlock its own session as described above, when a
  running handler needs data the peer sent after the parked CALL; the session then holds the
  limit's handlers, one parked call and its socket, what any peer can hold by opening calls and
  sending nothing. A session that ends while a call is parked drops it without running it.

With the caller waiting, a deadlock needs the caller itself to depend on a call beyond the limit:
a fiber that makes call 101 and only afterwards sends the data that call 1 waits for. That
deadlocks on QUIC as well, with any limit; data sent by other fibers, or by the same fiber
before its next `call()`, always gets through.

Tests (`tests/hrpc/hrpc_limits_test.cpp`):

- "Calls in flight: 1000 pipelined calls over a limit of 4 run at most 4 at once, all answered",
  over tcp, h2, h2c, h3 and quic (QUIC: its own credit of 4). Over TCP and HTTP the client also
  sees the server's limit, 4, and never more than 4 calls in flight.
- "Calls in flight: handlers that wait for channel data sent after later calls all finish", over
  every transport: the deadlock case. Sixteen calls, each handler waiting for one message on its
  input channel, the data pushed 20 ms after each call by a fiber of its own. With the
  receiver-only backpressure (the client ignoring the limit) the test hangs: the fifth CALL is
  parked with the data of the four running calls behind it. With `call()` waiting it finishes.
- "TCP: the session start carries the call limit, and a peer that ignores it is held back": a
  raw peer sends 40 calls at once against a limit of 4; at most 4 handlers run, all 40 are
  answered.
- "TCP: a call limit of 0 is off: none in the session start, every call runs at once" (12 calls,
  12 handlers at once).


## Datagrams

RFC 9221 adds DATAGRAM frames: unreliable, not retransmitted, congestion-controlled, not counted
against stream or connection flow control (RFC 9221, 5.3 and 5.4), each within one packet. ngtcp2
1.16 has them (`max_datagram_frame_size` in the transport parameters, `ngtcp2_conn_writev_datagram`,
the `recv_datagram`, `ack_datagram` and `lost_datagram` callbacks).

No HRPC message type should be unreliable. Calls, responses, closes and cancels change state on
both sides; a lost one leaves a call that never completes. Channel messages are Writ documents of
any size under flow control, and a channel's contract is ordered and reliable delivery. Keepalive
is QUIC's PING, not an HRPC message.

The recommendation: `max_datagram_frame_size` 0 (datagrams off), and no use of datagrams now. If
an application wants a lossy channel (telemetry, positions, heartbeats where only the latest
value counts), it can be a new channel kind declared in the request, carried in DATAGRAM frames
that begin with the call stream ID and the channel code, as RFC 9297, 2.1, prefixes HTTP
datagrams with a quarter stream ID. Such a channel has no flow control (RFC 9221, 5.3), only
congestion control, and messages up to the datagram size, so the receiver drops what it cannot
take. That is a feature to add when an application asks for it.


## 0-RTT and session tickets

Resumption first. A client that keeps the server's session ticket resumes with a PSK handshake:
one round trip as before, but no certificate chain, no signature and no certificate verification
on either side. HRPC clients reconnect often (docs/http-design.md, "Next: HRPC over HTTP/3"), and
cluster peers with mTLS save the most. The server side is there: `TlsContext::server()` uses
stateless tickets with the session cache off. What is missing: the client keeps the ticket
(OpenSSL's new-session callback) and the server's transport parameters with it, and tickets made
on one CPU or by one process must decrypt on another (the ticket key derived from a configured
secret, as the connection-ID and token keys are, plus rotation, already on the list in
docs/http-design.md, "Ours to write regardless"). NEW_TOKEN (RFC 9000, 8.1.3;
`ngtcp2_conn_submit_new_token`) lets a returning client skip the Retry under load; it comes with
resumption.

0-RTT sends calls with the client's first flight, before the handshake completes. In ngtcp2 1.16
the client stores the server's transport parameters with
`ngtcp2_conn_encode_0rtt_transport_params()` and sets them on the next connection with
`ngtcp2_conn_decode_and_set_0rtt_transport_params()`; the server sees 0-RTT stream data with
`NGTCP2_STREAM_DATA_FLAG_0RTT`; a rejection discards the client's streams
(`ngtcp2_conn_tls_early_data_rejected()`, after which the client resends). On the TLS side, QUIC
requires `max_early_data_size` 0xffffffff in tickets that allow 0-RTT (RFC 9001, 4.6.1); ngtcp2's
OpenSSL example server sets `SSL_CTX_set_max_early_data(ssl_ctx, UINT32_MAX)` and
`SSL_OP_NO_ANTI_REPLAY` (`examples/tls_server_context_ossl.cc` in ngtcp2 v1.16.0), and OpenSSL 3.5
has `SSL_set_quic_tls_early_data_enabled()` for third-party QUIC stacks
(`doc/man3/SSL_set_quic_tls_cbs.pod`). libngtcp2_crypto_ossl maps OpenSSL's early protection
level to ngtcp2's 0-RTT level but does not enable early data itself (`crypto/ossl/ossl.c`). That
0-RTT works end to end with our OpenSSL 3.5 build is unverified; it is the first thing the 0-RTT
step checks.

The risk is replay. 0-RTT data can be captured and sent again to the same or another server
(RFC 8446, section 8 and appendix E.5; RFC 9001, 9.2). OpenSSL's anti-replay keeps single-use
tickets in the server's session cache; ours is off (the cache is shared by all threads under a
lock), and the example server turns anti-replay off too. So the protection must be HRPC's, and RFC
9001, 9.2, requires an application protocol to say what may go in 0-RTT. The rule for HRPC:

- An endpoint is registered as replay-safe or not (`EndpointRepository::add_handler()` gets a
  flag; the default is not). Replay-safe means that running the call twice has the effect of
  running it once: reads, lookups, idempotent writes keyed by the caller.
- The client sends a call in 0-RTT only when the caller asks for it on that call (a call option)
  and only before the handshake completes; everything else waits for 1-RTT. SESSION_START goes in
  0-RTT (it changes nothing). Channel data may go in 0-RTT only for a call that does.
- The server runs a 0-RTT call at once only if its endpoint is replay-safe. A call to any other
  endpoint that arrives in 0-RTT is held until the handshake completes, and then runs. Holding is
  safe: a replayed flight never completes the handshake, since the attacker cannot produce the
  client's Finished, so a held call from a replay is dropped with the connection. RFC 9250, 4.5,
  allows the same choice for DoQ (queue until the handshake completes, or refuse). Held 0-RTT
  calls count against `held_streams`; past it they get HRPC_REFUSED.
- Replay of replay-safe calls still costs the server work. 0-RTT is off by default
  (`zero_rtt = false`), and the server may refuse it under load (no early data in new tickets,
  or rejection) as it sends Retry.

Recommendation: resumption and NEW_TOKEN in the main line of work; 0-RTT after it, off by
default, with the replay-safe flag, for clients where the saved round trip matters. Inside a
cluster, where peers keep sessions open, 0-RTT has little to win.

### As built (step 12)

Resumption and NEW_TOKEN are in QuicLib, for HTTP/3 and HRPC alike; 0-RTT stays off and
unbuilt (decision 9): tickets allow no early data (`max_early_data` 0), and the client never sets
the 0-RTT transport parameters.

Ticket keys (`tls.cpp`, `TlsServerConfig::ticket_rotation`, default 12 h). A server context makes
stateless TLS 1.3 tickets with OpenSSL's ticket key callback. The keys of rotation period p (the
system clock's milliseconds since the epoch divided by the rotation's, `tls_ticket_period()`) come
from a 32-byte secret:

```
name    = p (8 bytes, big-endian) | HMAC-SHA256(secret, "memoria ticket name" | p)[0..8]
aes key = HMAC-SHA256(secret, "memoria ticket aes" | p)      AES-256-CBC, a random IV per ticket
mac key = HMAC-SHA256(secret, "memoria ticket mac" | p)      HMAC-SHA256
```

- The secret of a QUIC connection is its port's: `QuicRouter::ticket_secret()`, SHA-256 of
  "memoria quic tickets" and the router's secret, beside the connection-ID key, the Retry key
  and the NEW_TOKEN key, each from the same secret with a label of its own. Every CPU of a port
  takes every ticket of it, and so does another process with the same configured secret
  (`QuicServerConfig::secret` for HRPC's own port; a group's routers share theirs). The
  connection sets it on its SSL object (`set_ticket_secret()`); the context's other connections
  (TLS over TCP) use a random secret the context makes.
- A ticket's name carries its period in clear; the server takes it while its period is the
  current one or the one before, and checks the name's tag, so a ticket of a rotated-out key or of
  another secret is not decrypted: OpenSSL makes a full handshake, with no alert and no failure
  counted. A ticket is good for one to two periods by its key, and its lifetime (OpenSSL's
  session timeout, the hint sent to the client) is two periods, so no client keeps a ticket
  longer than some server could take it.
- Every taken ticket is renewed (the callback returns 2): OpenSSL sends tickets after a resumed
  TLS 1.3 handshake only then, and a client uses each ticket once (RFC 8446, C.4). Without it the
  second resumption of a client found no ticket.
- The session ID context of a server context is SHA-256 of whether it checks client certificates,
  its ALPN list and the contents of its `client_ca_file`. OpenSSL resumes only a session of the
  same context, so a ticket of the public port does not resume on the cluster port even with one
  secret for both, and the cluster port asks for a certificate. A resumed session keeps the
  client's verified certificate (OpenSSL keeps it in the session), so the identity of step 10 is
  the same on a resumed session.

The client's store (`resumption.hpp`, `QuicResumptionStore`, `QuicClientConfig::resumption`):

- Kept by the server's name (SNI), its port and the client's own certificate
  (`TlsContext::certificate_id()`, SHA-256 of its DER form, "" for none): a ticket resumes the
  identity it was made with, so another certificate does not get it.
- Per server up to 4 tickets (OpenSSL's server sends two per handshake), the newest taken first;
  each with the server's transport parameters of its connection
  (`ngtcp2_conn_encode_0rtt_transport_params()`), which 0-RTT will set before a handshake and
  resumption does not need; and the server's latest NEW_TOKEN token. 256 servers, the least
  recently used going first. A ticket expires by its lifetime from when it came. A mutex guards
  it, held without a fiber switch, so connections on any CPU share one store.
- A connection takes a ticket and the token when it starts (`SSL_set_session()`,
  `ngtcp2_settings::token`), and its new-session hook (OpenSSL's new-session callback, through an
  SSL ex-data slot, `set_session_hook()`) and `recv_new_token` put what the server sends back.

NEW_TOKEN (`QuicConfig::new_token_lifetime`, default 1 h): after the handshake the server sends a
token made by `ngtcp2_crypto_generate_regular_token()` with the port's NEW_TOKEN secret: the
client's IP address (not its port, which a NAT changes) and the time, sealed with AES-128-GCM;
magic byte 0x36, apart from Retry tokens (0x02, another key). An Initial with such a token that
verifies within its lifetime is a validated address (`NGTCP2_TOKEN_TYPE_NEW_TOKEN`): no Retry
under load, no amplification limit. A token that fails (expired, from another address, forged)
counts as none (RFC 9000, 8.1.3), so a server under load answers with a Retry; a failed Retry
token still closes with INVALID_TOKEN. A server with Retry off sends no token. OpenSSL 3.5's
ClientHello is 1,518 bytes here (its default key shares include X25519MLKEM768), two Initial
datagrams, and the endpoint judges each, so a refused token is counted, and answered with a
Retry, twice per connection.

What shows that it happened: `SSL_session_reused()` on both sides
(`QuicClientStats::resumed`, `QuicSessionStats::tls_resumed`, `QuicStats::resumed_handshakes`),
the client's offered ticket, Retry packets taken and token sent, the server's tokens sent, taken
and refused (`new_tokens_sent`, `new_tokens_taken`, `invalid_tokens`).


## Connection migration and CPU affinity

The HTTP/3 connection-ID scheme carries over unchanged: 16-byte IDs, AES-128 of the owner CPU,
random bytes and four zero bytes, keyed from the group's secret (docs/http-design.md, "Connection
IDs and forwarding"). The endpoint finds any connection's CPU from its ID, forwards packets that
the kernel's REUSEPORT hash delivers to another CPU, and bounds what is in flight. Nothing in it is
HTTP-specific, and it is the shared endpoint's now (`QuicEndpoint`, section "Refactor").

Everything of a session stays on the CPU that accepted it: ngtcp2's state, the provider, the
session, its handlers (`run_async()` posts on the session's thread), its memory (the CPU heap,
docs/memory-design.md). Forwarding moves packets, not sessions.

What differs for HRPC is duration. An HTTP client that migrates is forwarded for the rest of a
short connection; an HRPC session lives for hours, and every packet of a client whose address
changed crosses CPUs: a copy, a reactor message, a fiber, a remote free. That makes routing in the
kernel worth doing for HRPC (docs/http-design.md, "Next: HRPC over HTTP/3"): a program attached
with `SO_ATTACH_REUSEPORT_EBPF` picks the owner's socket from the destination connection ID before
any CPU reads the packet. The CPU number is encrypted in the ID, so the program cannot read it
directly. Two ways:

- A BPF hash map from connection ID to socket index, filled by the endpoint when it adds and
  removes IDs (`add_cid`, `remove_cid`), read by the program, with
  `bpf_sk_select_reuseport()` over a `REUSEPORT_SOCKARRAY`. The cost is a map update per ID,
  at most 8 IDs per connection at a time (`active_connection_id_limit`). Packets whose ID is not
  in the map (Initials, unknown IDs) fall back to the hash, and the user-space forwarding stays
  for them and for races.
- Decrypting the ID in the program. Whether the kernel's BPF crypto functions are available to
  `sk_reuseport` programs was not checked; the map does not need them.

Recommendation: the map, after HRPC over QUIC works, when the benchmark shows forwarding in long
sessions. Until then the user-space forwarding is correct, only slower.

Migration itself needs no HRPC code: ngtcp2 validates the new path (RFC 9000, 9), and the HTTP/3
tests already move clients during transfers and across CPUs. The ngtcp2 1.16 behaviour found
there (a NAT rebinding followed within seconds by an active migration gets
CONNECTION_ID_LIMIT_ERROR) applies here too; the tests use one or the other. Cluster peers on
fixed addresses do not migrate; the server could set `disable_active_migration` for them, which
still allows NAT rebinding (RFC 9000, 9). There is no reason to.

Placing a session on a chosen CPU (the CPU that owns the shard a client mostly calls, the
`ShardID` header field) is not possible with QUIC alone: the server can issue connection IDs that
name another CPU, but the connection's state lives where it was created. Moving a connection
between CPUs (its ngtcp2 state, TLS, fibers) is a separate design (open question).


## Security

- TLS 1.3 always: QUIC carries TLS 1.3 only (RFC 9001, 4.2), and `SSL_set_quic_tls_cbs()` sets
  the minimum version to TLS 1.3 itself. HRPC over QUIC has no plaintext mode; local testing uses
  test certificates, as the HTTP/3 tests do.
- ALPN: `hrpc/1` (a private token; no IANA registration is needed for private use, RFC 7301,
  section 6, sets up the registry for interoperable ones). The server refuses a client that
  offers none of its tokens with the no_application_protocol alert (RFC 9001, 8.1): the
  endpoint's ALPN selector takes only tokens with a registered application, and a client that
  offers no ALPN at all is closed with the same alert when the handshake completes (section
  "Refactor", as built). The digit is the version of the mapping
  in this document (preambles, stream roles, error codes). HRPC's own `PROTOCOL_VERSION`, in
  SESSION_START, stays the version of the messages; a peer with another one gets
  HRPC_VERSION_ERROR. A change to the mapping is a new token (`hrpc/2`); a server may offer
  several, in its order of preference.
- One port for HTTP/3 and HRPC: the endpoint can serve both on one UDP port, the ALPN choosing
  the application after the ClientHello is read (section "Refactor"). The connection is created
  before the ALPN is known; ngtcp2 allows the server to set its transport parameters after the
  ALPN is chosen and before the handshake keys are installed
  (`ngtcp2_conn_set_local_transport_params()`), so each application gets its own stream limits
  and windows. Step 2 confirmed it: called from OpenSSL's ALPN callback, which runs inside
  `ngtcp2_conn_read_pkt()` while the ClientHello is processed, it returns 0, the client sees the
  new stream counts and windows, and the server enforces them; after the handshake it returns
  `NGTCP2_ERR_INVALID_STATE`. The values are committed in
  `ngtcp2_conn_install_tx_handshake_key()` (`lib/ngtcp2_conn.c`:10930-10949). The call replaces
  the whole struct, `original_dcid` and the stateless reset token included, so the application
  starts from a copy of `ngtcp2_conn_get_local_transport_params()`. The application is therefore
  chosen in the ALPN callback, not in `handshake_completed`. Built in step 4: the client sees
  the chosen application's parameters (`quic_alpn_dispatch`).

- mTLS for cluster peers: the cluster's server context requires a client certificate
  (`SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT`) and verifies it against the cluster's
  trust anchors, loaded at startup as `TlsContext` loads them now. The verified peer identity
  (the certificate's subject alternative names) is part of the session: `peer()` names it in
  errors (`"quic 10.0.0.5:4433 node-3"`), and handlers get it from the context for authorization.
  A client context presents its certificate and verifies the server's name as today. Client
  certificates are requested per TLS context, so the simplest arrangement is a separate endpoint
  (UDP port) for the cluster with an mTLS context, and the public HRPC and HTTP/3 port without
  client certificates (decision 6).

### As built (step 10)

- The server's context: `TlsServerConfig::client_ca_file`, the cluster's trust anchors (PEM),
  loaded when the context is made. With it the context asks every client for a certificate
  (`SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT`, the anchors' names in the
  CertificateRequest) and verifies it for client authentication (`X509_PURPOSE_SSL_CLIENT`: an
  extended key usage, if the certificate has one, must allow clientAuth).
  `TlsContext::requires_client_certificate()`. The cluster port is a `QuicServer` of its own
  with such a context; the public port's context has no `client_ca_file`.
- The client's: `TlsClientConfig::certificate` (chain and key, PEM); `TlsContext::has_certificate()`.
  The client verifies the server's name and chain as before.
- The identity: `quic::tls_peer_identity(SSL*)` reads a verified peer certificate (none when
  there is none or it did not verify): subject and issuer (RFC 2253), the subject alternative
  names as OpenSSL prints them ("DNS:node-3.cluster", "IP Address:127.0.0.1",
  "URI:spiffe://memoria/node-3"), and the SHA-256 fingerprint of the DER form in hex. The HRPC
  provider takes it in `handshake_completed`, on both sides, and gives it to the session:
  `Session::peer_identity()` (`Optional<PeerIdentity>`, with `name_of("DNS")` and
  `display_name()`), and a handler reads `ctx->session()->peer_identity()`. `peer()` gets the
  display name: `"quic 127.0.0.1:4433 node-3.cluster"`. On the public port the server's sessions
  have no identity; the client always has the server's.
- Rejections. The server's TLS sends the alert, as CONNECTION_CLOSE with CRYPTO_ERROR 0x100 plus
  the alert, and counts a TLS failure (`QuicStats::tls_failures`, reported to the host): no
  certificate is certificate_required (116), another CA unknown_ca (48), an expired certificate
  certificate_expired (45), a certificate for serverAuth only unsupported_certificate (43). In
  TLS 1.3 a client's handshake completes before the server has checked its certificate, so the
  client would see the refusal only on its first read. A client that presents a certificate
  therefore waits for the server's HANDSHAKE_DONE (`QuicClientConfig::wait_confirmed`, set by
  `open_quic_session()` when the context has a certificate; one round trip more before the first
  call), and `open_quic_session()` fails with `ErrorCode::TLS`: "the server refused the TLS
  handshake: alert 48 (unknown CA)". A client without a certificate does not wait unless told,
  and its session ends with `TLS` and the same text (`QuicClientConnection::tls_alert()`).
- Tests (`tests/hrpc/hrpc_quic_mtls_test.cpp`, `[mtls]`, in `hrpc.reactor.quic`), with a cluster
  CA, another CA and their certificates made when the tests start in a temporary directory that
  is removed after them: an accepted cluster peer, whose identity the handler, the server's
  session and `peer()` see, while the client sees the server's (subject, names, fingerprint
  checked against the certificates); no certificate, both with and without waiting for the
  confirmation (alert 116); another CA (48), expired (45), serverAuth only (43); a public port
  beside the cluster port in one process (an anonymous client and a member are served there
  without a server-side identity; the member gets in on the cluster port, the anonymous client
  does not).
- Session tickets carry the client's identity on resumption; ticket keys are secrets and rotate
  (section "0-RTT and session tickets", as built in step 12, with the session ID context that keeps
  a public port's tickets off the cluster port). 0-RTT rules are in their section.
- The connection IDs, stateless reset tokens, Retry and NEW_TOKEN tokens and the session tickets'
  keys use the group secret, each with a key of its own. A server group serving both HTTP/3 and
  HRPC has one router and one secret.


## Refactor: a QUIC endpoint shared by HTTP/3 and HRPC

Status: done (steps 3 and 4, 2026-11-27). Before it, `H3Endpoint` and `H3Connection`
(`runtimes/http/http/h3_connection.*`, 2600 lines) and `Http3Client::Impl` (`h3_client.cpp`, 1440
lines) mixed QUIC and HTTP/3, and most of the QUIC part had no HTTP in it.

### The library

The QUIC layer is `runtimes/quic`: CMake target `QuicLib`, namespace `memoria::quic`,
`-fno-exceptions` and `Expected` throughout, below `HttpLib` (Decision 8). Its public headers:

| Header | What it has |
|---|---|
| `tls.hpp` | the TLS core: `init_tls()` (with `ngtcp2_crypto_ossl_init()`), `SslCall`, `TlsContext` (now with `alpn()`), `TlsAlpnSelector` |
| `common.hpp` | `QuicMemory`, ngtcp2's clocks, `quic_random`, `quic_failure`, `describe_ccerr`, `TokenBucket` |
| `router.hpp` | `CidKey`, `CidKeyHash`, `CidCipher`, `QuicRouter` (one per port, a `QuicEndpoint*` per CPU) |
| `application.hpp` | `QuicApplication`, `QuicTransportParams`, `QuicApplicationInfo`, `QuicRegistry` |
| `connection.hpp` | `QuicConnection`: what a server's and a client's connection share |
| `endpoint.hpp` | `QuicConfig`, `QuicStats`, `QuicHost`, `QuicEndpoint`, `QuicServerConnection` |
| `client.hpp` | `QuicClientConfig`, `QuicClientConnection` |
| `server.hpp` | `QuicServer`: an endpoint of its own on one CPU, with a timer and a graceful stop |

What moved, with small changes only:

- From `h3_common.*`: `QuicMemory` (it now hands its allocation functions to nghttp3 instead of
  holding an `nghttp3_mem`), the clocks, `quic_random`, `quic_failure`, `describe_ccerr` (which
  names application codes through the application's table), the connection-ID code and the
  router. `TokenBucket` came from `h2_common.*`.
- From `H3Endpoint`, all of it: the socket and its options, the receiver loop and its budget,
  routing by connection ID, forwarding with its in-flight bound, Version Negotiation, Retry and
  token checks, stateless CONNECTION_CLOSE and stateless reset with their rate limit, the
  connection and handshake counts. It is `QuicEndpoint`, which keeps its connections in a list of
  its own (the server's timer and `stop()` reach them through it) and makes each connection's
  application from its registry.
- From `H3Connection`: `init()` with the transport parameters, the TLS setup, the states and the
  closing-period answers, `on_packet()`, `write_all()` with GSO and the fairness budget, `run()`
  with the expiry, the idle and handshake timeouts, the PING budget, the reset budget
  (`take_reset()`; the application decides what counts), the connection-ID callbacks, memory
  accounting, the TLS stats. It is `QuicServerConnection`; the `write_pkt` loop is
  `QuicConnection::write_pkt`, shared with the client, which asks the application for data.
- From `Http3Client::Impl`: the sockets, the reader fibers and the writer fiber, Retry, migration
  and NAT rebinding, the test knobs (`set_drop_incoming`, versions, keep-alive), the close
  reporting and the stats. It is `QuicClientConnection`.
- From `tls.*`: everything but `TlsStream` and its BIO. The open question of the plan (a separate
  library means splitting `tls.*`) is answered so: the TLS core is QuicLib's, since QuicLib is the
  lowest library that needs it; `memoria/http/tls.hpp` keeps `TlsStream` and names the core in
  `memoria::http`, so no caller changed. The BIO method is made by the first TLS stream instead
  of `init_tls()`, before that stream's `SslCall`, so its allocations are charged to no stream.
- Config: `QuicConfig` has what is QUIC's (`tls`, the retry policy, `max_connections`, the idle
  and handshake timeouts, `reset_*`, `ping_*`, `glitch_*`, `stateless_reset_*`, the window
  ceilings, GSO and GRO, the socket buffers, the fairness budget). `Http3Config` keeps its fields
  (the public API did not change); the server maps them to a `QuicConfig`
  (`h3_quic_config()`). `QuicStats` are the endpoint's counters; `Server::stats()` adds them to
  `ServerStats` (the `h3_*` counters, and connections, TLS failures, I/O errors, timeouts and
  budget yields to the general ones).

What stayed in HttpLib: `Http3Application` (`h3_connection.*`: the nghttp3 connection, `H3Stream`,
dispatch to handlers, QPACK, the nghttp3 callbacks, GOAWAY and the drain, session keep-alive, the
stream deadlines, Alt-Svc in the server), `Http3Client` as the application of a
`QuicClientConnection` (`h3_client.cpp`), the HTTP/3 codes (`h3_common.*`). `ServerCore` stays
HTTP's; the endpoint needs only `QuicHost` (`report()`, `connection_ended()`), which the server
implements. Line counts: QuicLib 4400 lines with its headers (comments included);
`h3_connection.cpp` 2345 to 1410, `h3_client.cpp` 1470 to 880, `h3_common.cpp` 392 to 79,
`tls.cpp` 893 to 500.

### The application interface as built

```
class QuicApplication {
    // The 1-RTT keys are there: open control streams (HTTP/3's three, HRPC's one).
    virtual int start() noexcept = 0;
    virtual void handshake_completed() noexcept;
    // ngtcp2's callbacks, forwarded without a fiber switch.
    virtual int recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept;
    virtual int acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept;
    virtual int stream_open(int64_t stream_id) noexcept;
    virtual int stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept;
    virtual int stream_reset(int64_t stream_id, uint64_t final_size, uint64_t app_error_code) noexcept;
    virtual int stream_stop_sending(int64_t stream_id, uint64_t app_error_code) noexcept;
    virtual int extend_max_stream_data(int64_t stream_id, uint64_t max_data) noexcept;
    virtual int extend_max_remote_streams(bool bidi, uint64_t max_streams) noexcept;
    virtual int extend_max_local_streams(bool bidi, uint64_t max_streams) noexcept;
    // The write loop.
    virtual ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept = 0;
    virtual int data_written(int64_t stream_id, uint64_t bytes) noexcept = 0;
    virtual int stream_blocked(int64_t stream_id) noexcept = 0;
    virtual int stream_shut_wr(int64_t stream_id) noexcept = 0;   // where the peer's STOP_SENDING shows
    // No stream and no handler: the peer's PINGs count against the budget.
    virtual bool idle() const noexcept;
    // The server's timer: stream deadlines.
    virtual void check_deadlines(Clock::time_point now) noexcept;
    // stop(): GOAWAY or SESSION_DRAIN; the connection's fiber calls on_deadline() when
    // deadline() passes, and closes with the no-error code once drained().
    virtual void drain() noexcept;
    virtual bool drained() const noexcept;
    virtual Clock::time_point deadline() const noexcept;
    virtual void on_deadline(Clock::time_point now) noexcept;
    // The end: wake every stream, then wait for the handlers.
    virtual void cancel_all(std::string_view reason) noexcept;
    virtual void wait_handlers();
};
```

The application drives its streams through ngtcp2 itself (`QuicConnection::conn()`, `kick()`,
`set_app_error()`, `close()`). Differences from the sketch of the plan:

- The transport parameters are not a method of the application. The endpoint needs them before
  the application exists (the connection starts with the default application's), so they are
  registered with the ALPN token, in `QuicApplicationInfo`, together with the application's codes
  (`no_error_code`, `excessive_load_code`) and their names. The QUIC layer closes with these codes
  where HTTP/3's were written in before: an orderly close, the PING budget, a connection stopped
  before its handshake.
- HTTP/3's drain has two steps (the shutdown notice, the real GOAWAY two PTOs later), so the
  drain has a deadline the connection's fiber waits for, as `drain_deadline_` was.
- `idle()` and `check_deadlines()` are new: the PING budget and the stream deadlines needed them.
- The callbacks return 0 or -1 (the connection turns -1 into `NGTCP2_ERR_CALLBACK_FAILURE`).

### The registry and ALPN dispatch

```
quic::QuicRegistry registry;
LOGOS_TRY_VOID(registry.add({info, [](quic::QuicConnection& c) {
    return std::unique_ptr<quic::QuicApplication>(new MyApplication(c));
}}));
// A port of its own:                 quic::QuicServer::start(config, std::move(registry))
// Next to HTTP/3 on a Server's port: config.http3.applications.push_back({info, factory})
```

`info` is the ALPN token, the transport parameters (`QuicTransportParams`: bidirectional and
unidirectional stream credit, the three stream windows, the connection window) and the codes. A
factory runs on the connection's CPU inside the TLS handshake and must not switch fibers. The
first application registered is the endpoint's default; an HTTP server's registry has "h3" first,
then `Http3Config::applications`. `QuicEndpoint::start()` checks that every token is one the TLS
context offers (`TlsContext::alpn()`) and refuses a router that has an endpoint on the CPU already.

The dispatch:

1. A client's first Initial makes a connection with the default application's transport
   parameters, the endpoint's idle timeout, connection IDs and Retry fields.
2. The connection gives its SSL object a `TlsAlpnSelector`. `TlsContext`'s ALPN callback walks its
   own list in its order and takes the first token the client offers that the selector accepts;
   the selector accepts a token with an application. It runs inside `ngtcp2_conn_read_pkt`, in
   the ClientHello's processing.
3. For a token that is not the default's, the selector sets that application's transport
   parameters with `ngtcp2_conn_set_local_transport_params()` (a copy of the current ones with the
   application's fields replaced). ngtcp2 encodes the server's transport parameters for TLS when it
   installs the handshake send key, which is after the ALPN callback, so the client gets the chosen
   application's. `quic_alpn_dispatch` reads them on the client: 7 streams, 64 KiB per stream and
   512 KiB per connection for the test application, 100, 256 KiB and 1 MiB for "h3", on one port.
   (This also answers the third check of step 2 for our server flow.)
4. Then the selector makes the application; its codes replace the default's.
5. At the 1-RTT send key the connection calls `start()`; at the end of the handshake
   `handshake_completed()`.

Refusals. A client that offers only tokens without an application gets no_application_protocol
from OpenSSL during the ClientHello (CONNECTION_CLOSE with CRYPTO_ERROR 0x178): tokens the context
does not offer, and tokens it offers that have no application. A client that offers no ALPN at all
is not refused by OpenSSL, whose callback does not run then; the connection closes it with the same
alert when its handshake completes, as `H3Connection` did, after the client's side has completed.
`QuicStats::unknown_alpn` (`ServerStats::h3_unknown_alpn`) counts both. The client checks that the
server selected its application's token.

### Design changes found while building

- ngtcp2's window auto-tuning ceilings (`ngtcp2_settings::max_window`, `max_stream_window`) are
  fixed when the connection is made, before the ALPN, and ngtcp2 has no setter for them. They are
  the endpoint's (`QuicConfig::max_stream_window`, `max_connection_window`); an HTTP server sets
  them to HTTP/3's windows, so HTTP/3 holds its windows as before. An application with smaller
  windows on the same port may be auto-tuned up to those ceilings; one that must hold smaller
  windows exactly (HRPC's channel windows, section "Channel flow control") either has ceilings no
  larger than its windows on its port, or auto-tuning off for its port (ceilings 0). Resolved in
  step 6: an application declares ceilings of its own (`QuicApplicationInfo::max_stream_window`,
  `max_connection_window`), and an endpoint uses the smallest ceiling of its `QuicConfig` and its
  applications (a client the smaller of its configuration's and its application's). ngtcp2 1.16
  grows a window only while the ceiling is above it (`conn_write_pkt`, `lib/ngtcp2_conn.c`:3544-3551
  for MAX_DATA, 3915-3923 for MAX_STREAM_DATA: `max_stream_window > strm->rx.window`), and never
  shrinks one, so a ceiling below a window holds that window. HRPC declares its windows (64 KiB per
  stream, 3 MiB per connection); on a port shared with HTTP/3 the stream ceiling becomes 64 KiB,
  HRPC's windows hold, and HTTP/3 keeps its 256 KiB initial windows, which its ceiling never
  exceeded before. Tested by "QUIC: HRPC and HTTP/3 on one UDP port, the channel window holds":
  a stalled consumer on the shared port has at most 65536 bytes unread; with HRPC's ceiling
  removed the same test reaches 262114, HTTP/3's ceiling.
- Several ports per process: one `QuicRouter` per port, each with its own endpoints and secret.
  `QuicServer` is the port of its own (the cluster port of Decision 6, with its own TLS context;
  mTLS is step 10). A port on several CPUs is QuicServers on those CPUs sharing one router; a
  group class like `ServerGroup` is not written yet.
- Before the ALPN is chosen a connection closes with the default application's codes.

### Tests and benchmark

The HTTP/3 tests (21), the TLS tests, the session tests and HRPC over h3 (`hrpc.reactor.h3`)
pass unchanged, with the same numbers in their notes (docs/http-design.md, "HTTP/3", Tests). The
ngtcp2 example client's interop list was not repeated: it needs a scratch build of `osslclient`
with libev, which was not done here. New, in `tests/http/quic_test.cpp`, with an echo protocol
(ALPN `memoria-test/1`, `EchoServer` and `EchoClient` there are a small example of an
application):

- `quic_alpn_dispatch`: an `Http3Client` and an echo client on one port of a two-CPU
  `ServerGroup`; the echo application's transport parameters on the client, HTTP/3's for a client
  that asks for "h3"; 1.5 MiB echoed through a 64 KiB stream window and a 512 KiB connection
  window; 20 streams over a credit of 7.
- `quic_unknown_alpn`: ALPN `nope/1` (not offered by the context), `other/1` (offered, no
  application) and no ALPN, each closed with CRYPTO_ERROR 0x178; the port serves both
  applications after them.
- `quic_two_endpoints`: a `QuicServer` on a second port next to the group's, with another
  certificate (`a.test`) and only the echo application: it answers as `a.test` and not as
  `localhost`, refuses "h3", refuses a second endpoint on its router and a registry token its
  context does not offer, and stops with its connections ended.

Benchmark. `http_bench --protocol h3` was run with the binaries of the parent commit (before) and
of this work (after), alternating, under the same conditions; those conditions were poor: other
agents kept the load average at 15 to 38 on 24 cores, and one binary's throughput varied by up to
five times between runs. Six rounds of each, 3 s per row, req/s:

| row | before: best, median | after: best, median |
|---|---|---|
| 1 server CPU, 1 conn x 64 streams | 139 k, 77 k | 70 k, 44 k |
| 1 server CPU, 64 conns x 1 stream | 73 k, 30 k | 62 k, 18 k |
| 1 server CPU, 64 conns x 8 streams | 93 k, 39 k | 83 k, 31 k |
| 4 server CPUs, 64 conns x 1 stream | 80 k, 60 k | 92 k, 65 k |
| 4 server CPUs, 64 conns x 8 streams | 47 k, 36 k | 84 k, 47 k |

The 1-CPU rows lean one way and the 4-CPU rows the other. CPU time per request of the whole
process (server and load) over the 1-CPU rows, in 12 more alternating pairs: before 35 to 148 us,
median 72; after 25 to 279 us, median 83. The ranges overlap and the better of a pair is either
binary, so no difference is measured in either direction. What does not depend on the load is the
same: packets per request (about 2 in and 1.9 out on 64 connections x 1 stream), and the 32 MiB
transfers of `h3_large_bodies` (39 ms up and 54 ms down, 39 and 52 before). In the code, the
per-packet path gained the virtual calls into the application (the stream callbacks,
`next_data()`, `idle()`) and nothing else. Instruction counts would settle it, but perf is not
installed and valgrind cannot run the binary (instructions it does not decode). A rerun on a quiet
machine is left to do; the parent's binary is easy to rebuild for it.


## The HRPC side

The transport is a `QuicApplication` plus a provider; the session keeps its protocol logic.

The provider is a `MessageProvider` that maps messages to streams by their header (section "How
the message types map"): `write_message()` looks at the type, the call ID and the channel code
and writes to the right stream, opening it if needed and waiting for stream or flow-control credit;
`read_message()` returns the messages of all streams in the order they complete, with the
synthesized close and cancel messages for FINs and resets, and holds streams as described under
ordering. This keeps `HRPCSessionBase`'s dispatch, validation, contexts and calls as they are.
Every provider call runs on the connection's CPU; library callbacks only queue and notify.

The session changes, all small:

1. A transport hook for the call ID: `call()` takes the ID from the provider (the new stream's
   ID) instead of `next_call_id()`; the TCP provider keeps the counter.
2. `consumed(call_id, channel, side, bytes)` from `ReactorHRPCInputChannel::pop()`, with the
   message's size; the TCP path keeps the half-window credit message of step 1, counted in the
   same bytes (`HRPCInputChannelImpl::consumed()` is where the hook goes).
3. A flag that turns HRPC's own output window off for transports with their own flow control;
   TCP keeps the window of step 1.
4. A call stays registered until its response and the end of every input channel.
5. SESSION_DRAIN, handled by the session (no new calls; refuse calls past the ID). Done in step 8
   (section "Graceful end").
6. The peer's identity on the session, for mTLS. Done in step 10 (`Session::peer_identity()`).
7. The replay-safe flag on endpoints and the early-call option, for 0-RTT.

The server: an HRPC `QuicApplication` factory per CPU, registered with the endpoint for `hrpc/1`;
each completed handshake makes a session and puts it in the CPU's queue, which
`Server::new_session()` takes from; the caller runs `handle_messages()` as on TCP. The client:
`open_quic_session(config, endpoints)` connects a `QuicClientConnection` with the HRPC application
and returns the session after the handshake.

Size: provider and application about 1500 lines server and client together, the session changes
about 300, tests about 1500.


## Tests

All in tests-rr or `tests/http`-style ctest entries, built and run with the dev preset.

- The HRPC suite over every transport: the existing HRPC tests parameterized by transport (TCP,
  QUIC, and HTTP/2 and HTTP/3 once `hrpc/http` lands). Calls, errors, channels both ways, closes
  from both ends, a session closed with calls in flight, a server calling the client.
- Flow control: a consumer that does not pop for 300 ms; the producer blocks, and the bytes
  unread at the consumer never exceed the channel window (read from ngtcp2's stream offsets). The
  same test on TCP fails today because of `wait_for_lease()`; it is the regression test of the
  fix. A slow consumer on one channel while another channel of the same call and another call run
  at full speed: they are not held back. Many full channels at once: no starvation through
  connection credit.
- Ordering: channel streams that arrive before their call (a test hook in the client delays the
  call stream's first packet), held-stream limits and timeouts, a RETURN before the last channel
  messages (the messages are delivered), unused channels (their FINs arrive).
- Cancellation: cancel while the handler waits in `pop()`, in `push()` and in computation (the
  listener runs, `is_cancelled()` is true, the credit comes back after the handler returns); a
  receiver closing its input channel (the sender's next push is CLOSED); a callee resetting a call.
- Limits: call floods against the bidirectional credit (handler fibers bounded), rapid reset
  against the budget, channel-stream floods, undeclared channels, a bad preamble, a second control
  stream, a message size above the limit and many large headers at once (the partial-message
  budget holds), held streams past the limit.
- Version and ALPN: a client offering only `h3` to an HRPC-only endpoint, another HRPC protocol
  version in SESSION_START, an endpoint serving `h3` and `hrpc/1` on one port.
- mTLS: no client certificate, one from another CA, an expired one; the identity reaches the
  handler.
- Resumption, NEW_TOKEN and 0-RTT: a resumed handshake (no certificate sent, checked in the TLS
  stats); 0-RTT accepted and rejected (calls resent after rejection); a replay: the test captures
  the client's first flight and sends it again from another socket; a replay-safe call runs
  again, a non-replay-safe one does not run for the replay. Resumption and NEW_TOKEN are built
  and tested in step 12 (`tests/hrpc/hrpc_quic_resume_test.cpp`).
- Fault injection: a packet filter in the test client's endpoint and, for the server, in the
  endpoint's receive path behind a test-only hook, with rules for loss (a rate, or specific
  packets), reordering (hold N packets and release them reversed), duplication and delay. Runs:
  calls and channels at 1% and 5% loss each way, reordering of the first flight, a lost
  CONNECTION_CLOSE. `tc netem` on loopback gives the same in a manual run with root; the
  in-process filter keeps it in CI.
- Migration: a session with a streaming channel across a NAT rebinding and across an active
  migration, and across CPUs (forwarding), as `h3_wrong_cpu_forwarding` does; a session that
  stays migrated for a minute (forwarded packets counted), later with the eBPF routing (none
  forwarded).
- Refactor: the 21 HTTP/3 tests unchanged, and the ngtcp2 example client's interop list repeated
  against `http_bench` after the refactor.
- Interop of the wire format: there is no other HRPC implementation, so a small client on another
  QUIC stack (for example aioquic in Python, run as a test tool outside the build) sends a
  SESSION_START, a call with a channel, a cancel, and checks the answers. It catches mistakes that
  two copies of our own code would agree on (stream roles, preambles, error codes).


## Benchmarks

`benchmarks/hrpc_bench`, in the style of `http_bench`: servers on CPUs 0..N-1, load on N more,
one binary, each case for a fixed time, p50 and p99. Transports: TCP, QUIC, and HTTP/2 and HTTP/3
from `hrpc/http`.

- Unary calls (a small request, a small response): 1 connection with 64 calls in flight, 64
  connections with 1 each, 64 with 8 each, on 1 and 4 CPUs. Expected from the HTTP/3 numbers
  (docs/http-design.md, "HTTP/3", "Benchmark"): QUIC costs more per call than TCP, mostly in
  system calls per packet.
- Streaming: one channel, 1 GiB, throughput; 8 channels of one call; 8 calls with one channel
  each.
- Head-of-line blocking under loss: small calls timed while a bulk channel runs on the same
  session, at 0%, 1% and 5% loss (the fault-injection filter). This is the case for QUIC: on TCP
  and on HTTP/3-in-one-stream a lost bulk packet delays the small calls; on QUIC it should not.
- Connection setup: full handshake, resumption, 0-RTT with a first call; with mTLS.
- Forwarding: clients that move to another CPU's socket, user space against eBPF routing.
- Memory per session: ngtcp2's counted bytes and the provider's buffers, idle and with channels
  full.

Built in step 11 (order of work, with the numbers): the call round trip on one and on several
sessions, many calls at once on one session with their latency, channel pushes, connection setup
(full, resumed, behind a Retry, with a NEW_TOKEN token) and the packets per call, over every
transport on one reactor CPU, each line after a wait for a quiet machine. The other rows above
are not built yet.


## Order of work

Each step ends with its tests passing and a commit; the HTTP/3 and HRPC TCP tests pass after
every step.

1. Fix the TCP channel flow control: the predicate of `wait_for_lease()` (wait while
   `batch_size_ >= batch_size_limit_` and the channel is open) and the same byte count on both
   sides (the framed size). The reset grant stays, so a sender may still have up to one and a half
   windows in flight; a grant that carries the bytes consumed would fix that but changes
   BUFFER_RESET on the wire (open question). Test: the stalled-consumer test above on TCP. Small,
   and independent of everything else.

   Done, with decisions 1, 2 and 5: the credit message replaces the reset, the header is
   little-endian, the window is 64 KiB, and the protocol version is 2 (section "On TCP since step
   1"). Tests: `tests/hrpc/hrpc_flow_control_test.cpp` (a stalled consumer blocks the producer,
   which fails on the old predicate; no more than a window in flight with messages of mixed
   sizes; eight calls with three channels each beside a stalled channel; credit under load both
   ways with a 2 KiB window; messages larger than the window; a call's output channels close with
   its response; a released call closes the peer's output channel),
   `tests/hrpc/hrpc_wire_test.cpp` (known bytes), and in `hrpc_failures_test.cpp` bad credits, a
   peer that ignores the window and version 1 peers on both sides.

   `hrpc_bench --threads 1`, channel push of one integer per message, client and server on one
   reactor thread, best of 7 (the machine was shared and loaded, so the numbers move by 20%):

   | | ns per message |
   |---|---|
   | before (no flow control in effect) | 860 to 890 |
   | 64 KiB window (default) | 2,370 to 2,550 |
   | 256 KiB | 2,300 to 2,400 |
   | 1 MiB | 1,550 to 1,700 |
   | 64 MiB (holds the whole run, never waits) | 900 |

   The 64 MiB row shows the counting costs about 3%. The rest is the producer waiting: with one
   thread, the producer of a run of 200,000 messages is blocked for credit 110 to 130 ms in all
   (of 480 ms at 64 KiB), at 64 KiB as at 1 MiB, though it waits 437 times at 64 KiB and 13 at
   1 MiB (counted with a temporary probe). Before, the
   producer never waited and the receiver's queue grew to the whole run. The call round trip is
   unchanged (7.2 to 7.4 us). A profile of where the waiting time goes on one thread is not done.
2. Checks before the build, each a small test or spike, results written into this document:
   that ngtcp2 1.16 reports the code of a peer's RESET_STREAM in `stream_reset` and closes a stream
   whose two sides are done with the code in `stream_close`; when ngtcp2 sends MAX_STREAM_DATA
   after `ngtcp2_conn_extend_max_stream_offset()`; that `ngtcp2_conn_set_local_transport_params()`
   can change stream limits after ALPN selection in our server flow.

   Done: `spikes/http/quic_checks_spike.cpp` (ctest `quic_checks_spike`, label `spike`) runs an
   ngtcp2 1.16.0 client and server in one process with in-memory packets, a simulated clock and
   OpenSSL 3.5.5, set up as `H3Connection` does. Line numbers are in ngtcp2 v1.16.0
   `lib/ngtcp2_conn.c`. Results:

   - RESET_STREAM: `stream_reset(stream_id, final_size, app_error_code)` fires when the packet is
     read (final size 1000, code 0x4), also after the receiver has all data and the FIN. Once the
     sender's FIN is acknowledged, a reset sends nothing (12741-12746).
   - `stream_close`: a stream closes when both sides are shut, the read side reset or fully
     received and the local reset or FIN acknowledged (`ngtcp2_conn_close_stream_if_shut_rdwr`,
     12717). A normal end has flags 0 and code 0. With a reset either way the flag
     `NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET` is set on both sides with the code; with two
     different codes the first one a side sets or receives wins (`ngtcp2_strm_set_app_error_code`,
     `lib/ngtcp2_strm.c`:764). `shutdown_stream(0)` after a normal end sets the flag with code
     0. A STOP_SENDING is answered by ngtcp2 with its own RESET_STREAM with the same code, so a
     stopped stream closes with that code on both sides.
   - MAX_STREAM_DATA: in the next packet once the credit not yet advertised exceeds a quarter of
     the window (section "On QUIC" has the numbers); with auto-tuning on, the window doubles per
     quick grant up to `max_stream_window`.
   - `ngtcp2_conn_set_local_transport_params()` in the ALPN callback works (section "Security").
   - A received STOP_SENDING: no callback; the next write returns `NGTCP2_ERR_STREAM_SHUT_WR`, and
     `stream_close` with the peer's code follows one round trip later if the read side is done
     (3 ms after arrival on a local unidirectional stream; 4 ms on a call stream after the peer's
     FIN; nothing on a bidirectional stream whose read side is open). `get_max_stream_data_left`
     does not change.

   Where this changed the design text: the reason for keeping the caller's sending side open
   (section "Cancellation and error codes": ngtcp2 does report a reset in "Data Recvd"; the limit
   is that it sends none after an acknowledged FIN); the `stream_shut_wr` comment of
   `QuicApplication` (STOP_SENDING also shows in `stream_close`); the timing of MAX_STREAM_DATA and
   the window bound under auto-tuning (section "On QUIC"); the application is chosen in the ALPN
   callback (section "Security").
3. Refactor the QUIC layer out of HTTP/3 (section "Refactor"): server first, then client. No
   behaviour change; HTTP/3 tests, the ngtcp2 example client and `http_bench` as acceptance.
   Done 2026-11-27 (branch `quic/endpoint`): `runtimes/quic` (`QuicLib`) with the TLS core;
   HTTP/3 is an application on it. The HTTP/3, TLS, session and HRPC-over-h3 tests pass
   unchanged; `http_bench` before and after in section "Refactor"; the ngtcp2 example client was
   not run again.
4. ALPN dispatch in the endpoint: the application registry, transport parameters per
   application, one port serving `h3` and a test application. Done 2026-11-27: `QuicRegistry`,
   the ALPN selector, `Http3Config::applications`, `QuicServer` for a port of its own; tests
   `quic_alpn_dispatch`, `quic_unknown_alpn`, `quic_two_endpoints`.
5. Session changes 1 to 4 of "The HRPC side" (call ID hook, `consumed()`, the output-window flag,
   the call lifetime), with TCP still passing everything.

   Done. The hooks are on `MessageProvider` (`hrpc.hpp`), with defaults that TCP and HTTP use
   (docs/hrpc-transport.md, "MessageProvider"):

   - `Expected<Optional<CallID>> new_call_id()`: the transport's ID for the next call, or none,
     and the session counts as before. `call()` asks it before it registers the call; it may wait
     for stream credit, and its error fails the call. An ID already in the session terminates.
   - `void consumed(CallID, ChannelCode, ChannelSide, uint64_t bytes)`, from
     `HRPCInputChannelImpl::consumed()` with each popped message's `message_size()`.
     `ChannelSide` (`common.hpp`) is `CALL` for a channel of a call this side made, `CONTEXT` for
     one of a context. It is called on every transport; TCP still sends its credit at half the
     window from the same count.
   - `bool has_channel_flow_control()`, read when the session is made
     (`HRPCSessionBase::channel_windows()` is its negation). True turns the session's window off:
     `push()` does not wait, no credit messages go out, `receive()` checks no window, and a credit
     message from the peer is `PARSE_ERROR`.
   - A call stays in `calls_` until its response has arrived and every input channel has ended
     (`HRPCCallImpl::input_channels_ended()`, checked on the response, on the peer's close of a
     channel and on this side's close of one). A session that ends fails the open input channels
     of completed calls too. A call released with a channel open is swept from `calls_` when it
     has doubled since the last sweep.

   One design change the code forced: on TCP a call is released with its response only if the
   callee's channels have ended by then, and before this step a handler that returned without
   closing an output channel, or one that was cancelled, never told the caller, so the caller's
   input channel stayed open and the call would have stayed registered. The session now closes a
   handler's open output channels toward the caller when the handler returns, before the
   response, on every transport (`HRPCContextImpl::finish_output_channels()`). A cancel closes
   the context's output channels for pushing but leaves telling the peer to that step
   (`HRPCOutputChannelImpl::stop_channel()`). This is the session's half of the QUIC rule that a
   side which finishes ends each channel stream it has not used. The TCP wire is unchanged
   (protocol version 2); the caller now gets one close message per channel the handler left open.

   Tests: `tests/hrpc/hrpc_session_hooks_test.cpp`, over a fake `MessageProvider` that assigns
   QUIC-like IDs (0, 4, 8 for the client, 1 for the server) and does the flow control: the IDs
   on the wire, 0 included, and the counter without the hook; no credit messages and no waiting
   with the flag, and a producer 40 windows ahead of a stalled consumer; `consumed()` per pop on
   both sides with the same bytes the sender counted, and with the window on; a peer's credit
   message with the flag is `PARSE_ERROR`; a response before the channel data (data delivered,
   the call released only after its last channel ends), a call released by this side's close, a
   session that ends with a completed call's channel open. Over TCP: channel data after the
   response (it fails with the old lifetime), a handler that returns with its channels open, a
   cancelled handler. ctest 312/312; the HRPC suites over tcp, h2, h2c and h3 pass three times
   in a row.

   `hrpc_bench --rounds 7`, the old and new binaries alternated five times each, best of the
   five (load average 8 to 30), ns per operation:

   | | before | after |
   |---|---|---|
   | tcp call round trip | 7,365 | 7,283 |
   | tcp channel push, one integer | 2,367 | 2,367 |
   | tcp channel push, 64 KiB | 13,333 | 13,165 |
   | tcp 4 sessions, per call | 6,324 | 6,315 |
   | h2c call round trip | 9,478 | 9,558 |
   | h2c channel push, one integer | 403 | 408 |
   | h2c channel push, 64 KiB, handed over | 26,561 | 26,181 |
   | h2c 4 sessions on one connection, per call | 4,687 | 4,718 |

   No difference shows; single runs of either binary moved by a factor of 3 with the load.
6. The HRPC QUIC provider and application, server and client: control streams and SESSION_START,
   call streams, channel streams with preambles, framing and header checks, the held streams,
   FIN and STOP_SENDING for closes, flow control on stream credit, waiting for stream credit,
   cancellation with the error codes. `open_quic_session()` and the QUIC `Server`. Tests: the HRPC
   suite over QUIC, flow control, ordering, cancellation.

   Done (branch `hrpc/quic`). The library `HRPCQuicLib` (`runtimes/quic/CMakeLists.txt`) is
   `memoria/reactor/hrpc/quic.hpp` and `reactor/hrpc/quic/quic.cpp`, 2,400 lines with
   comments. One object per connection, the Core, is both the connection's `QuicApplication`
   (through a thin forwarder that detaches it when the connection goes) and the session's
   `MessageProvider`; it outlives the connection, so a session that lives longer sees a closed
   transport.

   - ALPN `hrpc/1`; `quic_application_info()` gives the transport parameters of "Connection credit"
     (100 call streams, 32 unidirectional streams, 64 KiB per stream, 3 MiB per connection) and
     the auto-tuning ceilings that hold them; `QuicSessionOptions` changes them.
   - Control streams: each side opens one in `start()` with its 16-byte preamble; the session's
     SESSION_START is its first message. A second control stream, one that does not begin with
     SESSION_START, carries another message type, ends or is reset is HRPC_PROTOCOL_ERROR.
   - Call streams: `new_call_id()` opens a bidirectional stream and returns its ID (0 for the
     client's first call, 1 for the server's), waiting for stream credit. The CALL is the first
     and only message on the caller's side, the RETURN and FIN on the callee's; the caller ends
     its side when the RETURN arrives, and so do the call's output channel streams. The call
     credit comes back when the call stream has closed and the RETURN was written (the handler
     returned).
   - Channel streams: opened by the first push or the close, with the preamble; FIN is the
     sender's close, STOP_SENDING HRPC_CHANNEL_CLOSED the receiver's (seen by the sender in
     `stream_shut_wr` or in `stream_close` with the code, and given to the session as the close
     message). A channel stream that arrives for a call that has completed is stopped with
     HRPC_CHANNEL_CLOSED.
   - Framing and checks: a stream's bytes are cut into messages by their size field (below 16 is
     HRPC_PROTOCOL_ERROR, above `MESSAGE_SIZE_LIMIT` HRPC_MESSAGE_TOO_LARGE); the provider checks
     each message's type, call ID and channel code against its stream, and a bad preamble (a
     reserved field set, an unknown type, a call ID that is not a call stream or that this side
     never made, a second stream for one channel) is HRPC_STREAM_CREATION_ERROR. The connection
     closes with the code, and the session's `handle_messages()` returns `PARSE_ERROR`. The
     session validates the rest as for every transport.
   - Held streams: a stream whose messages may not be delivered yet (its preamble not read,
     before the peer's SESSION_START, a channel before its call's CALL) keeps them in order and
     its credit unreturned; past `held_streams` (64) or `header_timeout` (10 s) it is stopped
     with HRPC_STREAM_CREATION_ERROR. The client has a 100 ms timer fiber for the timeouts, the
     server uses the endpoint's timer (`check_deadlines()`).
   - Flow control on stream credit, as "On QUIC" says, with the additions there.
     `has_channel_flow_control()` is true.
   - Cancellation as "Cancellation and error codes" says, with the differences recorded there.
   - SESSION_CLOSE: the session's close makes the provider wait until what it sent is
     acknowledged (at most `linger`, 2 s), then CONNECTION_CLOSE HRPC_NO_ERROR, so that messages
     written before the close arrive, as they do on TCP. A peer's CONNECTION_CLOSE with
     HRPC_NO_ERROR is the orderly end of the session (after the messages queued before it); any
     other end is `CLOSED` with the reason.
   - Public API: `open_quic_session(QuicClientOptions, endpoints)`; `make_quic_server(config,
     endpoints)` with a `quic::QuicServer` of its own (Decision 6's cluster port), or
     `make_quic_server(config, endpoints, port)` over a `QuicSharedPort`, whose `application()` goes
     into `Http3Config::applications` (the public port shared with HTTP/3; a server per CPU, each
     taking its CPU's connections). `QuicServer::stop()` refuses new sessions and closes the open
     ones (no SESSION_DRAIN yet, step 8). `quic_session_stats()` gives a session's counters
     (unread bytes, held streams, waits) to tests.

   Design changes the code forced, beyond those in "Cancellation and error codes" and "On QUIC":

   - `TransportEvents` (`hrpc.hpp`), set on the provider by the session: a stream transport learns
     of ends that are not messages (a callee's reset of a call, a sender's reset of a channel), and
     the session fails the call or the channel then.
   - The session reports dropped channel messages to `consumed()`, as above.
   - The caller does not open and finish an output channel it never used when the response
     arrives: the callee's context has ended and nothing waits for it. The callee does open and
     finish each output channel its handler left unused (step 5's `finish_output_channels()`).
   - A peer with another HRPC protocol version is refused by the session as before; the provider
     closes with HRPC_NO_ERROR then, not HRPC_VERSION_ERROR (the transport does not know why the
     session closed). Left for step 8, with the session's reasons for closing; done there
     (`MessageProvider::set_close_reason()`, HRPC_VERSION_ERROR).
   - A transport closed by the peer stays open for the session's loop until the loop has read
     what was queued and then the end, so that a protocol error reaches `handle_messages()`.

   Tests. The HRPC test programs take `--transport quic` (port 3149, the certificates in the
   `--pki` directory) and ctest runs `hrpc.reactor.quic`: the four shared suites and the TCP
   failure, flow-control and session-hook tests, 44 cases, and `tests/hrpc/hrpc_quic_test.cpp`,
   13 cases over QUIC only (the client skips them on other transports): call IDs (0, 4; the
   server's 1); a stalled consumer holds its producer at the window (at most 65536 bytes unread);
   a stalled channel beside its call's other channel and 20 other calls; a response before its
   channel data, 20 times, every call released; a cancel while the handler waits in `pop()`,
   computes and waits in `push()` (the listener runs, the response comes, the credit returns); the
   codes on the wire with a raw peer on QuicLib (RESET_STREAM HRPC_CANCELLED from a caller,
   STOP_SENDING HRPC_CHANNEL_CLOSED, a callee's reset of a call failing it with `CLOSED` and
   "HRPC_CANCELLED"); a channel stream held before its call and delivered after it; a channel
   stream for a call that never comes stopped after `header_timeout`, and held streams past their
   count; eleven malformed preambles and frames, each closing the connection with its code and the
   server's session with `PARSE_ERROR`; calls and channels past the stream credit (2 call streams,
   2 channel streams); HRPC and HTTP/3 on one port; a port of its own stopped with two sessions
   open. Six runs in a row passed; `ctest --preset dev` passes 325 of 325 on dev 01b069f47 (the
   reactor queues of step 5 included).

   Benchmark (`hrpc_bench --rounds 5`, three runs of all transports one after another, best of the
   three; load average 2.7 to 4 on 24 cores, a quiet machine; ns per operation):

   | | tcp | h2 | h2c | h3 | quic |
   |---|---|---|---|---|---|
   | call round trip | 7 992 | 13 151 | 10 303 | 17 214 | 20 494 |
   | channel push, one integer | 2 563 | 473 | 444 | 598 | 532 |
   | channel push, 64 KiB, buffer handed over | 14 313 | 48 752 | 28 259 | 83 620 | 75 624 |
   | channel push, 64 KiB, copied | | 49 793 | 28 822 | 83 491 | 75 456 |
   | 4 sessions at once, per call | 6 789 | 7 320 | 5 118 | 11 146 | 18 419 |
   | packets per call at the server, in and out | | | | 1.03, 1.91 | 2.00, 2.00 |

   Over QUIC 64 KiB pushes are 867 MB/s, over HTTP/3 784, over TCP 4,580. The causes, from the
   structure of each path and the packet counts:

   - A call round trip costs 3.3 us more than over HTTP/3, which carries a session in one
     stream. Over QUIC every call is a stream: the server receives the CALL and later the
     caller's FIN (sent after the response), and sends the RETURN with its FIN and then the
     MAX_STREAMS that returns the call's credit, which ngtcp2 1.16 sends at once for any extension
     (`lib/ngtcp2_conn.c`:4020-4041, no threshold as for MAX_STREAM_DATA), and which the client
     acknowledges. That is two packets each way per call against about one in and two out, and
     each packet is an encryption and a system call on the one CPU that runs both sides; and both
     sides make and drop ngtcp2's stream state and the provider's records per call. Two changes
     were tried and reverted: sending the caller's FIN with the next packet that carries data,
     and returning call credit in batches of a quarter; together they made it 3 packets in per
     call and the round trip 23 us. Cutting the per-call packets needs a different end of a call
     stream (for example the caller's FIN right after the CALL, which the design rejects for
     cancellation, or a call stream reused for several calls), a question for step 11. Step 11
     answered it: the FIN rides with the CALL and the cancel goes on the control stream, and a
     call costs one packet each way.
   - Several sessions: each QUIC session is a connection of its own (decision 10), so four
     sessions share no packets, where HTTP/3's four share one connection's. Per call it is 18.4 us
     against 11.1; TCP's sessions are also a connection each (6.8 us).
   - Small pushes are cheaper than over HTTP/3 (532 against 598 ns): no HTTP/3 DATA framing and no
     nghttp3, messages copied into 16 KiB chunks of the stream and sent in full packets.
   - 64 KiB pushes are 10% faster than over HTTP/3 for the same reason, and bound by the same
     costs: packets of about 1.2 KB, each encrypted, and their ACKs, in user space. Each 64 KiB
     message is larger than the 64 KiB channel window by its header, so they take the path that
     credits a message as it arrives.

   What is left for the next steps. Step 7: the call credit already comes back only after the
   handler returned, and a caller's reset of a call is counted against the endpoint's reset
   budget (`take_reset()`, HRPC_EXCESSIVE_LOAD past it); still to do are `max_channels_per_call`,
   undeclared channels as a connection error in the provider (the session catches them now, with
   `PARSE_ERROR`), the partial-message budget and `max_message_bytes` (a message's buffer is
   allocated from its header, up to 256 MiB per stream), `timeouts.header` for a CALL that does
   not complete and `timeouts.write`, and the flood tests. Step 8: SESSION_DRAIN and HRPC_REFUSED;
   `stop()` closes at once now, and the version refusal's code. Step 9: the fault-injection hooks
   and the loss, reordering and migration tests, the aioquic check. Step 10: mTLS and the peer's
   identity. Step 11: the loss and connection-setup benchmarks, and the packets per call above.
7. Limits: the call credit tied to handlers, the reset budget, channel stream limits,
   `max_channels_per_call`, the partial-message budget, timeouts. Tests: the flood list.

   Done (branch `hrpc/quic-limits`), as section "Limits and attack surface", "As built (step 7)"
   says, with its table of defaults and tests. The limits of the TCP transport that mirror them
   are there too, with those that do not apply to TCP and why. Design changes the code forced:
   a message's buffer grows with its bytes instead of a budget of allocated bytes (the budget
   bounds the credit ahead, which is what lets a peer send more than its windows); the message
   timeout counts only while the peer surely has credit (a quarter-window margin, since ngtcp2
   batches MAX_STREAM_DATA); the reset budget counts every reset of a call stream.

8. SESSION_DRAIN and the server's stop.

   Done, on both transports (decision 4), as section "Graceful end" says: message type 13 with
   the limit L, announced in SESSION_START's `features` (protocol version 2 kept), refusals as
   `ErrorCode::REFUSED` (HRPC_REFUSED on QUIC, `HrpcErrors::REFUSED` responses on TCP and HTTP),
   `Server::stop(drain)` on every server, the drain reported to the client, and the version
   refusal closing with HRPC_VERSION_ERROR. The HTTP/2 and HTTP/3 transports carry SESSION_DRAIN
   in their stream through the shared session, and `HttpServer::stop()` drains first.

   Tests of steps 7 and 8. `hrpc_quic_test.cpp`, new: the flood per limit of the table, "QUIC
   drain: SESSION_DRAIN on the control stream, a later call reset with HRPC_REFUSED" (the limit
   1 after call 0, call 4 reset with HRPC_REFUSED, call 0 answered, then CONNECTION_CLOSE
   HRPC_NO_ERROR), a server's drain seen by a client session, both version refusals.
   `hrpc_drain_test.cpp` over tcp, h2, h2c, h3 and quic. `hrpc_failures_test.cpp`: the TCP
   limits and the TCP wire of the drain, with a peer that announced the feature and one from
   before it. `hrpc_wire_test.cpp`: type 13, the features bit, the new HRPC error codes. ctest
   325 of 325 (the new cases run inside the five `hrpc.reactor*` entries); the five HRPC suites
   passed three times in a row.

   Benchmark (`hrpc_bench --transport all --rounds 5`, the dev binary before these steps and
   after them alternated four times each, best of four, load average 2.3 to 5, ns per operation):

   | | before | after |
   |---|---|---|
   | tcp call round trip | 7 349 | 7 376 |
   | tcp channel push, 64 KiB | 13 136 | 12 891 |
   | h2c call round trip | 9 553 | 9 588 |
   | h3 call round trip | 15 788 | 16 091 |
   | quic call round trip | 19 222 | 19 705 |
   | quic channel push, one integer | 485 | 494 |
   | quic channel push, 64 KiB, buffer handed over | 69 002 | 71 570 |
   | quic 4 sessions, per call | 16 991 | 17 335 |

   TCP and HTTP show no difference beyond the noise. QUIC is 2 to 4% slower, most on 64 KiB
   pushes: the timeouts read the clock per received chunk (the message's last byte) and per
   written or acknowledged chunk (the write timeout's progress), about 50 packets per 64 KiB
   message, plus the budget's accounting per message. A first version of TCP's message timeout
   used a fiber that waited with a deadline and cost 1.2 us per TCP call round trip (7.3 to
   8.5 us): while any fiber waits with a deadline, `Scheduler::pick_next()` reads the clock at
   every switch. It is a reactor timer (timerfd) now. The same per-switch clock read is paid by
   every process with a QUIC or HTTP server, whose timer fibers always wait with deadlines; a
   scheduler that reads the clock only when it has no ready fiber, or every so many switches,
   would take it back (not done here).
9. Fault injection hooks and the loss, reordering and migration tests; the aioquic wire check.

   Done (branch `hrpc/quic-faults`). The hooks are QuicLib's (`memoria/quic/faults.hpp`):

   ```
   auto faults = std::make_shared<FaultInjector>(FaultInjector::seed_from_env());
   faults->add(FaultRule::loss(0.05, FaultDirection::BOTH));
   faults->add(FaultRule::outage(1'000ms, FaultDirection::BOTH));
   faults->add(FaultRule{.action = FaultAction::REORDER, .probability = 0.2, .delay = 5ms, .count = 4});
   faults->change_path(true);              // a NAT rebinding after the next datagram sent
   client_options.quic.faults = faults;    // QuicClientConfig: both directions of one connection
   server_config.quic.faults = faults;     // QuicConfig: everything an endpoint sends and receives
   ```

   - A rule has an action (DROP; DELAY by `delay`; REORDER, which holds up to `count` datagrams,
     at most `delay`, and passes them on newest first; DUPLICATE, the copy after `delay`; REBIND
     and MIGRATE, a client's path change after the datagram), a direction (SEND, RECEIVE, BOTH,
     from the side that has the injector), a probability drawn from the injector's seed, a range
     of datagram numbers in the direction (`first`, `last`, counted by the injector, so "the
     next two from the server" is a rule) and a time window (`from`, `until`; an outage).
     Rules apply in the order they were added; the first DROP that fires ends the draw.
   - A `FaultLine` per client connection or endpoint holds the delayed and reordered datagrams
     and passes them on from a fiber of its own; GSO buffers are cut into datagrams when an
     injector is set. Path changes call `QuicClientConnection::migrate()` in a fiber that the
     connection joins. `stats()` counts per direction what was seen, dropped, delayed,
     reordered and duplicated, and the path changes.
   - Inert by default: without an injector the receive and send paths test one null pointer per
     datagram. It is not compiled out; the cost of that branch was not measured.
   - `MEMORIA_QUIC_FAULT_SEED` (decimal or 0x...) sets the seed; each test prints its own. The
     timing of fibers still varies between runs, so a seed repeats the draws, not every
     interleaving.

   The tests are `tests/hrpc/hrpc_quic_faults_test.cpp`, hidden (`[.][faults]`) from the main run
   of the client program and run as their own ctest entry, `hrpc.reactor.quic.faults` (port 3150,
   time limit 400 s). A workload of 40 ADD calls in 8 fibers, 3 uploads and 3 downloads of 800
   messages of 700 bytes each (about 1,400 datagrams each way) must finish within 60 s with every
   call answered and every channel's messages whole and in order (the handler checks the uploads,
   the caller the downloads); a run that does not finish is a deadlock and fails. One run on the
   dev build (load average about 5):

   | Fault | Datagrams lost or changed | Workload |
   |---|---|---|
   | loss 1%, client to server / server to client / both | 15 / 17 / 9 + 13 | 20, 15, 15 ms |
   | loss 5%, the same | 84 / 80 / 76 + 91 | 20, 20, 480 ms |
   | loss 20%, the same (300 messages per channel) | 161 / 152 / 183 + 181 | 120, 200, 2,185 ms |
   | loss 5% at the server's endpoint (the handshake too) | 90 sent, 88 received | 455 ms |
   | reordering (a fifth held in fours, newest first) and 5 ms delay for a tenth, both ways | 752 reordered, 438 delayed | 135 ms |
   | duplication of a fifth, half at once, half after 3 ms | 516 | 15 ms |
   | an outage of 1 s both ways, idle timeout 3 s | 143 | 1,725 ms, the session lives |
   | an outage of 5 s, idle timeout 1 s | 11 | the running call fails with `CLOSED` after 1,450 ms, both sessions end with `CLOSED`, a new call fails at once |
   | NAT rebinding after the 500th message of an upload (1,500 of 1,000 bytes per channel) | | 20 ms, the server counts 1 migration |
   | active migration, the same | | 20 ms, 1 migration |
   | the drain under 5% loss, the two datagrams after the drain's start lost for certain, an upload running through it | 27 + 11 | running calls answered, a new call `REFUSED`, both sides end in order |
   | a lost CONNECTION_CLOSE (all the client's datagrams lost after its close), idle 1 s | | the server's session ends with `CLOSED` by its idle timer |

   The loss runs found a bug. The provider stopped a peer's channel stream as late (its call
   completed) when its call ID was below the largest call stream seen and the call was unknown.
   Under loss the first packet of a call stream can arrive after a later call's, and its channel
   stream before the retransmitted CALL: the channel was stopped with HRPC_CHANNEL_CLOSED, the
   caller's push failed with `CLOSED`, and the handler, whose input channel never ended, never
   answered (one upload of three stuck at 1% loss both ways, at 20% client to server and both
   ways, and at 5% at the server). The provider now keeps the IDs below the largest that have
   not arrived (at most the call credit of them), and a channel of such a call is held until its
   CALL. Regression test without faults: "QUIC: a channel of a call whose stream comes after a
   later call's is held, not stopped" in `hrpc_quic_test.cpp`, with a raw peer that opens call
   stream 0, sends a whole call on stream 4, then the channel of call 0, then its CALL; it fails
   on the old code (the channel stopped, no response).

   Not done: a reordering of the very first flight on its own (the reordering run covers the
   handshake only when the rules are set before it, which the server-endpoint loss run does for
   loss), and a session that stays migrated for a minute with forwarding across CPUs (step 11,
   with the benchmark).

   The aioquic wire check. `tests/hrpc/aioquic_wire_check.py`, run by hand, is a client on aioquic
   1.9.2 (Python 3.14, installed with pip into a virtual environment outside the tree) against
   `reactor_hrpc_tests_server --transport quic` on 127.0.0.1. It writes the stream preambles, the
   message headers and the endpoint ID field itself from this document; only the Writ documents
   inside the messages are Memoria's, printed by the client program's hidden test "[wire-dump]"
   (a SESSION_START of 88 bytes, a CALL to `NORMAL_RQ_TEST` with 1 and 2 of 232, the RETURN of
   the response 3 of 80). Each check runs against a fresh server:

   ```
   venv/bin/python -I tests/hrpc/aioquic_wire_check.py --server build/dev/tests/hrpc/reactor_hrpc_tests_server \
       --client build/dev/tests/hrpc/reactor_hrpc_tests_client --runner tests/hrpc/run_client_server.sh --port 3160
   ```

   Result, all passed: ALPN `hrpc/1`; the client's control stream is stream 2; the server opens
   its control stream, 3, with the preamble of type 0 and every other field zero, then a
   SESSION_START of protocol version 2; the first call stream is 0; the RETURN for call 0 comes
   on stream 0 with FIN, one message of 96 bytes whose document equals Memoria's encoding of
   the response byte for byte; a unidirectional stream of type 7 closes the connection with
   application error 0x06 (HRPC_STREAM_CREATION_ERROR), a second control stream with 0x02
   (HRPC_PROTOCOL_ERROR), a CALL on stream 0 whose header names call 4 with 0x02. The server's
   sessions ended with the matching messages ("stream 6 has the unknown type 7", "a second
   control stream, 6", "call stream 0 carries message type 2 for call 4"). Not covered by the
   script: channel streams and cancellation codes, which only our own peers have exercised.
10. mTLS: the cluster context, the identity on the session, `peer()`; tests.

    Done (branch `hrpc/quic-faults`), as section "Security" says under "As built (step 10)".

    Steps 9 and 10 together, rebased on dev 0ad35fad2: `ctest --preset dev` passes 326 of 326
    (325 and the new `hrpc.reactor.quic.faults`, 12 s); the six `hrpc.reactor*` entries passed
    three more times in a row.
11. Benchmarks: `hrpc_bench` with TCP and QUIC (HTTP/2 and HTTP/3 when `hrpc/http` has landed).

    Done (branch `hrpc/quic-resume`). `hrpc_bench` runs client and server on one reactor CPU
    (`--threads 1`) over tcp, h2, h2c, h3 and quic: the call round trip on one session and on 4
    sessions at once; 64 calls at once on one session (`--concurrent`), with the latency of each
    call; channel pushes of one integer and of 64 KiB; connection setup, a new connection and
    session and its first call, closed after it, p50 and p99 of 200 (`--setups`), over QUIC also
    resumed, behind a Retry, and resumed with a NEW_TOKEN token that skips the Retry, each session's
    handshake checked to be what its row says; and the packets per call or message at the server
    for QUIC and HTTP/3. Before each line it waits until the machine is quiet, as `queues_bench`
    does: the other runnable tasks (those of /proc/loadavg less this process's running threads,
    since the reactor polls) at most 1.5 (`--quiet`), for up to 10 minutes (`--max-wait`), then
    30 s while busy; it waits in a fiber, so that the open connections keep their timers (a sleep
    of the reactor's thread let QUIC's idle timeout end a session in the first version). Each line
    ends with that load and the one-minute load average.

    One run of this branch's final binary, all transports, `--rounds 5 --setups 200`, ns per
    operation (setup in us); other runnable tasks at most 1.4 before every line, the one-minute
    load average 4 to 40 (other agents' bursts). Two rows ran while this side's own test runs had
    started after the gate's sample and are high against the earlier runs: h2's small push (430
    to 456 before) and h2c's call (9.7 to 9.9 us).

    | | tcp | h2 | h2c | h3 | quic |
    |---|---|---|---|---|---|
    | call round trip | 7 518 | 12 424 | 10 901 | 16 138 | 13 521 |
    | 4 sessions at once, per call | 6 699 | 6 800 | 5 705 | 10 549 | 11 826 |
    | 64 calls at once, per call | 11 969 | 6 558 | 6 318 | 6 363 | 8 103 |
    | 64 at once, latency p50 / p99 (us) | 729 / 1 173 | 391 / 898 | 375 / 1 000 | 386 / 638 | 495 / 879 |
    | channel push, one integer | 2 407 | 552 | 414 | 555 | 499 |
    | channel push, 64 KiB, handed over | 14 050 | 46 865 | 26 635 | 77 601 | 72 852 |
    | channel push, 64 KiB, copied | | 47 088 | 27 944 | 78 753 | 74 849 |
    | setup and first call, p50 / p99 (us) | 37 / 56 | 806 / 1 013 | 59 / 71 | 990 / 1 069 | 834 / 919 |
    | packets per call at the server, in / out | | | | 1.01 / 1.92 | 1.00 / 1.00 |
    | packets per call, 64 at once | | | | 0.25 / 0.11 | 0.25 / 0.08 |

    QUIC setups in the same run: resumed 703 / 749 us, behind a Retry 874 / 1 062, resumed with a
    NEW_TOKEN token (no Retry) 721 / 772. TCP is the slowest with 64 calls at once (12.0 us per
    call against 6.3 to 8.1); not investigated.

    The packets per call of step 6 (two each way at the server) are one each way now. What they
    were, from ngtcp2's log (`MEMORIA_H3_LOG`) and the sources of ngtcp2 1.16.0:

    - The caller's FIN after the response, a packet of its own. It rides with the CALL now, and a
      cancel is a CANCEL_CALL message on the caller's control stream (section "Cancellation and
      error codes", as built in step 11).
    - MAX_STREAMS returning the call's credit when the call stream had closed, which was after the
      RETURN's acknowledgement, and which ngtcp2 sends in the next packet for any extension. The
      credit comes back with the RETURN now: once the handler has returned and the caller's side of
      the stream is complete (the CALL's FIN), and the provider holds credit it gave back until
      the next packet with stream data (`next_data()`), so MAX_STREAMS goes with the RETURN. At
      most `max_concurrent_calls` call streams whose credit came back are open, waiting for their
      RETURN's acknowledgement; past that the credit waits for the close. A larger initial credit
      would not have batched anything: ngtcp2 sends every extension at once
      (`lib/ngtcp2_conn.c`:4020-4041), and step 6's batches of a quarter added packets.
    - ACKs alone, each way, once the two above were gone. ngtcp2 delays an ACK by
      `min(max_ack_delay, smoothed RTT / 8)` (`conn_compute_ack_delay()`, 1744), a few
      microseconds on loopback, and puts one into a packet of data only once that delay has passed
      (`ngtcp2_acktr_create_ack_frame()` in `conn_write_pkt()`, 3632). The connection's writer ran
      as soon as the packet was read, before the handler or the waiting caller, and sent the ACK
      alone; the data followed in a packet of its own. Now the writer yields once after a wake
      (`QuicConnection::settle_before_write()`, for applications that set
      `QuicApplicationInfo::settle_writes`, HRPC does), and HRPC's `max_ack_delay` is 0
      (`QuicSessionOptions::max_ack_delay`), so the pending ACK goes with the next packet written,
      the response or the next call. The yield alone gave 1.03 in and 1.02 out in `hrpc_bench`
      but 1.98 and 1.99 in the test program, whose timing left the ACK not yet due when the RETURN
      went; with both it is 1.00 and 1.00 in each. ngtcp2 1.16 has no ACK frequency extension;
      its `ack_thresh` (2) is unchanged. A `max_ack_delay` of 0 against ngtcp2's 25 ms made no
      difference to pushes (486 and 487 against 485 and 493 ns per small message, 73 against 73
      us per 64 KiB message, the same packets: 0.05 in per small message, 47 in and 1 out per
      64 KiB one).

    HTTP/3 does not set `settle_writes`. With the yield, HRPC over h3 was 13.7 us per call against
    16.0 (1.41 packets in and 1.15 out per call against 1.03 and 1.96), but `http_bench --protocol
    h3` on one server CPU with 64 connections of one stream served 31.6 and 27.6 k requests per
    second with it against 41.0 and 33.8 k without, two alternated runs at load 16 to 20, while
    the four-CPU rows gained. That is left to the performance round (docs/performance-round.md).

    QUIC before and after, `hrpc_bench --threads 1 --rounds 5`, the parent's binary on a quiet
    machine (others at most 1.5, load average 1.1 to 1.8) and the best of three runs of this one
    (others at most 1.5, load average 7 to 28: other agents' bursts between the samples):

    | | before | after |
    |---|---|---|
    | call round trip, ns | 19 454 | 13 685 |
    | packets per call at the server, in and out | 2.00, 2.00 | 1.00, 1.00 |
    | call round trip, 4 sessions, per call | 18 005 | 11 665 |
    | packets per call, 4 sessions | 2.00, 2.00 | 1.00, 1.00 |
    | 64 calls at once, per call; latency p50, p99 | 8 201; 562, 949 us | 7 999; 487, 888 us |
    | packets per call, 64 at once | 0.29, 0.12 | 0.25, 0.09 |
    | channel push, one integer | 492 | 497 |
    | channel push, 64 KiB, buffer handed over | 71 377 | 73 451 |
    | setup: connect and first call, p50 and p99 | 880, 1 104 us | 836, 905 us |

    The round trip is 30% shorter, and below HTTP/3's (16.0 us), which carries a session in one
    stream with 1.03 packets in and 1.96 out per call at the server. Pushes are within the
    noise. With 64 calls at once ACKs and credit were already
    shared by many calls; the gain there is small.

    Tests: "QUIC: a call costs about one packet each way" (`[packets]`, 400 calls, less than 1.5
    each way at the server; 1.00 measured), and the cancel's wire tests of step 11's section.

    Not built of the plan in section "Benchmarks": 1 and 4 server CPUs with 64 connections
    (`hrpc_bench` runs one reactor CPU), 1 GiB streams and several channels of one call,
    head-of-line blocking under loss, mTLS setup, forwarding, memory per session, and a session
    migrated for a minute (step 9).
12. Resumption: ticket keys from the secret with rotation, client ticket storage with the
    transport parameters, NEW_TOKEN. Tests and the setup benchmark.

    Done (branch `hrpc/quic-resume`), as section "0-RTT and session tickets" says under "As built
    (step 12)". The HRPC test transport's QUIC sessions share one store
    (`test_quic_resumption()`), so the HRPC suites run with resumption: every session after the
    first to a server resumes.

    Tests, `tests/hrpc/hrpc_quic_resume_test.cpp` (`[resume]`, in `hrpc.reactor.quic`):

    - A returning client resumes: no ticket offered the first time and two stored, then four
      sessions resumed (`SSL_session_reused()` on the client and on the server's session, the
      endpoint's `resumed_handshakes` 4), each ticket renewed; a store of its own resumes nothing.
    - A resumed setup is faster than a full one: 21 of each, alternated; the best of each compared
      (in the test program about 3.4 ms full and 2.9 ms resumed, medians).
    - Rotation, one second per period: a ticket of the previous period's key resumes; one made
      late in its period, offered two periods on and within its lifetime, is not decrypted and
      the handshake is a full one with no TLS failure; the next session resumes on its new
      tickets. A server on the same port with another secret takes no ticket; one restarted with
      the same configured secret (`QuicServerConfig::secret`) resumes.
    - NEW_TOKEN under load (Retry UNDER_LOAD with `retry_above_handshakes` 0): the first session
      takes a Retry and gets a token; the next three send it, take no Retry and resume. A token
      used from another address (the client bound to 127.0.0.2, `QuicClientConfig::bind_address`)
      is refused and answered with a Retry, and the new token for that address is taken; a token
      older than its lifetime (300 ms) is refused with a Retry; a server with Retry off sends none.
    - The suites' sessions resume (`open_test_session()`).
    - In `hrpc_quic_mtls_test.cpp`: a resumed cluster session keeps the client's identity (the
      handler sees node-3's fingerprint, the client the server's), and an anonymous client's ticket
      of the public port, put under the cluster port's key by hand, is offered there and does not
      resume (another session ID context), so the server asks for a certificate (alert 116); both
      ports have one secret.

    Setup times, `hrpc_bench`, a new connection and session and its first call, p50 and p99 of
    200, one reactor CPU, other runnable tasks at most 1.1:

    | QUIC setup | p50 | p99 |
    |---|---|---|
    | full handshake | 836 us | 905 us |
    | resumed | 705 us | 752 us |
    | full, behind a Retry | 881 us | 980 us |
    | resumed, NEW_TOKEN token (no Retry) | 717 us | 902 us |

    Resumption saves 130 us, 16%: the server's ECDSA P-256 signature and the client's
    verification of the chain. The Retry costs 45 us (a round trip and a second Initial), and the
    token takes it away. The rest is the key exchange and what a connection costs (sockets,
    fibers, ngtcp2's and OpenSSL's state); TCP's setup is 36 us and h2c's 57, HTTP/2 with TLS
    about 0.8 ms like QUIC (docs/performance-round.md, "The TLS handshake").

    `ctest --preset dev` passes 328 of 328 after steps 11 and 12, rebased on dev 5b07e8e91 (the new cases run inside
    `hrpc.reactor.quic`).
13. 0-RTT, off by default: enable early data in OpenSSL for QUIC, the replay-safe flag and the
    early-call option, holding non-replay-safe calls until the handshake completes, rejection
    and resend. Tests including the replay.
14. eBPF routing by connection ID, if step 11's forwarding numbers call for it.

Datagrams are not on the list; they come with the first application that needs a lossy channel.


## Decisions

Answered by the owner on 2026-11-28 (the main session's recommendations, accepted):

1. Flow-control defaults are small: 64 KiB per channel and 32 channel streams per connection
   (about 2 MiB of unread data per connection plus calls). A cluster profile with larger windows
   is configured for peers that need throughput.
2. The wire is explicitly little-endian on both transports; the header code converts on a
   big-endian host (none is a target today, the code is correct anyway).
3. Channels are fully independent (owner): no order is defined between different channels, or
   between a channel and the response, and the QUIC mapping does not keep one.
4. SESSION_DRAIN is added, to TCP as well.
5. TCP's BUFFER_RESET becomes a credit that carries the consumed bytes. This changes the TCP wire
   protocol; TCP stays for compatibility with the new form, and both transports then count
   flow control the same way.
6. One UDP port serves HTTP/3 and public HRPC (ALPN dispatch); cluster peers use a separate
   port with mTLS.
7. Placing sessions on the CPU that owns a shard is deferred; it needs its own design.
8. The QUIC layer is its own library, `runtimes/quic`, from the start.
9. 0-RTT is deferred; resumption and NEW_TOKEN are in (step 12).
10. Several sessions per raw QUIC connection: no. WebTransport gives several sessions per HTTP/3
    connection where that is needed.
11. Browser clients are a goal: HRPC over WebTransport is built (steps 15 to 17 below), with the
    same stream mapping.


## WebTransport

HRPC over WebTransport over HTTP/3 (draft-ietf-webtrans-http3) uses the stream mapping above
inside a WebTransport session: the session is opened by an extended CONNECT (RFC 9220,
`:protocol = webtransport-h3` in draft -17, `webtransport` in the drafts the browsers speak; the
server accepts both) on a path such as `/hrpc`; call streams are the session's
bidirectional streams, channel streams its unidirectional streams, and the control streams are
the first stream of each side. The HRPC session logic, framing, flow control and cancellation are
shared with the raw QUIC transport; only session setup and stream ownership differ. Several
WebTransport sessions may share one HTTP/3 connection.

Steps, after step 11:

15. Checks: what nghttp3 1.12 supports (SETTINGS_ENABLE_CONNECT_PROTOCOL, extended CONNECT,
    H3_DATAGRAM, WebTransport stream types and session association), and what has to be ours.
    The current draft revision and the browsers' supported revisions, written into this
    document. Done; results below ("Step 15 results"). The checks were made ahead of steps 3 to
    11, since they decide whether 16 and 17 need a change to nghttp3.
16. WebTransport sessions in the HTTP/3 server and client: extended CONNECT, the SETTINGS, stream
    association, session close and drain, limits per session; tests with our client.
17. HRPC over WebTransport: the provider and application on top of 16, the HRPC suite over it, and
    a browser check (a small page using the WebTransport API against a local server, run by hand;
    instructions in this document).

Steps 16 and 17 are deferred (owner, 2026-11-28). nghttp3 cannot send the SETTINGS that browsers
wait for before they open a session (see "Step 15 results"), the upstream support waits for the
RFC, and the browsers speak draft-02 while the draft is at -17. They are taken up when the RFC
and nghttp3's support land, or when a browser client is needed; the fallback then is a small
local nghttp3 patch that sends the settings. The raw QUIC transport (steps 5 to 11) does not
depend on them.

### Step 15 results

Checked 2026-11-28 against the installed `/usr/include/nghttp3/nghttp3.h` (identical to the
v1.12.0 tarball's) and the nghttp3 v1.12.0 sources; file and line references are to those
sources. Web pages are cited by URL.

What nghttp3 1.12 gives:

- SETTINGS_ENABLE_CONNECT_PROTOCOL (0x08): sent from `nghttp3_settings.enable_connect_protocol`
  (header line 1744), by a server only; `conn_new` clears it on a client (`nghttp3_conn.c`:331).
  Receiving is inverted in 1.12: the client ignores the server's 0x08 and the server records the
  client's (`nghttp3_conn.c`:1957-1976), so our 1.12 client cannot learn from nghttp3 that a
  server allows extended CONNECT. Fixed in nghttp3 1.14
  (https://github.com/ngtcp2/nghttp3/pull/440).
- Extended CONNECT: the server accepts a CONNECT with `:protocol` when it enabled the setting and
  the request has `:scheme`, `:path` and `:authority` (`nghttp3_http.c`:506-511, 699-722). It
  does not check that its SETTINGS reached the client first. In 1.12 a `content-length` on an
  extended CONNECT is still enforced (ignored from 1.16,
  https://github.com/ngtcp2/nghttp3/pull/504); browsers do not send one. The client side
  (`nghttp3_conn_submit_request`) does not validate pseudo-headers, so `:protocol` passes. The
  CONNECT stream stays open both ways while the data reader returns WOULDBLOCK, and its DATA
  arrives through `recv_data`, so it can carry capsules; parsing them is ours.
- H3_DATAGRAM (0x33): `nghttp3_settings.h3_datagram` (header line 1749), sent
  (`nghttp3_stream.c`:365) and received with its 0/1 check (`nghttp3_conn.c`:1977-1987). There is
  no datagram API, no quarter-stream-ID handling and no capsule parser; the maintainer keeps
  datagrams on the application side, over ngtcp2's DATAGRAM API
  (https://github.com/ngtcp2/nghttp3/pull/528).
- WebTransport streams: none. A unidirectional stream of an unknown type (0x54) gets
  STOP_SENDING H3_STREAM_CREATION_ERROR and its data is dropped (`nghttp3_conn.c`:596-598,
  649-661, 688-689), with no hook. A bidirectional stream starting with 0x41 is read as an unknown
  frame whose length is the session ID. A 1.12 client treats any server-initiated bidirectional
  stream as H3_STREAM_CREATION_ERROR (`nghttp3_conn.c`:519-523), which WebTransport allows.
  Our code can take a stream before nghttp3 sees it: `recv_stream_data` hands every stream to
  `nghttp3_conn_read_stream2` (`h3_connection.cpp`:1912, `h3_client.cpp`:817), so a classifier
  there can read the first varint and keep the stream or pass the bytes on. nghttp3 tolerates
  gaps in stream IDs (`nghttp3_conn.c`:462-470), and `nghttp3_conn_close_stream` returns
  STREAM_NOT_FOUND for a stream it never saw.
- Extra SETTINGS: nghttp3 cannot send them (`nghttp3_stream_write_settings` writes a fixed list,
  `nghttp3_stream.c`:341-378) and drops unknown ones it receives (`nghttp3_conn.c`:1993);
  `recv_settings` passes only `nghttp3_settings`. This has not changed up to 1.19.0 (2026-11-02);
  custom settings were declined (https://github.com/ngtcp2/nghttp3/issues/501). This is the
  blocker: every browser waits for the WebTransport setting before it opens a session.
- Upstream: PR "WebTransport" (https://github.com/ngtcp2/nghttp3/pull/442) is open, about 2,400
  library lines, with an API for WT sessions, data streams, capsules and the legacy settings
  codepoints, but no session flow control and no datagrams; its description says it waits for
  the RFC.

The draft: draft-ietf-webtrans-http3-17, 2 November 2026, in working group last call
(https://datatracker.ietf.org/doc/draft-ietf-webtrans-http3/,
https://www.ietf.org/archive/id/draft-ietf-webtrans-http3-17.txt). Its wire elements:

- SETTINGS_WT_ENABLED 0x20b8933b, WT_INITIAL_MAX_STREAMS_UNI 0x2b64, WT_INITIAL_MAX_STREAMS_BIDI
  0x2b65, WT_INITIAL_MAX_DATA 0x2b61. Earlier drafts: 0x2c7cf000 (-15, -16), 0x14e9cd29
  (WT_MAX_SESSIONS, -13, -14), 0xc671706a (-07), 0x2b603742 (ENABLE_WEBTRANSPORT, -02). While
  the draft is not final a client sends the setting of each draft it supports (section 7.1).
- A server sends WT_ENABLED, ENABLE_CONNECT_PROTOCOL, H3_DATAGRAM, a non-zero
  `max_datagram_frame_size` and an empty `reset_stream_at` transport parameter; a client the
  same without the first two (section 3.1). The server does not process WebTransport requests
  before the client's SETTINGS.
- Streams: unidirectional type 0x54, bidirectional signal 0x41, each followed by the session ID
  (sections 4.2, 4.3); resets use RESET_STREAM_AT with a reliable size covering that header
  (section 4.4). ngtcp2 has no RESET_STREAM_AT, so we send RESET_STREAM, as Firefox's neqo does.
- Capsules: WT_CLOSE_SESSION 0x2843 (a 32-bit code and a message of at most 1024 bytes),
  WT_DRAIN_SESSION 0x78ae, WT_MAX_STREAMS 0x190B4D3F and 0x190B4D40, WT_STREAMS_BLOCKED
  0x190B4D43 and 0x190B4D44, WT_MAX_DATA 0x190B4D3D, WT_DATA_BLOCKED 0x190B4D41.
- Errors: WT_BUFFERED_STREAM_REJECTED 0x3994bd84, WT_SESSION_GONE 0x170d7b68,
  WT_FLOW_CONTROL_ERROR 0x045d4487, WT_ALPN_ERROR 0x0817b3dd, WT_REQUIREMENTS_NOT_MET
  0x212c0d48; application codes map into 0x52e4a40fa8db to 0x52e5ac983162 (section 4.4).
- Session flow control is on only when both sides send a non-zero initial setting; without it a
  client opens one session per connection (section 5). Sub-protocols are negotiated with the
  `WT-Available-Protocols` and `WT-Protocol` header fields (section 3.3).
- draft-ietf-webtrans-overview is at -14 (same date) and defines no codepoints
  (https://datatracker.ietf.org/doc/draft-ietf-webtrans-overview/).

The browsers speak older drafts:

- Chromium: draft-02 only. `LocallySupportedWebTransportVersions()` returns `{kDraft02}`, the
  request has `:protocol = webtransport` and `sec-webtransport-http3-draft02: 1`
  (https://chromium.googlesource.com/chromium/src/+/main/net/quic/dedicated_web_transport_http3_client.cc).
  QUICHE knows draft-02 and draft-07 (https://github.com/google/quiche, `quic_spdy_session.h`).
  A Chrome client needs 0x2b603742 = 1 and H3_DATAGRAM from the server.
- Firefox (neqo): draft-02 as well; it sends and requires 0x2b603742, requires H3_DATAGRAM,
  ENABLE_CONNECT_PROTOCOL and QUIC datagrams from the server, does not require `reset_stream_at`,
  uses `:protocol = webtransport` and implements only the 0x2843 capsule
  (https://github.com/mozilla/neqo, `neqo-http3/src/settings.rs`,
  `neqo-http3/src/features/extended_connect/mod.rs`).
- Safari has WebTransport since 26.4 (https://caniuse.com/webtransport). Its draft revision is
  not confirmed; reports say it needs WT_MAX_SESSIONS 0x14e9cd29 (-13, -14) and sends
  `:protocol = webtransport` (https://github.com/quic-go/webtransport-go/issues/265).

So the server advertises 0x2b603742, 0x14e9cd29 and 0x20b8933b together with
ENABLE_CONNECT_PROTOCOL, H3_DATAGRAM and `max_datagram_frame_size`, and accepts both
`:protocol` tokens. Stream types 0x54 and 0x41 and the WT_CLOSE_SESSION capsule are the same in
every revision the browsers use; draft-02 has no session flow control, so one session per
connection without it is the browser case.

What is ours to write, step 16, in lines of product code:

- Sending the WebTransport SETTINGS: a local patch to nghttp3's `nghttp3_stream_write_settings`
  (a list of extra settings in `nghttp3_settings`), 100 to 150; rewriting nghttp3's SETTINGS frame
  on its way out is the alternative and is fragile. Reading the peer's WT settings by looking at
  the peer's control stream before nghttp3, which also covers the 1.12 client's inverted
  ENABLE_CONNECT_PROTOCOL, about 100. Upgrading to nghttp3 1.19 fixes the latter but not the
  former.
- A stream classifier in front of `nghttp3_conn_read_stream2` (0x54 and 0x41, split varints,
  server-initiated bidirectional streams on the client), dispatch of close, reset and unblock to
  the session, unidirectional stream credit (`initial_max_streams_uni` is 3 today on both sides,
  `h3_connection.cpp`:928, `h3_client.cpp`:402): 400 to 600.
- A write path for WT streams beside `nghttp3_conn_writev_stream`, reusing the raw stream I/O of
  step 6: 200 to 300.
- Extended CONNECT on the server (routing, both tokens, the Origin check, `WT-Protocol`, the
  error statuses) and on the client (wait for SETTINGS, open streams with their headers): 600 to
  900.
- The capsule parser and writer: about 200. Session state (close and drain, WT_SESSION_GONE,
  early streams held with a limit and WT_BUFFERED_STREAM_REJECTED): 300 to 400. Error code
  mapping: about 30. Limits per session: about 100. `max_datagram_frame_size` with incoming
  datagrams dropped: about 30.
- Optional: datagrams, 200 to 300; session flow control for -17 peers sharing a connection, 300
  to 400.

Step 16 is about 2,000 to 3,000 lines (2,500 to 3,700 with the options) and 1,200 to 1,800 lines
of tests: 6 to 9 agent-days. Vendoring PR 442 would save about a third of the product code but
means nghttp3 1.19 from a vendored build and a branch that will not merge before the RFC.

Step 17 is the step-6 provider over WT streams: 800 to 1,200 lines. The session ID after the
stream type makes the stream header variable in length, which breaks the 8-byte alignment the
16-byte preamble keeps on raw QUIC, so the provider copies or pads; HRPC codes map into the WT
application range. Plus the HRPC suite over WebTransport (600 to 1,000 lines of tests) and a
browser page with a small JavaScript HRPC framer and Writ encoder for one or two calls (300 to
600 lines). The browser check needs a trusted certificate or `serverCertificateHashes` (Chrome
limits the latter to short-lived ECDSA certificates; not checked here). 3 to 5 agent-days.

Open question for the owner before step 16: how WebTransport SETTINGS get sent (a local nghttp3
patch, the vendored PR, or rewriting our control stream).
