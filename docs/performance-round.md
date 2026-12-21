# The performance round: what is waiting

Correctness came first in the work of 2026-11-27 and 2026-11-28 (docs/error-model.md, "Known
costs"): a slowdown with a named cause did not block a change. This is the list of what was
measured, accepted and left for one round over the whole code base. Each item names where the
numbers are.

Measurements so far were taken on a shared, often loaded machine (an AMD Ryzen AI 9 HX PRO 370,
4 Zen 5 and 8 Zen 5c cores, SMT). The round needs a quiet machine and, ideally, `perf` for
instruction counts (it is not installed; valgrind cannot decode these binaries).


## Reactor

- **An idle reactor uses a whole core:** the event loop polls epoll with a zero timeout. The wake
  word from reactor-queues step 3 (`Reactor::sleep_until_woken()`, membarrier) is the receiving
  half of a sleep; the loop does not sleep yet. docs/reactor-queues.md.
- **The thread-pool handoff:** the buffered file round trip is 27% slower when the reactor and
  the pool worker are on different physical cores (the worker parks on its futex and is woken
  across cores); equal on one core or SMT siblings. A short spin before parking. docs/error-model.md,
  "Known costs".
- **Fiber starvation:** the scheduler is cooperative; the HTTP server has a per-connection byte
  and request budget, but there is no general rule for other long-running fibers.
- **Round trip at 24 reactors:** 9% slower after the SPSC matrix (each iteration reads N tails).
  docs/reactor-queues.md, "Steps 3 and 4, measured".


## Fibers and memory

- **A clock read per fiber switch:** while any fiber waits with a deadline,
  `Scheduler::pick_next()` reads the clock at every switch. A TCP HRPC timeout written as a fiber
  deadline moved the TCP call round trip from 7.3 to 8.5 us (it was moved to a reactor timer).
  Every process with a QUIC or HTTP server pays this today. A timer structure that the scheduler
  checks only when its earliest deadline may have passed. docs/hrpc-quic.md, steps 7 and 8.
- **QUIC timeout bookkeeping:** HRPC over QUIC is 2 to 4% slower after step 7, most likely from
  reading the clock per chunk received, sent and acknowledged; not profiled.
- **Polling reactors in the test programs:** the HRPC test client and server each run a reactor
  per CPU, and an idle reactor polls (above), so a run of `hrpc.reactor.quic` keeps about 48
  threads busy on 24 cores. The resumption test's setups take about 3.4 ms there against 0.8 ms
  in `hrpc_bench --threads 1`; not measured further. docs/hrpc-quic.md, step 12.
- **Small fiber stacks skip the stack cache:** HTTP/2 with 64 KiB handler stacks reached 225k req/s
  on 4 CPUs, 309k to 361k with the default cached stacks. A stack cache per size in the scheduler.
  docs/http-design.md, HTTP/2.
- **Global-heap accounting:** about 6 ns more per allocation on threads that are not reactors
  (one atomic add and one subtract). docs/memory-design.md, "Measurements".
- **The checks on free stay on** (owner's decision): small sizes freed in allocation order are
  6.4 ns against glibc's 4.6 ns. Not to be removed; listed so it is not mistaken for a bug.


## B-tree

- **Mutations 4 to 6% slower, the memory-store leaf scan 9%, SWMR find 5%** after the Expected
  conversion: `ctr_mutate()`'s entry check (two virtual calls) and block handles moved through
  `Expected` on the insert, update and leaf-scan paths (the descent already fills nodes in place).
  docs/error-model.md, "Known costs".


## HRPC

- **Fixed: the packets of a call over QUIC.** Two each way at the server (the caller's FIN after
  the response, MAX_STREAMS returning the call's credit, and ACKs sent alone) are one each way
  since HRPC-over-QUIC step 11; the call round trip went from 19.5 to 13.7 us. docs/hrpc-quic.md,
  step 11.
- **Channel push with real flow control:** about 2,400 ns per message at the 64 KiB window
  against 870 ns before step 1, when flow control never waited. Counting costs about 3%; the rest
  is the producer waiting for credit with client and server on one reactor thread, not profiled.
  docs/hrpc-quic.md, step 1.
- **Document checks:** a call round trip +6%, a channel push +8% from validating each received
  document. docs/error-model.md, "Known costs".
- **HTTP transports:** each message takes an extra fiber hop per side and direction; the read
  path copies once more than TCP. docs/hrpc-transport.md.


## HTTP and QUIC

- **HTTP/3 sends:** each request costs about three packets in and two out, each in its own send;
  small responses never fill a GSO buffer. Gathering several connections' packets into one
  `sendmmsg`. docs/http-design.md, HTTP/3.
- **The writer's yield for HTTP/3:** HRPC over QUIC lets the connection's writer yield once after
  a wake, so that a response and the pending ACK share a packet (`QuicApplicationInfo::
  settle_writes`). With it HRPC over h3 was 13.7 us per call against 16.0 (1.41 packets in and
  1.15 out per call against 1.03 and 1.96), but `http_bench --protocol h3` on one server CPU with
  64 connections of one stream served 31.6 and 27.6 k requests per second against 41.0 and
  33.8 k without it, alternated at load 16 to 20, while the four-CPU rows gained. HTTP/3 does not
  set it; a quiet machine and per-request packet counts would settle it. docs/hrpc-quic.md,
  step 11.
- **The TLS handshake:** a new session with its first call is 0.84 ms over QUIC and about 0.8 ms
  over HTTP/2 with TLS, against 36 us over TCP and 57 us over h2c, on loopback with one reactor
  CPU. Resumption saves about 15% (0.71 ms): the server's signature and the client's
  verification of the certificate; the key exchange stays (OpenSSL 3.5's default key shares
  include X25519MLKEM768, and its ClientHello here is 1,518 bytes, two Initial datagrams). Where
  the rest goes is not profiled. docs/hrpc-quic.md, step 12.
- **HTTP/2 with many streams per connection:** 64 connections x 8 streams does not scale (about
  100k req/s with a 5 ms p50); not investigated. docs/http-design.md, HTTP/2.
- **The QUIC layer move (runtimes/quic):** functionally unchanged, but its performance acceptance
  was not met for lack of a quiet machine; `http_bench` before and after on a quiet machine, and
  the ngtcp2 example client interop list rerun. docs/hrpc-quic.md, steps 3 and 4.
- **Window ceilings per endpoint:** ngtcp2 fixes auto-tuning ceilings before the ALPN is known, so
  an application with small windows on a port shared with HTTP/3 can be tuned up to HTTP/3's
  windows. A correctness-of-limits question for HRPC's channel windows as much as a performance
  one; to be settled in HRPC-over-QUIC step 6.


## Test infrastructure

- **Fixed: examples shared a working directory and a lock file**, so `example.*` could time out
  under a parallel ctest run. Each `example.*` test now runs in its own directory
  (`examples/test-run/<name>` in the build tree); `ctest -R example -j8 --repeat until-fail:5`
  passes.
- **Fixed, ASan:** five SWMR inspection tests failed on LeakSanitizer (`HNode` objects allocated
  with `new` in `swmr_store_history_view.hpp` and never deleted). The history view's snapshot map
  now owns the nodes through `std::unique_ptr`. The full suite passes under the asan preset
  (324/324; the 8 `malloc.*` tests skip because `MEMORIA_REPLACE_MALLOC` is off there).
