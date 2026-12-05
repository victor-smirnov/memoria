```writ
{
  id: "rpc-service",
  title: "A request-response service with streams, between Memoria processes",
  status: "works",
  reviewed: "2026-12-04",

  problem: "Serve calls between processes built on Memoria or Logos: a request with typed parameters, a response with a result or an error, and message channels in both directions within a call.",
  forces: ["calls and streams in one protocol", "structured messages without a separate IDL compiler", "fibers, not callbacks", "many calls on one connection"],

  use_when: [
    "both sides run on Memoria's reactor (or Logos), and messages are Writ",
    "a call needs streams in both directions, with flow control, besides its request and response",
    "handlers are written as plain sequential code in fibers"
  ],
  avoid_when: [
    { if: "a production service, or clients in other languages",
      instead: "gRPC, or Cap'n Proto RPC",
      because: "HRPC has clients only in Memoria and Logos, and it is in development" },
    { if: "browsers call the service",
      instead: "HTTP with JSON today (kb/http-server.md for Memoria's server)",
      because: "HRPC over WebTransport is accepted in the design (docs/hrpc-quic.md), not built" },
    { if: "the application does not run on Memoria's reactor",
      instead: "gRPC, or HTTP from a thread-based library",
      because: "HRPC's sessions are reactor fibers (Application::run)" }
  ],
  alternatives: [
    { name: "gRPC", try_first_if: "the service has clients outside Memoria and Logos",
      fails_when: "messages are Writ documents and handlers are reactor fibers" }
  ],

  anchors: {
    "runtime.hrpc.make_tcp_server": "3556d459cd0ddf4b",
    "runtime.hrpc.open_tcp_session": "30cceab2215f803a",
    "runtime.hrpc.endpoints": "154c738f0659a7e1"
  },
  stamped_at: "4ccfbeed3",
  docs: ["docs/hrpc-transport.md", "docs/hrpc-quic.md"],
  examples: ["kb/examples/rpc-service/word_count.cpp"],
  related: ["structured-documents", "http-server"]
}
```

# A request-response service with streams

HRPC is Memoria's RPC protocol: sessions of calls; a call has a request, a response and
any number of message channels in both directions. Requests and responses are Writ
records. An endpoint is a `UID256`; a handler takes the call's context and returns
`Expected<Response>`; an error a handler returns is the call's error response, and the
session goes on.

## How

The example `kb/examples/rpc-service/word_count.cpp` runs as a test, server and client in
one process on the loopback:

1. `EndpointRepository::make()`, `add_handler(ENDPOINT, handler)`.
2. `reactor::hrpc::make_tcp_server(TCPServerSocketConfig::of_host("127.0.0.1", 0), endpoints)`,
   `listen()`; port 0 takes a free port, `port()` says which.
3. The server's side: `new_session()`, then `handle_messages()` in a fiber.
4. The client: `reactor::hrpc::open_tcp_session(TCPClientSocketConfig::of_host(host, port), endpoints)`,
   `handle_messages()` in a fiber, then `session->call(ENDPOINT, request)` and `call->wait()`.
5. `Request::make()`, `set_parameter(NamedCode, value)`; in the handler
   `context->request().parameters()` and `expect_str` / `expect_i64`.

Channels, cancellation and flow control: docs/hrpc-transport.md and the tests in
`tests/hrpc`.

## Transports

TCP is always built. HTTP/2, HTTP/3 and QUIC (its own ALPN, docs/hrpc-quic.md) are built
only with the HTTP and QUIC libraries (llhttp, nghttp2, ngtcp2, nghttp3, OpenSSL 3.5);
a build without them, like the one this entry was checked in, has TCP only.
