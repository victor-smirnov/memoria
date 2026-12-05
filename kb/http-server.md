```writ
{
  id: "http-server",
  title: "An HTTP server on the per-CPU reactor",
  status: "works",
  reviewed: "2026-12-04",

  problem: "Serve HTTP/1.1, HTTP/2 and HTTP/3 from a process built on Memoria, a server per CPU, handlers as fibers next to the process's data.",
  forces: ["one reactor per CPU, no locks", "HTTP/1.1, HTTP/2 and HTTP/3", "TLS", "handlers that read containers in the same process"],

  use_when: [
    "the HTTP endpoints serve data held by the same Memoria process",
    "the process already runs on the reactor, and its CPUs should each serve their own connections"
  ],
  avoid_when: [
    { if: "a production web service, or a proxy in front of services",
      instead: "nginx, Envoy or Caddy; in C++, Boost.Beast, Drogon or Seastar's httpd",
      because: "the server is in development, and it is built only with llhttp, nghttp2, ngtcp2, nghttp3 and OpenSSL 3.5" },
    { if: "the application does not run on Memoria's reactor",
      instead: "a thread-based HTTP library",
      because: "handlers are reactor fibers; the server is started inside Application::run" }
  ],
  alternatives: [
    { name: "Seastar httpd", try_first_if: "a shared-nothing per-CPU C++ server is the point, not Memoria's data",
      fails_when: "handlers read Memoria containers in the same process" }
  ],

  anchors: {
    "runtime.http.server": "5d9570ec09c4f808",
    "runtime.http.server_config": "efa17597a911890d",
    "runtime.http.routes": "d196c6408b2c0bd8"
  },
  stamped_at: "57bd51424",
  docs: ["docs/http-design.md#The server (`runtimes/http`)"],
  examples: ["kb/examples/http-server/routes.cpp"],
  related: ["rpc-service"]
}
```

# An HTTP server on the per-CPU reactor

`http::Server::start(ServerConfig, Routes)` binds, listens and serves on the calling CPU;
`ServerGroup` starts one per CPU on the same port. `Routes::add(Method, path, handler)`:
a handler takes the request and returns `Expected<Response>` (`Response::text(status,
body)`). `ServerConfig` sets the address and port (0: a free one, `port()` says which),
TLS (nullptr: plain TCP), limits, timeouts, and the yield budget that keeps one busy
connection from holding its CPU. `stop(timeout)` stops gracefully: HTTP/1.1 connections
finish their request, HTTP/2 and HTTP/3 ones get GOAWAY.

## How

The example `kb/examples/http-server/routes.cpp` starts a server with a GET and a POST
route, asks it with the reactor's HTTP/1.1 client (`http::Client::connect`, `get`,
`request`), checks a 404 for an unknown path, and stops it.

## Building it

The server is built only where its libraries are: OpenSSL 3.5, llhttp, nghttp2 1.68, ngtcp2
1.15 with crypto_ossl, nghttp3 1.12 (`runtimes/http/CMakeLists.txt`); the example is built
only with it (kb/CMakeLists.txt). Ubuntu 26.04 has them as packages; on 24.04 they are
older there, and are built from source into a prefix named by `PKG_CONFIG_PATH` (the
binaries find them by RPATH).
