# Adversarial review: the whole of Memoria

Status: in progress. Started 2026-12-10.

Ten rounds of adversarial testing over the parts of Memoria the earlier series did not cover
(the stores: docs/store-spec.md Part E; the SQL engine and the containers:
docs/sql-ctr-review.md; the Merkle tree: docs/merkle-design.md 11). The method is theirs: a
read-only reviewer names candidates with a reproduction; each is confirmed by a test that
fails before the fix, or is listed as not reproduced. Fixes from reading the code alone are
marked so.

Each round lists: reproduced and fixed; fixed from the code; not reproduced (the test kept);
open.

| Round | Focus |
|---|---|
| M-R1 | core memory: the CPU heap, remote frees, malloc, object pools, owned pointers |
| M-R2 | core codecs: SSRLE, VLE, big integers, strings and UTF, UID text |
| M-R3 | packed structures and node validation against crafted nodes |
| M-R4 | fibers, the scheduler, stack overflow, reactor queues and timers |
| M-R5 | reactor I/O: the ring driver, files, sockets, cancellation |
| M-R6 | hrpc: framing, flow control, cancellation, limits |
| M-R7 | HTTP/1.1, HTTP/2, HTTP/3, TLS, QUIC |
| M-R8 | Writ in Memoria: datatypes, the catalog, WritKey, introspection |
| M-R9 | the stores end to end: OLTP, the memory store, branches, copy_to, the Merkle tree |
| M-R10 | tools: kb, datascope, mbt, msql; the series' open items |

## M-R1. Core memory (2026-12-10)

Reproduced and fixed (tests in tests/unit/memoria_review_test.cpp, "[memoria-review]"):

- A pooled object that outlived its ObjectPools (a container holding the last reference to its
  snapshot, whose pools it was allocated from) destroyed the pool inside its own release:
  boost::object_pool::destroy() ran the holder's destructor, which dropped the pool's last
  reference; the pool's destructor destroyed the holder a second time and freed the chunks;
  then the chunk was freed into the freed pool. Valgrind: invalid reads and writes; a later
  test crashed in glibc's malloc. The holder moves its pool reference out before the release,
  so the pool outlives it.
- pool::WeakPtr assigned a null WeakPtr or SharedPtr dereferenced null (SIGSEGV); assignment
  from a SharedPtr did not compile (a comparison of unrelated pointer types), nor did
  object_pool.hpp alone (boost::enable_shared_from_this not included). Copy, then swap.
- pool::UniquePtr::dynamic_cast_to() was a static_cast: a failed cast gave a non-null pointer
  of the wrong type. pool::SharedPtr's failed cast gave a pointer that tested true and held
  null. Both give null; the source keeps the object.
- CpuOwnedPtr's move assignment deleted the old object before taking the source: `a =
  std::move(a->next)` deleted the child with its parent (SIGSEGV). The same order, the old
  reference dropped before the new one taken, was in pool::UniquePtr, pool::SharedPtr (copy,
  move, from UniquePtr), MemHolderHandle (and it had no self-assignment check), Own EMBEDDED
  and the two HOLDING Owns. All take the source first, then release the old.
- allocate_system<T>(n), allocate_system_zeroed<T>(n) and reallocate_system<T>(p, n)
  multiplied n by sizeof(T) unchecked: 2^61+1 uint64_t gave an 8-byte block. The zeroed one
  memset a null result. Null on overflow; the zeroed one is calloc.

Fixed from the code:

- An alignment larger than a CPU's reserved range, on a thread whose malloc goes to its CPU
  heap, terminated as an overrun of the reserve; no request can meet it. ENOMEM, as on the
  global path.
- shared_from_this() of an object being destroyed ignored the failed ref_lock() and returned a
  pointer that drove the count negative: it panics.
- ScopedDtr's move assignment returned `this` (did not compile when used).

Not reproduced (checked by the reviewer and found right): the size classes and their index
tables, span carving and coalescing, the remote-free queue and the heap release handshake,
the malloc contract (malloc(0), realloc(p, 0), calloc and reallocarray overflow, posix_memalign
EINVAL, operator new and the new handler).

Open:

- A remote double free with another free between (A, B, A from a thread of no CPU, before the
  owner drains) relinks A and cuts B out of the queue: B leaks, counted as used. The same
  misuse on the owner's thread is not detected either (only A freed twice in a row is), so it
  is no contract broken; detecting it would cost a check per remote free.
- usable_size() and realloc() of another CPU's live block read that heap's page map while its
  owner writes it: stable values for a live block, but a data race to TSan.

## M-R2. Core codecs (2026-12-10)

Reproduced and fixed (tests in tests/unit/memoria_review_test.cpp):

- U8String and U16String starts_with() and ends_with() had the length check reversed
  (`size() <= str.size()`): "hello" did not start with "he"; a shorter string was compared
  past its end, and ends_with() of one wrapped its offset (an out-of-bounds read).
- U8String and U16String rfind() defaulted pos to 0, so it searched position 0 only
  ("abcabc".rfind("bc") was npos). It defaults to npos, as std::string's.
- The UText over a CU16Provider (ICURegexPattern's provider overloads) broke ICU's chunk
  contract: chunkNativeLimit was the chunk's length, not its native end, so utext_next32()
  reloaded the second chunk forever (a regex over 2001 units with a 64-unit buffer hung);
  a backward access loaded the chunk after the index, and ICU read before it. A forward access
  loads the chunk starting at the index, a backward one the chunk ending at it; a chunk ends
  before the lead half of a pair only (it dropped a whole pair's trail half).
- Its extract terminated and sized the output at the absolute index, not the length written
  (U_BUFFER_OVERFLOW_ERROR for an output that fit).
- UTextCU16Provider::read_to() passed a size where utext_extract() takes a native limit: a
  read at a position past its size panicked (U_ILLEGAL_ARGUMENT_ERROR). make_utext()'s
  shared_ptr holder leaked on close (destroyed, not deleted).
- SSRLE with 7 bits a symbol: 8 symbols fit the data bits but the pattern length field holds
  7; a merged run of 8 encoded as a padding run, the symbols lost. is_fit() and
  max_pattern_length() keep to the field.
- An SSRLE run without the symbol, of a run length above 1, divided by 0 in select_fw_eq()
  and select_fw_fn() (SIGFPE): not found, the run's full length.
- ValueCodec<uint64_t> (the size codec of the string codecs): the header of an 8-byte value,
  248 + 8, wraps to 0 in a byte, and decoded as UINT64_MAX one byte long. Header 0 is no
  short value's (those are value + 1): it reads as 8 bytes. Values written before decode the
  same.
- UID64::from_raw() ignored its argument (`atom_ = v`, the null UID through operator bool):
  the datatype tests' random UID64s were all null.
- ConvertToLongInt and the other integer conversions took "12Kx", "", "K", "-1" as unsigned
  and out-of-range values (ERANGE unchecked, the multiplier's product overflowing).
  ConvertToDouble took ""; ConvertToLongDouble parsed with strtod.
- UnsignedAccumulator<64>'s prefix and postfix ++ and -- were swapped.

Not reproduced (checked by the reviewer and found right): the UID text parser and the UID256
round trip, SSRLE fit and size estimates for 1-6 and 8 bits, padding, split, merge and
compaction, 1-bit rank and select, IOSSRLEBuffer, ValueCodec<int64_t>, the big accumulator,
the stream short reads.

Open:

- ValueCodec<cpp_int> writes one length byte for up to 32 limbs (2^2047 decodes as 0) and its
  length() reads 3 of 4 length bytes in another order than decode(); its tests are disabled
  and no container uses it.
- The ValueCodecs' decode(buffer, value, idx, limit) ignore the limit: truncated input reads
  past its end (the packed structures validate their sizes first).
- U8String::to_u16() and the other conversions stop at an embedded NUL (-1 as the source
  length) and panic on invalid UTF-8 (icu_assert_ok).
- Dead code: tools/u64i_56_vlen.hpp (decode returns size, not size + 1), bigint_codec.hpp and
  cppbinfloat_codec.hpp (includes of paths that do not exist), SSRLERun::remove (calls a
  Traits::remove that does not exist).

## M-R3. Packed structures and their validation (2026-12-10)

A block reaches validation only with its seal and its parent's hash right (docs/merkle-design.md),
so a node that passes them and is still damaged is a writer's bug or a forged Merkle path;
validation is the second line. Its gaps below let such a node through to readers that index
out of bounds.

Reproduced and fixed (tests in tests/unit/packed_validation_test.cpp, "[memoria-review]"):

- A raw slot marked allocatable passed PackedAllocator::validate(). Every move of the slots
  rewrites the back-offset of each allocatable slot (reattach_allocatables()), into a raw
  slot's data: a Varchar buffer's first offset, then insert_space() moved ~2^64 bytes. The
  allocator does not know its slots' types (a root's metadata, an allocatable structure,
  zeroes its header at init: back-offset 0 is valid there, and a check at the allocator
  refused every node), so the owner of a plain-data slot checks it is not marked
  allocatable: the buffers' data and offsets blocks, the SSRLE symbols block, the allocation
  map's bitmaps and indexes (PackedAllocator::validate_raw_slot()).
- PkdSSRLESeq's validation checked that the size index sums to the size, not each block's
  row, nor the sum index. A row moved to another block, the total kept, passed; rank, select
  and the optional buffers' value positions (rank of the bitmap) read the rows, an optional
  buffer past its array. Validation runs the sequence's check() (the rows against the runs)
  when it has an index: one more walk of the runs, at load.
- A run's pattern longer than its code word passed into decode_unit_to(), whose run-length
  bits wrap and whose shifts reach 64 and more (undefined behaviour inside validation). The
  pattern is checked against the run's units first.
- PkdAllocationMap's validation checked sizes only: an upper level bit 0 over allocated blocks
  passed, and select_fw() at that level handed them out again. Validation runs check() (the
  levels against each other and their indexes).
- PkdSSRLESeq select_bw_gt() and select_bw_ge() without a start counted the symbols other than
  `symbol` (rank_neq): wrong positions. count_bw() counted the other symbol before the run
  too (off by one); the reference in tests/reactor had the same formula.

Fixed from the code (a damaged node passes the seals only forged, see above; every real node
of the suite passes the new checks):

- A node's stream slots were validated only when not empty (dispatchNotEmpty): an empty one
  passed and readers took it as a null structure. Every stream slot is required.
- A root's metadata slots other than the first were optional, and the container reads them
  without a check (properties, references): an empty one aliased the next slot. On a root all
  are required.

Not reproduced (checked by the reviewer and found right): PackedAllocator's header, layout and
offsets; nested allocators' back-offsets; PackedDataTypeBuffer offsets and index rows; the
short-index clamps of the sum searches; variable-size insert, remove, resize, copy, split
and merge; SSRLE run bounds and segments; branch child IDs; PackedMap and PackedTuple sizes.

Open:

- An LMDB store whose first snapshot fails to load a block (begin(), post_init()) frees, when
  destroyed, memory LMDB's environment then uses (valgrind: mdb_env_close() reads a block the
  snapshot's destructor freed; glibc: double free). Seen when validation refused a block
  during this round. Fixed in M-R9 (a double abort of the transaction, not the block cache).
- PkdSSRLESeq paddings may cross a block boundary only as far as the index check sees it (the
  rows of the blocks then disagree with the runs): there is no direct check.

## M-R4. Fibers, the scheduler, reactor timers (2026-12-10)

Scope: runtimes/fibers (stacks, the scheduler, deadlines of sleeps and waits, the idle hook),
reactor timers (linux_timer, the timerfd message), the ring driver's idle hook. Tests:
tests/unit/fibers_test.cpp, tests/unit/ring_driver_test.cpp ("M-R4: ..."),
tests/reactor/tests/reactor/timer_test.cpp (ReactorSuite/Timer*).

Fixed (each with a test that failed before the fix):

- A fiber's stack had a guard of one page. A frame larger than a page (C++26 zeroes a local
  array: the memset starts at the frame's bottom) jumped the guard into whatever lies below
  the mapping: another fiber's stack, whose control block sits at its top. The guard is
  64 KiB (Stack::GUARD_SIZE; address space only). A frame larger than the guard still jumps
  it: -fstack-clash-protection would close that, at a probe per page of large frames.
- A fiber's function with captures larger than the stack was copied below the mapping
  (Scheduler::create() did not compare). It now panics, in the user's terms, when the
  function takes more than half of the stack.
- A wait or sleep of a "forever" duration (nanoseconds::max(), hours::max()) overflowed
  `now + duration` and timed out at once. Deadlines saturate (detail::deadline_after()), in
  sleep_for, wait_for and the cross-clock variants.
- A reactor timer started after 0 armed the timerfd with 0, which disarms it: the timer never
  fired and stayed running. A start of 0 is the earliest expiry; a negative time, and a repeat
  of 0 with a count above 1, are INVALID_ARGUMENT.
- Firings missed while the reactor's thread was busy (the timerfd's count above 1) ran the
  function once and took the whole count from the timer's: a timer of 5 ran 1 time. The
  function runs once per firing, up to the count.
- The fiber that ran a timer's function called it through the timer: a timer destroyed while
  its function slept freed the function's captures under it (SIGSEGV). The fiber shares the
  function.
- The scheduler's idle hook (the ring's reaper) did not wait in the ring while a timer was
  pending: the scheduler then slept until the timer, and a completion with the fiber waiting
  for it waited for the timer (a 30 ms pipe read took 500 ms with a sleep of 500 ms beside
  it). Without a timer it waited in the ring alone, and a wakeup from another thread waited
  for a completion. The hook now gets the time to the earliest timer and waits in ppoll() for
  the ring's eventfd, the timeout and a thread eventfd that the parked scheduler's waker
  writes.

Fixed from the code:

- The timerfd's count was read into an uninitialised word, and a spurious readiness (EAGAIN)
  took it as firings. A failed read is no firing.

Open:

- `now + timeout` without saturation in HTTP and QUIC timeouts (h2/h3 connections, clients,
  servers' drain): M-R7.
- ~Scheduler with fibers still sleeping abandons their stacks (a leak, by design so far).

## M-R5. Reactor I/O (2026-12-10)

Scope: the io_uring wrapper (IoRing), the store's ring driver and I/O queue, the reactor's
epoll and AIO poller, pipes, buffered and DMA files, TCP and UDP sockets. Tests:
tests/reactor/tests/reactor/io_review_test.cpp (ReactorSuite).

Fixed (each with a test that failed before the fix):

- A pipe end closed while a fiber waited in read() or write(): close did not wake the end's
  waiters, and the fiber stayed suspended for ever (woken, it would have read fd -1). Close
  wakes them; they return 0.
- detach() of a pipe end that had read its end of stream (or got EPIPE) handed out the fd and
  kept it, registered and owned: the stream's destructor closed the caller's fd (or another
  one that reused its number). Such an end is detached as any other; a closed end is CLOSED.
- Positional reads and writes of a buffered file ran a seek and a read in the thread pool:
  another fiber's seek came between them and the wrong block was read. They are pread() and
  pwrite(), the position moved after them.
- More DMA reads in flight than the reactor's AIO context holds: io_submit() failed with
  EAGAIN and the fiber retried at once, the event loop that frees the slots never ran (the
  reactor spun for ever; 1000 concurrent reads). The fiber sleeps 100 us and retries; also
  when nothing was submitted.
- accept() reported the server's own address and port as the peer's (hrpc logs, connection
  errors). It reports the peer's.

Fixed from the code:

- A UDP socket's readiness message queued twice before it was finished (an EPOLLIN, then an
  EPOLLOUT from the next poll) kept the second event's flags only: the readers were not woken
  and, the socket edge-triggered, waited for the next datagram. The flags accumulate until
  finish().
- The old-kernel discard fallback (EOPNOTSUPP from the ring's block command) handed the held
  discards to the helper still marked COMMAND: their helper's result was lost (an error
  reported as success) and the count of discards in the kernel decremented below zero.
- The AIO poller compared io_getevents() with -EINTR; the call is the raw syscall (-1 and
  errno). A failure now panics with the error, not std::terminate after a cout.
- The reactor's epoll fd leaked (one per reactor); it is created CLOEXEC and closed. TCP
  sockets, listening and accepted, are CLOEXEC (child processes inherited them).
- A listening socket was level-triggered: with connections queued and no fiber in accept(),
  every epoll_wait returned at once. It is edge-triggered; accept() calls until EAGAIN.
- The buffered file output stream did not truncate the file it rewrote. The ring driver's
  discard helper leaked its eventfd when its thread could not start.

Not reproduced (the reviewer traced them and found them right): IoRing make/submit/reap and
linked chains; the ring driver's iovec limits, short transfers, EINTR/EAGAIN retries and link
cancellation; socket close draining pending events; TCP connect errors; UDP MSG_TRUNC, GRO,
partial sendmmsg and the GSO fallback; read_fully/write_fully at EOF.

Open:

- A UDP send that gets ENOBUFS waits for EPOLLOUT on an edge-triggered socket whose buffer is
  not full: with none of its packets in flight, no edge comes. A timed retry is needed.
- EINVAL from the ring's block discard command (an unaligned range on a partition) is read
  as "kernel before 6.12" and turns ring discards off for good.
- The buffered file output stream turns a short write into an error, without a retry.

## M-R6. hrpc (2026-12-10)

Scope: sessions, calls, contexts and channels (runtimes/include/memoria/hrpc, runtimes/hrpc_*),
the TCP and HTTP transports and the server's drain (runtimes/reactor/reactor/hrpc). The QUIC
stack itself is M-R7's. Tests: tests/hrpc/hrpc_failures_test.cpp and hrpc_http_test.cpp,
"[memoria-review]", on every transport.

Fixed (each with a test that failed before the fix):

- The HTTP transport read messages up to MESSAGE_SIZE_LIMIT (256 MiB), not a session limit,
  and allocated the declared size for a header alone, unchecked (null under memory pressure,
  then a memcpy to it). A peer's 8 bytes reserved 100 MiB and the session waited for the body
  for ever. HttpSessionOptions::max_message_bytes (64 MiB by default) is checked before
  anything is read, and the buffer grows with what arrives, as on TCP.
- A second RETURN for a completed call unregistered it: its input channels, open by design
  after the response, no longer got messages, closes or the session's end, and a fiber in
  pop() hung for ever. The call stays registered.
- A CALL with the ID of a running call was dropped without an answer, after its channels
  were declared again over the running call's. It ends the session with PARSE_ERROR.
- A server's stop() with a drain of milliseconds::max() overflowed `now + drain` and closed
  every session at once, failing the running calls (TCP, and HTTP's stop). Saturated.
- A handler's cancel listener ran once per cancel: a CANCEL_CALL, the session's end and the
  read loop's end (3 times). It runs once.
- A call's completion function ran in a fiber on `this`, after the call could be released
  and its pool slot reused (a freed call, or another call's response); one set after the
  completion never ran. The fiber takes the function and the response; on_complete() after
  the completion runs it.

Fixed from the code:

- The TCP transport did not check its message buffer's allocation and reallocation (a
  failed realloc leaked the block and the read went to null). Both transports panic on a
  failed allocation, in their terms.

Not reproduced (the reviewer traced them and found them right): TCP framing bounds and
growth; header validation; Writ document checks; channel codes and counts; credit
monotonicity and the window check; messages for unknown or released calls; negotiation;
session end waking every waiter; handler fibers keeping the session alive; call accounting;
the drain's limits and refusals; the write timeout's watch.

Open:

- stop() does not keep its drain deadline against a peer that stopped reading: drain() and
  close() write SESSION_DRAIN and SESSION_CLOSE under the write mutex, each up to the write
  timeout (30 s; for ever with 0), one session after another.
- No per-session byte budget: a peer can make the server buffer up to the window plus one
  message per channel, for handlers that don't read their inputs.
- A cancelled handler's input channels end as a clean end of stream (pop() false).

## M-R7. HTTP/1.1, HTTP/2, HTTP/3, TLS, QUIC (2026-12-10)

Scope: runtimes/http (the HTTP/1.1 server and client, the HTTP/2 and HTTP/3 connections and
clients), runtimes/quic (the ngtcp2 endpoint, client and server), the TLS glue. Tests:
tests/http/h1_test.cpp, h2_test.cpp, h3_test.cpp ("mr7").

Fixed (each with a test that failed before the fix):

- The HTTP/2 and HTTP/3 clients lost connection-window credit: a response that ended (END_
  STREAM, FIN) before its body was read closed the stream, and neither the close (which gave
  back the bytes of a stream the server had not ended) nor read() (an open stream's only)
  returned them. With a window of 64 KiB the 63rd request of 1 KiB stalled; against a server
  without stall deadlines, for ever. The close returns the unread bytes.
- Timeouts of milliseconds::max() ("none") overflowed `now + timeout` into the past: every
  connection of the server timed out at once (header, body, idle and write timeouts, the h2
  keepalive, the stop's drain, the clients' waits). Deadlines saturate (fibers::detail::
  deadline_after()); to_quic_duration() saturates at UINT64_MAX (ngtcp2's "none") and an
  unbounded idle timeout is none.
- The HTTP/1.1 client kept a response head without a limit (1 MiB of header lines here; a
  server could send more for ever). ClientConfig::max_head_bytes (64 KiB) fails it with
  OUT_OF_SPACE.
- The HTTP/1.1 client wrote a request's method, target and fields as given: CR LF in a value
  or the target wrote fields, or a second request, of the caller's (here the pipeline broke
  and the client crashed). check_client_request() refuses them, and the fields the client
  writes itself; the HTTP/2 and HTTP/3 clients run it too (pseudo-fields, connection fields).

Fixed from the code:

- The HTTP/2 and HTTP/3 clients kept a response head without a limit, and HPACK and QPACK
  references make a few bytes on the wire into kilobytes each (about 600 MiB per response).
  max_head_bytes (64 KiB, as HPACK counts) resets the stream; the response fails with
  OUT_OF_SPACE.

Not reproduced (the reviewer traced them and found them right): llhttp in strict mode (CL and
TE, duplicate lengths, Host), the server's head, field and body limits, pipelining; client
TLS verification, hostnames and ALPN; the h2 server's flow control, HPACK bomb handling,
CONTINUATION and reset floods, stream lifetimes; the h3 server's stream credit and QPACK
limits; the QUIC endpoint's tokens, stateless resets, Retry and close/drain.

Open:

- A request body cut short by an early response on HTTP/2 and 3: a handler that answered
  before it read the whole body reads an empty span (a clean end) after the stream closed,
  not an error.
- Http2Stream and Http3Stream hold their client by a raw pointer: read(), write() or
  response() after the client was destroyed is a use-after-free (only the destructor is
  safe).
- hrpc.reactor.quic.faults ("drain under loss") failed once in a full run under load (the
  client's session did not end within 10 s); it passed in four runs after, alone and in the
  full suite. Not investigated in this round.

## M-R8. Writ datatypes, the catalog, WritKey, tables (2026-12-10)

Scope: the datatype catalog and its Writ user datatypes (core/writ), WritKey (images, order,
hash, check, the builder), the containers' key entry points, the tables' values
(dsl-engine/tables). A WritKey is a compactified Writ image compared by the values' Writ
order, not an order-preserving byte encoding: the encoding bugs of such (signs, -0.0, NaN,
prefixes) do not apply; the order itself was checked. Tests: tests/unit/writ_key_test.cpp,
tables_test.cpp ("M-R8").

Fixed (each with a test that failed before the fix):

- The tables' value_equal() and value_hash() were Writ's equality and hash, which take an
  Interval by its bytes (1 mon != 30 days) and a NaN as unequal to itself, while
  value_order() makes both pairs equal: an equality binding and a range over the same value
  disagreed, and the law checker's uniqueness and order disagreed. Equality is the order's
  (writ_value_order(), exported from WritKey's), the hash WritKey's (writ_value_hash()).
- A tuple key image whose arrays share objects (each [next, next], 60 levels, 2 KB) passed
  the image check, and the order's walk in the key check took 2^60 steps on the store's
  thread (Logos' image check accepts shared and cyclic objects). The key check and the
  builder refuse an image whose reachable objects outnumber its words.

Fixed from the code:

- WritKeyBuilder::finish() took a value that outgrew start()'s reserve (the chunk moved, the
  value pointed to the freed one) or another document's. It checks the value is in the
  builder's chunk as it was at start(). (The test passes before the fix too: the stale value
  happened to fail the type check.)
- register_writ_datatypes(): two threads' first initialisations could both pass the
  "registered?" check, and the second registration panicked. One step under a mutex.

Not reproduced: a WritKey declaration with a suffix after the digits (31xyz): Logos'
Datatype::parse() refuses it before the digits are read (kept as a test).

Checked and found right (the reviewer): numbers' order (-0.0, NaN, subnormals, U64 above
INT64_MAX, F32 against F64, decimals of different scale); the tuple fast path against
writ_order; WritKey's hash against its order for every Ordered type; conversions' range
edges; the catalog (constexpr, sorted, no collisions; an unknown stored type hash is an
error); key checks at every container entry point.

Open:

- Without the user datatypes registered, temporal and UID keys order by raw words (negative
  timestamps after positive): every path that makes containers initialises first today.

## M-R9. Stores end to end (2026-12-10)

Scope: the LMDB store, the memory store (snapshots, branches, pack, its image file), copy_to,
the stores' open paths. The block layer and allocator of the SWMR and OLTP stores had ten
rounds of their own (docs/store-spec.md). Tests: tests/unit/store_inspect_test.cpp ("M-R9").

Fixed (each with a test that failed before the fix):

- LMDB: a snapshot whose post_init() failed (a block validation refused) aborted its
  transaction, and its destructor aborted it again. A write transaction is the environment's
  own: the second abort freed it, and mdb_env_close() read and freed it again (the double free
  open since M-R3; a segfault here). Read-only snapshots the same; a failed mdb_txn_commit()
  (which aborts the transaction itself) was aborted again by commit()'s caller, and by the
  store's constructor. Each transaction is aborted once.
- LMDB: the superblock's own size field was trusted at open; the first commit copied that many
  bytes into the record's buffer of 4032 (a heap overflow from a damaged file). A size other
  than the record's is CORRUPT_DATA at open.
- Memory store: pack() deleted a history node and kept it in the snapshot map; find(),
  describe() and snapshot_status() of its ID locked the freed node's mutex. pack() runs in
  every store() and load(). The map forgets the node.
- Memory store: a snapshot's memory_stat() locked the snapshot's and the store's mutexes with
  std::lock() and no guards: both stayed locked, and any other thread's call to the store hung.
- Memory image: a sealed file whose format byte was changed to "unsealed" skipped the checksum
  (the stream loader ignores the trailer), against law 2 of docs/memory-store-image.md. A file
  with a whole trailer and the unsealed byte is refused.

Fixed from the code:

- Memory store: a snapshot dropped by its destructor counted itself inactive before dropping:
  a store() waiting for no active snapshot woke and walked the node while its blocks were
  freed. It is counted inactive after the drop.
- LMDB is_my_file(): a failed open() was read, closed and compared unsigned.

Checked and found right (the reviewer): the LMDB writable cache's ownership (malloc'd copies)
and the read-only cache's (the mmap); snapshots keep the stores alive; LMDB open errors for
other files and databases; branch removal with snapshots open; drop() moving branch names and
master; refusals of commits of non-active snapshots; the memory image's load checks
(signature, format, profile, counts, seals, hashes); copy_to's refusals and rollbacks.

Open:

- A memory image's block reference counts are taken from the image (the seal excludes them)
  and not recomputed: an unsealed image (format 3) with a damaged count loads, and drops then
  terminate on a negative count or free a shared block early.
- Leaks on error paths: a read-only LMDB snapshot refused for an empty superblock keeps its
  transaction; a failed memory image load keeps its history nodes and block-map blocks.
- A second LMDB begin() on the thread while a writer lives blocks on LMDB's writer mutex (the
  whole thread, with fibers).

## M-R10. Tools: kb, datascope, mbt, msql (2026-12-10)

Scope: the solutions-KB checker (anchor coverage, stamps), datascope (the snapshot index, the
SQL relations, the MCP server), MBT's --explain, msql's line editor and C API.

Fixed (each with a test that failed before the fix):

- kb: the text an anchor covers ended at the first '}' of a requires-expression
  (`f(T t) requires requires { t.x; } { body }`, `concept C = requires (T t) { ... } && ...`):
  the body or the rest of the concept was not in the stamp, so a change to it never made an
  entry stale (K4). The braces of a requires-expression are not the body. Fixture
  tools/kb/tests/fixtures/coverage (demo.constrained, demo.requires_params, and
  demo.requires_clause, a clause whose braces are the body).
- kb: `kb stamp` of an entry that breaks the schema (anchors written as a list) rewrote its
  anchors as `{}`, exited 0, and the entry then passed `kb check`. It refuses (fixture errors,
  array-anchors).
- datascope: a snapshot history whose parent links form a cycle (a damaged store) was indexed
  at 0: snapshot 0's children were overwritten and the cycle's snapshots vanished, or, all on a
  cycle, an empty vector was indexed (a segfault in the test). Each cycle is cut at its least
  member, which becomes a root. The index is a free function now, index_snapshot_tree()
  (tests/unit/introspect_test.cpp, "M-R10").
- kb who: a path from the current directory (`./src/x.hpp:9`, or from a subdirectory) matched
  nothing; it is tried when the root has no such file (fixture entry).
- mbt --explain: the generated file's path (as the build prints it) was "no instance"; the
  directory is dropped (tests/unit/generator_test.cpp).

Fixed from the code:

- datascope sql_rows: a table's read error was dropped (a damaged table looked short) and an
  unreadable catalog looked like no catalog. sql_rows has an `error` column: a row with the
  error after the rows read. Not reached from a file: a memory image's blocks are sealed, and a
  damaged one is refused at load.
- msql: the history file was written 0644 and in place; it is written 0600 (as psql's: it can
  hold passwords) to a temporary and renamed. tests/msql/pty_session.py checks the mode.

Checked and found right (the reviewer): kb's header parsing and its agreement with Writ's
grammar, duplicate anchors, stamp edits; MCP JSON-RPC parsing (Writ's nesting limit, duplicate
keys, id types), the HTTP transport's token, Origin, Host and body-size checks, session ids,
inspect-mode opens; MBT's stale-file removal; pgwire's bounds and message caps; msql's scanner;
the C API's ownership rules.

Open:

- datascope's HTTP transport runs every session's requests on one worker with no time budget
  and ignores notifications/cancelled: an endless query (a recursive CTE) blocks all sessions
  and stop(). Needs a query budget or cancellation (a design change).
- datascope sql_rows collects a table before yielding its first row: LIMIT does not bound the
  read. load_memory() walks children with no visited set (a crafted image with a cycle).
- kb diff: an anchor that moved between files shows only its new file; stamped_at reaches git
  as an argument unchecked (it is repository content).
- The SQL C API's functions are noexcept and allocate: out of memory terminates.
- datascope's shell splits statements without $$ and E'' strings (interactive only).

# Series 2 (M-R11..M-R20)

Asked 2026-12-10, after the first ten rounds: ten more. Areas the first series did not cover
or covered at another level: M-R11 B+tree internals, M-R12 the Merkle tree and block seals,
M-R13 dsl-engine/ee and Datalog, M-R14 fiber synchronization and reactor messaging, M-R15
core tools, M-R16 Writ documents and type declarations, M-R17 lifetimes in the store APIs,
M-R18 sizes from disks and the wire, M-R19 concurrency of SWMR readers and the threaded memory
store, M-R20 the open items of both series.

## M-R11. B+tree internals (2026-12-10)

Scope: containers/include/memoria/prototypes/bt: insert, remove, split, merge, batch insert,
path updates, copy on write; below the API level of Q-R1..Q-R3 and Q-R17.

Fixed (with a test that failed before the fix; tests/unit/ctr_review_test.cpp, "M-R11"):

- After set_new_block_size() grew a container's block size, an entry larger than the old
  leaves passed the pre-check (sized at the new block size) and failed inside the mutation:
  the split that makes room gave the new leaf the old leaf's size. The snapshot failed. A
  new leaf of a split is at least the container's new leaf size. The space a mutation reserves
  counts its nodes at the larger of the root's size and the container's new node size (the
  root keeps its size; reserving at it alone failed the snapshot in an allocation of a new
  1 MiB leaf, two store tests).

Fixed from the code:

- ctr_remove_branch_content() dropped the errors of unref_block() (ctr_for_all_ids() takes a
  void function): a failed unref left the subtrees leaked (no CoW) or referenced (CoW) while
  the entries went and the mutation succeeded. Each error fails the removal.
- split_leaf_in_a_half() kept the entry at the split index in the left half, which then ends
  before it; its only caller, a removal that needs room, would remove past the end. Latent:
  no leaf's removal needs room today.
- The batch insert, moving up without a split at a level, went on into the old next sibling
  without cloning it: a committed snapshot's node under copy on write ("trying to update
  immutable node"). Not reproduced (it needs a start at the end of the last leaf of a
  non-last level-1 node and a batch that fills both halves of a split above); the path is
  cloned there (a no-op for a node of the snapshot).

Checked and found right (the reviewer): range removal in its four cases, the leaf range
removal's splits, the removal's merge cascade, path cloning, node splits and their parent
handling, two-phase merges, the variable branches' group insert, path hints, the integer
widths of counts.

Open:

- A failed ctr_make_room_for_entry() can leave empty leaves; the mutation fails the snapshot,
  so nothing reads them.

## M-R12. The Merkle tree and block seals (2026-12-10)

Scope: docs/merkle-design.md and its code: child hashes in references, M1's sealing at the
commit, E1/S3 checks at loads, imports and copies of containers, copy_to, the snapshot history.
Tests: tests/unit/block_seal_test.cpp and tests/unit/store_inspect_test.cpp ("M-R12").

Fixed (each with a test that failed before the fix):

- Memory store: copy_new_ctr_from()/copy_ctr_from() (and the import_* twins) put the source's
  root into the directory without a reference, and a replaced root was not released; dropping
  the source then freed the root the copy named (an abort on a negative count in the test).
  copy_*() of another store's snapshot inserted a pointer into that store's memory (its
  clone_foreign_block() was empty). Imports and copies take a reference through
  set_root_legacy() (which counts without making the root mutable: it may be another
  snapshot's); a snapshot of another store is refused.
- SWMR: the history names a snapshot's superblock by its position only; a lost write leaving
  another snapshot's superblock there opened the snapshot as the other one, whose tree passes
  every check. A superblock whose snapshot ID is not the history's key is CORRUPT_DATA.
- OLTP copy_to() with compaction read the source's blocks by ID only (S3, not E1) and sealed
  the copies afresh: a stale leaf the source refuses came out of the copy vouched for by a new
  parent hash. The source is walked through its references' hashes.

Fixed from the code:

- SWMR import_*_ctr_from() took the source's root by ID; M1 then took the seal of the block
  at its position. The root is got through the source's directory hash at the import. Not a
  silent acceptance today: a stale older root has another ID, which the load by ID refuses
  ("the header has ID"); the test checks the hash's refusal.
- A reloaded block of the writing snapshot (written back before the commit) was not checked
  for its ID when it had no write record. check_reload() compares it.

Checked and found right (the reviewer): R1 on every tree edit (clone, resize, split, merge,
root growth and shrink, set_root), mutability by snapshot ID, M1's order after every tree
change, W1-W3 records, superblock root hashes at open, cache attestation of prefetched and
waited-for blocks, seal sizes, the memory store's image checks (S3, E1, root hashes).

Open:

- Counter and eviction-queue chain blocks are sealed alone: nothing ties them to the header's
  consistency point, so a lost write could leave a sealed block two consistency points old
  (wrong counts after a reopen). Needs the CP sequence in each chain block (a format change).
- Walks (ctr_traverse_tree, describe statistics, walk_containers) load children by ID only.

## M-R13. Datalog and dsl-engine/ee (2026-12-10)

Scope: the Datalog front end and engine (dsl-engine/sql/lib: datalog.cpp, datalog_engine.cpp,
dl_eval.cpp, exec.cpp's range; dsl-engine/ee: the IR, the analysis, batches and values) and
the harnesses (mdatalog, sqllogictest). Tests: tests/unit/datalog_test.cpp ("M-R13"); each
failed before the fix (two segfaults, one hang, three wrong results).

Fixed:

- An aggregate in a rule's head was neither resolved nor typed nor in the dependency graph:
  the type check read relation -1 (a segfault). It is an error ("bind it in the body").
- Deep nesting (20000 parentheses or prefix minuses, a chain of 200000 `+`) overflowed the
  stack in the parser, the reader, the analysis or the trees' destructors. Nesting above 200
  levels and clauses of more than 4000 operators are refused before the parse, as SQL's
  check_nesting().
- A body's disjunctions are multiplied out into rules: 26 made 2^26 (out of memory). A clause
  makes at most 4096.
- `_` inside an expression was taken for 0 or "" (`x != _`, `y = _ + 5`). It is an error,
  except as an atom's argument and in `_ = aggregate`.
- range(): the integer one overflowed `b - x` and `-d` for far bounds or a step of INT64_MIN
  (UB; values dropped); it runs in 128 bits. A float step below the spacing of doubles at x
  never advanced (a hang); it is an error, as a step of zero.
- Integer literals and facts out of their type's range wrapped (9223372036854775808 read as
  INT64_MIN); they are errors (hexadecimal and binary literals stay 64-bit patterns). Also in
  ee/values.cpp.
- Integer `^` went through a double (UB beyond 2^63, digits lost above 2^53): integer
  exponentiation, wrapping as the other operators. to_number()/to_unsigned() of a double out
  of range (NaN, infinities) fail the tuple instead of the conversion's UB.
- An empty `.input` delimiter looped until memory ran out; it is an error.

Fixed from the code:

- Output files: a write error (a full disk) was success with a short file. `.printsize`
  counted dead rows after step(), unlike size().
- sqllogictest compared values flattened: a result of another width with as many values
  passed. The column count is compared with the record's types. It found 15 records in four
  corpus files (columns_read, features, q6, returning) whose types were shorter than their
  results; their types are widened with T, as the missing columns were formatted (their
  values unchanged).
- ee batches (benchmarks and a test only): a layout of more than 64 columns overflowed a
  stack array in merge(); seal()'s comparator decided on the first column whose bits differ
  even when they compare equal (-0.0, 0.0), and NaN broke std::sort's ordering.

Checked and found right (the reviewer): stratification of negation and aggregates, Tarjan's
order, the semi-naive rounds and mutual recursion, division and shift guards, relation
values' hash and comparison, functor bounds, regex errors, type recursion, input arity
checks.

Open:

- mdatalog --expect drops empty lines on both sides: a missing or extra tuple whose text is
  empty is not seen.
- sqllogictest's `R` columns format non-numeric text as 0.000.
- Not reviewed: the incremental step() and the JIT.

## M-R14. Fiber synchronization and reactor messaging (2026-12-10)

Scope: runtimes/fibers (mutex, condition_variable, barrier, latch, promise/future, join and
detach) and runtimes/reactor's cross-thread messaging (SPSC rings, the thread inbox, shared
queues, one-way messages, shutdown). M-R4 covered the scheduler, timers and the idle hook.

No finding reproduced as a failing test; fixed from the code:

- A one-way message (run_at_async) of a const lvalue functor kept a reference to the
  caller's object (Fn deduced as `const L&`): the target CPU called through it after the
  sender's scope ended. One-way messages hold decayed copies of the function and arguments.
- An exception thrown by a one-way message's function, or an Expected error it returned, was
  dropped without a word; it is printed to stderr, as a fire-and-forget shared-queue task's.
- A function that waits (run_at, suspend_fiber, sleep_for, the thread pool) called in the
  event loop's own context (a one-way message with a result, a CPU task, an event-loop task)
  suspended the loop: the CPU hung silently. assert_may_block() refuses it in every build,
  with a message naming the cause (one comparison on the paths that wait).
- The reactor destroyed its scheduler with unique_ptr::reset(), which nulls the pointer
  before the destructor runs the fibers still ready: one calling the reactor would
  dereference null. Not reproduced (the shutdown steps after the loop let the ready fibers
  finish first; tests/http/server_test.cpp reactor_mr14_shutdown_ready_fiber keeps the
  case); the scheduler is destroyed while the reactor still names it.

Checked and found right (the reviewer): mutex hand-off, ownership checks and try_lock;
condition_variable timeouts unlinking waiters (no double resume); barrier, latch, wait_list;
promise/future (set twice, broken promise, get twice, remote wake before suspend); join and
detach misuse; SpscRing and ThreadInbox orderings (no ABA, no lost wakeup); park/unpark and
the wake word; shared queues' ownership; the thread pool's round trip.

Open:

- send_cpu_task() checks accepting(cpu) and then submits: a CPU closing between the two
  loses the task (its CpuOwnedPtr's destructor never runs). Kind-2 messages queued after
  ThreadInbox::close() are never disposed (for_each_left exists, nothing calls it).
- A remote wakeup racing a timed wait would resume a fiber that is not blocked (fatal).
  Latent: no remote waker has a timed wait today (a future::wait_for() would add one).
- A future completed after its scheduler is destroyed wakes freed memory (latent; teardown
  order of datascope's HTTP worker not traced).

## M-R15. Core tools (2026-12-10)

Scope: core/ outside the containers: strings, UIDs and UUIDs, time, the ICU regex wrapper,
child_process, ska::flat_hash_map and the small containers and codecs. M-R2 covered the UTF
conversions, cpp_int, SSRLE/VLE and starts_with/ends_with/rfind.

Fixed, each with a test that failed before (tests/unit/memoria_review_test.cpp, "M-R15:",
and tests/unit/child_process_test.cpp):

- hrpc's map of the peer's calls hashed the peer's call IDs with std::hash (the identity):
  IDs picked against the Fibonacci slot function all land in slot 0, and ska::flat_hash_map
  doubles its table on every probe past log2(slots). 22 such keys made 4M slots; about 40
  exhaust memory. The map uses SeededHash (core/tools/seeded_hash.hpp: a per-process seed
  and splitmix64's finalizer, about 4 instructions).
- SimpleTwoQueueCache::attach() never queued an entry used twice again (Am), so never
  evicted it: LMDB's read-only snapshot cache grew with every block read twice. The
  eviction loops also read an entry through an iterator after erasing it.
- FormatTime padded milliseconds to two digits ("0.05" for 5 ms).
- U8String/U16String find_last_of and find_last_not_of searched position 0 only (their pos
  defaulted to 0); trim_end() left an all-whitespace string (a signed -1 compared as
  SIZE_MAX).
- toString(value, true) streamed the bool parameter `hex` instead of std::hex ("1255").
- ConvertToULongInt skipped only spaces and tabs before the sign check, strtoul all
  whitespace: "\n-1" passed as 2^64-1.
- isEmpty(str, start, end, sep) called a one-character range empty. The Replace* stubs
  (they returned their input; nothing called them) are deleted.
- UUID::variant() read bits 4-6, set_variant() writes 5-7.
- StaticArray::remove() of a full array read past the end; insert and append assert the
  capacity.
- EncodeI64 wrote a header of 64 << 2 into 8 bits for values of 2^63 and more (they decoded
  as 0); the header holds len - 1. The codec included a header that does not exist (it is
  used only by packed tests that are not built).
- A spawned child inherited the parent's signal mask and ignored signals: a child of
  msqld or datascope ignored SIGTERM. posix_spawn gets an empty mask and default
  dispositions.

Fixed from the code, without a test:

- UID256's random generator was seeded with one 32-bit random_device word (2^32 streams per
  thread); UUID::make_random's with the clock's nanoseconds. Both are seeded with 16 words.
- The ICU regex wrapper leaked UTexts: compile() from a provider and make_matcher() never
  closed theirs, and group() deleted without closing the clone ICU makes for an empty group
  (the input leaked with it). The dev build has no leak checker.

Open:

- UID text truncates values that do not fit their fields ({2^60} parses as the null UID;
  {1|42} as metadata 10). The corpus uid_ipv4_qi.tsv records the truncation as the
  Qi-compatible result: refusing it is a contract change.
- UUID::parse lets Boost's exception escape on bad text (an Expected is the rule).
- Other ska::flat_hash_maps keyed by integers from outside would need the same hash; only
  hrpc's was found.

## M-R16. Writ documents and type declarations (2026-12-10)

Scope: Memoria's Writ integration: writ_image/writ_upsert/writ_find over Map and Multimap,
the image check, Memoria's user datatypes and their registration, the catalog's conversions.
M-R8 covered the catalog, WritKey, order and hash; Q-R18 alignment and borrowing.

No finding reproduced as a failing test; fixed from the code:

- writ_image() took a document in one chunk as it was, a document read in place
  (writ_find) too: its bytes are the container's leaf. Put back into its own container (the
  same leaf, the writable snapshot's), the upsert read it while moving the leaf. The test
  written for it stops earlier, by design: the document borrows the leaf, and the packed
  allocator's borrow check panics when the leaf shifts under it (MEMORIA_PKD_CHECKS). In a
  build without the checks the shifted bytes were stored. Only a document that owns its
  memory is taken as it is (one comparison); one over borrowed bytes is compactified.
- register_writ_datatypes() skipped a code already registered without looking at what was
  registered: another component's type under Memoria's code (a Date of 12 bytes) would have
  been used with its size, and from_writ's buffer, sized in words, overflowed. A code
  registered with another name, size or functions panics; Memoria's sizes are whole words.
- The Multimap's writ_find trusted the stored element count: a negative one wrapped, one not
  of whole words was copied before the check refused it, and the buffer was allocated
  outside the error capture (bad_alloc escaped an Expected function). Such counts are
  CORRUPT_DATA; the allocation's failure is an error.

Open:

- writ_find() returns a mutable WritCtr over the leaf's memory: set_root() and the
  in-place setters of its objects write into the store's block (a committed block shared by
  copy-on-write, its Merkle seal then wrong; a fault on a store that maps blocks read-only).
  A read-only document type (in Logos, or a Memoria wrapper) is an API change: design first.
- A document in one chunk is stored byte for byte with the arena's dead content (values
  overwritten or removed, a grown array's old storage, a parser's failed alternatives):
  removed data stays on disk, and WritDoc's equality and hash (raw words) tell equal
  documents built in different ways apart. Compactifying every document costs a copy per
  write on the SQL tables' path; to be measured before it is decided.
- writ_image_root() trusts that a container's documents were checked when written; only
  writ_upsert checks. upsert_key() of a WritDocView and the Multimap's generic batch API
  store unchecked words.

## M-R17. Store API lifetimes (2026-12-10)

Scope: what outlives what across the store API: container handles, iterators and value
references against their snapshots and stores; close and destruction with live handles;
inspection cursors; the pool pointers behind CtrSharedPtr and IterSharedPtr.

Fixed, each with a test that failed before:

- A reader's find() of a system container (SWMR: the directory, the allocation map, the
  history, the BlockMap; LMDB: the directory; the memory store: the null ID, its root map)
  returned the snapshot's own handle, which the snapshot detaches from itself (it would be
  a cycle). The handle did not keep the snapshot: used after it, it read freed memory (an
  abort in the test). The other order did the same: a user's handle on the allocation map
  was detached by a later check(). Refusing these finds broke the introspection (datascope
  reads the system containers through find()); a reader's find() of one gives a read-only
  instance of its own, outside the snapshot's pool, that keeps the snapshot. The writer
  still refuses the IDs (B18); the memory store refuses the null ID on an active snapshot,
  whose changes would free what a second instance reads. The SWMR writer opens the head's
  allocation map with find_pooled(). (swmr_misuse_test.cpp, store_inspect_test.cpp,
  "M-R17:")
- SWMR inspect_block_counters() iterated the store's live counter map: a commit rehashed
  it, close() cleared it, and the cursor read freed buckets (24 counters for 10, 1 for
  119). The cursor holds a copy.
- The memory store's inspect_blocks() on an active snapshot read blocks through their IDs,
  their addresses, which the snapshot's changes between two next() free (3 blocks for 23).
  On an active snapshot the blocks are read when the cursor is made (the SQL engine's
  relation sizes read one through at once).
- pool::SharedPtr and UniquePtr cleared only the holder on reset(), a move and the casts:
  get() and -> still reached the object, in its pool or freed, through a handle that
  tested false. The pointer is nulled with the holder (memoria_review_test.cpp).
- CtrInstancePool::rename() did not compile (nothing instantiated it); deleted.

Open:

- The memory store's store(file) with the default wait (0, forever) hangs when the calling
  thread holds an active snapshot: it waits for a commit that thread would make. Knowing a
  snapshot's thread needs its creator recorded and passed to the counter, and a snapshot
  may change threads; what a wait of 0 means is a contract decision.
- An OLTP writer kept open as a reader after commit is not counted in use, so QUEUE
  reclamation does not wait for it (store-spec RC1, EQ2; still not reproduced).

## M-R18. Sizes from disk and from the wire (2026-12-10)

Scope: lengths, counts and offsets read from untrusted bytes: the PostgreSQL wire in msqld,
the SQL engine's stored rows and arrays, the memory store's image, the stream reader. Not
again: the SWMR/OLTP records (ten store-spec rounds), llhttp/nghttp2/nghttp3 (M-R7).

Fixed, with tests that failed before:

- msqld: a binary array parameter's element type is the client's, and an array type there
  recursed once per level: 100k levels of int4[] in int4[] (2.4 MB in one Bind)
  overflowed the session fiber's stack, and the server went down with every session. An
  array element type is refused (as array_recv does); a count past the bytes is too.
  (tests/msqld/msqld_test.py)
- A dense row's null-map words were read before the row's size was checked: an 8-byte row
  declaring 65535 columns read 1023 words past it (a segfault at a guard page in the test).
  decode() and moved_values(). (sql_dense_row_test.cpp)
- An array cell read from a table or an external relation was used as it was: its element
  count and lengths were trusted, and ArrayView reads without bounds (format_array,
  unnest, cardinality read past the cell). valid_array() walks it once, where it is read;
  a bad one is CORRUPT_DATA. (sql_array_test.cpp)

Fixed from the code:

- The stream reader's strings (the memory image's branch names and snapshot metadata,
  outside the block seals) zero-filled the size read before them, up to 2^63 bytes, before
  a short read was seen; a negative size threw; one past 2^31 was truncated by read(). The
  string grows by what is read, in 1 MiB steps; a negative size is CORRUPT_DATA.
- The SQL engine's large values were reserved by the row's size word before the heap's
  value was compared with it (a length_error outside the error capture).
- A memory image's history whose children make a cycle recursed until the stack overflowed;
  a snapshot reached twice is CORRUPT_DATA.

Open:

- A memory image's block is deserialized before it is validated, and deserialization has
  no bounds: DeserializationData is a bare pointer, and PackedAllocator::deserialize writes
  layout_size_/4 and bitmap_size_ words taken from the image into a block of the image's
  block_size. The block's seal (XXH3, unkeyed) stops random damage but not a forged file.
  Bounds belong in FieldFactory's deserialize (an end pointer) and in the allocator's sizes
  against the block's: a change across every packed structure's serialization; or
  deserialize into a scratch buffer, validate, copy.
- A deep valid history chain in a memory image recurses once per snapshot.
- The msql client runs PBKDF2 with any iteration count a server sends (as libpq).

## M-R19. Store concurrency (2026-12-10)

Scope: the memory store's threads (its mutexes, the history nodes' references, store(),
pack(), memory_stat()) and the SWMR writer's operations across fibers. The block cache,
prefetch and the SWMR history were read and found right (the reviewer's list: BC10,
create()'s rescans, read_through() pins, flush() and evict_one(), end_write(), clear()).

Fixed, with tests that failed before (store_inspect_test.cpp, swmr_readahead_test.cpp,
"M-R19:"):

- linear_history() locked the store's two mutexes with std::lock() and no guards, as
  M-R9's memory_stat(): every other call to the store hung. A guard on mutex_ only.
- store() waited for no active snapshot holding mutex_, which an active snapshot's drop()
  and its destructor's rollback take to end: a snapshot ended on another thread hung both
  threads for good. The wait is without the mutexes; they are taken when the count is 0,
  and held, as a snapshot becomes active only under mutex_.
- A writer's rollback() from another fiber while its commit() was suspended in its I/O was
  accepted: the blocks went back to the pool and the writer lock was released, then the
  commit attached its head over them and its unlock let a second writer begin (an abort
  in the test). prepare(), commit() and rollback() refuse while another of them runs.

Fixed from the code (races without a deterministic test):

- pack() removed a node with a null root and no references whatever its state: an active
  snapshot's destructor nulls the root, then forgets the node, and pack() deleting it in
  between gave a double delete. Active nodes are not packed.
- memory_stat() and parent() referenced a dropped node whose last holder had decided under
  its mutex to free it and was freeing its blocks: read-after-free, and a second do_drop
  at the temporary snapshot's release. A dropped node no one holds is skipped (refused by
  parent()); parent() references the parent under the parent's mutex.
- master() and describe_master() took the master node's mutex from master_ read before
  mutex_ was held; another thread's drop() and pack() could free that node. mutex_ first.
- A container's mutation suspended on a block load went on after another fiber's commit
  (in blocks of the sealed head) or rollback (from the shared pool): only an active
  snapshot is changed.

Open:

- A mutation in progress on one fiber and a commit on another, both in the ACTIVE state:
  the commit's prepare runs between the mutation's steps. Decided 2026-12-10: removed at the
  API level, write transactions become lambdas (docs/write-transactions.md, laws W2-W3).

## M-R20. The open items of both series (2026-12-10)

Not a round of its own: the open items of M-R1..M-R19, fixed or decided. No API contract
binds yet (2026-12-10), so a fix that changes one is made, and the tests pinning the old
behaviour are rewritten.

Resolved by the write transactions (docs/write-transactions.md, 42263c664):

- M-R19: a mutation and a commit on two fibers in one ACTIVE state. A write transaction is
  a lambda; prepare/commit/rollback are internal (laws W2-W3).
- M-R17: the memory store's store() inside an active snapshot hung. Refused inside a write()
  (test "W4: store() inside a write() is refused, not hung").
- M-R9: a second LMDB begin on one thread. One write() per thread (W4/W6).

Fixed (part 1):

- M-R15: UUID::parse threw Boost's exception on bad text. It is `Expected<UUID>`
  (INVALID_ARGUMENT); operator>> sets failbit; the callers that throw say so
  (value_or_throw).
- M-R15: UID texts truncated fields that did not fit ({2^60} read as the null UID, {1|42}
  as {1|10}, a TYPE2 metadata past 8 bits cut) and dropped the fields of a null UID
  ({0|5}, {0|ab}). Each is a PARSE_ERROR; parse(text(u)) == u for every UID. The corpus,
  recorded from Boost Spirit Qi, is now tests/unit/data/uid_ipv4_text.tsv: 271 rows went
  from a truncated value to ERROR, no other row changed.
- M-R2: ValueCodec<cpp_int> matched no cpp_int at all (its specialization took `unsigned`
  bit counts, Boost's backend std::size_t), and its format wrote one length byte for up
  to 256 magnitude bytes (2^2047 decoded as 0) while length() read a 4-byte length in
  another byte order than decode(). A new format: small values in the header, a 1-byte
  or a 4-byte little-endian length; round-trips to 2^20000 in the test.
- M-R2: the codecs' length(buffer, idx, limit) and decode(..., limit) ignored the limit:
  truncated input was read past its end. `limit` is the end of the buffer; an encoding
  that does not fit has length 0 and decodes to nothing (int64, uint64, string, bytes,
  string wrapper, primitive, cpp_int).
- M-R2: dead code removed: u64i_56_vlen.hpp, bigint_codec.hpp, cppbinfloat_codec.hpp
  (nothing included them) and SSRLERun::remove (it called a missing Traits::remove).
- M-R4: hrpc's linger waits (HTTP and QUIC) computed `now + linger` unsaturated; they use
  fibers::detail::deadline_after() as the rest do.
- M-R5: UDP sendmmsg's ENOBUFS waited for a writable edge that the device's full queue
  never gives: a pause and a retry. The ring's discard EINVAL (a range the kernel refuses)
  turned ring discards off for good as if the kernel had no command: that range goes to
  the helper's BLKDISCARD, which reports its error; ring discards stay on (test on the
  partition). The buffered file output stream failed on a short write: it continues it,
  and a write of nothing is the error.

Fixed (part 2):

- M-R2: U8String/U16String/U32String/UWString conversions took the source as NUL-terminated
  (an embedded NUL ended it) and panicked on ill-formed input. The whole content is
  converted; an ill-formed sequence reads as U+FFFD (lossy decoding).
- M-R3: PkdSSRLESeq paddings had no direct check. validate() refuses a padding that does
  not end at its segment's end, as the writer puts them (test: a padding a unit longer).
- M-R6: a cancelled call's input channels ended clean (pop() false), as if the caller had
  sent them whole. They fail with ErrorCode::CLOSED once drained, naming the cancellation
  (do_cancel_channel()); the tests' handlers expect the error.
- M-R6: a server's stop() did not keep its drain deadline against a peer that stopped
  reading: SESSION_DRAIN and SESSION_CLOSE waited in the write path, one session after
  another. Each drain runs in a fiber of its own; past the deadline the sessions are
  terminated (Session::terminate(): the transport closed, no message). The test failed
  before the fix (a stop of 300 ms took past 3 s).
- M-R6: no per-session byte budget. ProtocolConfig::max_session_input_bytes (default 256
  MiB): past it the session reads no more from the transport until its handlers and
  callers read; one message may pass it.
- M-R7: Http2Stream and Http3Stream held their client by a raw pointer. The client's state
  is shared; a stream holds it weakly and fails with CLOSED once the client is gone (tests:
  write, finish, response and read after the client).
- M-R7: a request body cut short after an early response (HTTP/2, HTTP/3) is not
  reproduced: the handler's read() fails with CLOSED when the client drops the rest
  (tests h2/h3_mr20_body_cut_after_early_response pin it).
- M-R8: temporal and UID keys ordered by raw words until InitTypeReflections() ran. The
  datatypes are registered at the static initialisation of the file that orders keys
  (Writ's registry is constant-initialised); a program without any initialisation call
  checks it (unit.writ_datatypes_static_init).

Decided:

- M-R4: ~Scheduler with sleeping fibers leaks their stacks, reported. Unwinding a blocked
  fiber would need a forced-unwind exception (no new exceptions, docs/error-model.md), and
  waiting for sleepers can hang for good (a timer in a loop). A scheduler destroyed with
  live fibers is a programming error the report names.

Fixed (part 3):

- M-R18: a memory image's history was built by recursion, one call per snapshot. The build
  and the history walks (walk_version_tree, walk_containers, free_memory, pack) keep their
  own stacks (test: an image of 100 000 snapshots loads).
- Memory image load: reference counts are recomputed from the child references and the
  history roots (a damaged count in a sealed image no longer frees a live block); blocks no
  snapshot reaches are freed; a load that fails frees its blocks and history nodes. LMDB's
  read-only snapshot aborts its transaction before it reports an empty superblock.
- M-R10: datascope's sql_rows reads a table in batches of 256 rows, each from the row
  number after the last (seek(N); the snapshot does not change), so a LIMIT bounds the read.
  The RowId multimap has scan_at(row) for it (a law in ctr_rowid_multimap_test). load_memory()
  keeps a visited set.
- M-R10: kb diff also diffs the files an anchor was in at the stamp (git grep at
  stamped_at); stamped_at must be a commit hash (7 to 64 hex digits), checked by kb check.
- M-R10: datascope's shell lexes PostgreSQL's dollar quotes, E'' strings and nested
  comments when it decides a statement is complete.
- M-R13: mdatalog --expect keeps empty lines on both sides (tests datalog.expect.*).
- M-R14: a message left in a queue of a CPU whose event loop ended, or dropped from an
  overflow list to it, is undelivered(): one-way messages are disposed, a CPU task runs on
  the thread that finds it (the race of send_cpu_task with a CPU's stop no longer loses the
  deletion). ThreadInbox's destructor drains it (test reactor_queues_test_undelivered).
- M-R14: a future completed after its waiter's scheduler was destroyed reached the freed
  scheduler. A wakeup from another thread goes through the scheduler's lifeline, which
  outlives a scheduler that leaks fibers and says it is gone (test in fibers_test; the old
  use-after-free may pass in a dev build, ASan was not run).
- M-R18: the msql client runs at most ScramClient::MAX_ITERATIONS (10^7) PBKDF2 iterations
  for a server.

Decided (part 3):

- M-R10: the SQL C API's functions are noexcept and allocate: out of memory terminates, as
  everywhere (docs/error-model.md, rule 2); the header says so.
- M-R13: sqllogictest's `R` columns read text as a number, non-numeric text as 0, as the
  reference implementation's sqlite3_column_double does (`I` likewise).
- M-R14: a remote wakeup racing a timed wait stays a precondition of resume_remote() (no
  other wakeup outstanding); no remote waker has a timed wait. A timed future wait needs
  a wait token first.
- M-R15: no other ska::flat_hash_map is keyed by integers a peer chooses: block IDs the
  store allocated, type codes, endpoint IDs the program registers, the client's own call
  IDs (its lookups of a peer's IDs are bounded by the table's probe limit).
- M-R11: empty leaves after a failed make_room stay: the failure fails the snapshot, and
  nothing reads it.

Fixed (part 4):

- M-R12: the walks (ctr_traverse_tree: walk_containers and the container walks; ctr_stats'
  node counts) loaded children by ID only (S3). They load through the references' hashes
  (E1), as a descent does (the stale-leaf test now also opens the map's statistics; it
  failed before the fix).
- M-R17: a committed writer is a reader of its snapshot while it lives (it counts in the
  descriptor's uses), so QUEUE reclamation keeps what a container got in write() and kept
  after it reaches (RC1). Test "OLTP: a container that outlives its write() reads its
  snapshot"; like the internal-API test before it, it also passed without the fix: the loss
  is still not reproduced, the count is kept by construction.
- M-R16: writ_image_root() checks the image (writ_check_image) and returns an Expected:
  upsert_key() of a WritDocView and the batch API store words unchecked, so a read in place
  does not trust them (writ_find() checked already). check_image is structural: words that
  hold no references (all zeros, all ones) are a valid image; a cut image is refused.
- M-R18: a memory image's block was deserialized unbounded, its sizes from its own bytes
  (the seal is unkeyed: a forged file passes it). DeserializationData now ends its source,
  knows its block, and records the packed allocators read: a read past the bytes, a write
  that starts in the block and runs past it, an allocator whose layout leaves its block or
  has fewer segments than its structure, and a parent offset that leads to no allocator of
  the block are refused (CORRUPT_DATA, with the reason); deserialization stops there. Test:
  every word of a block forged with five values and sealed again: 1150 refused, 130 loaded
  and read, no fault (it crashed in UID256 and in a buffer's dimensions before).

Fixed (part 6):

- M-R10: datascope's HTTP transport ran every session's requests on one worker with no time
  budget; an endless query (a recursive CTE without a bound) blocked every session and
  stop(). The SQL engine has an interrupt (docs/sql-interrupt.md): request() from any thread,
  or a budget per statement. A cancelled statement fails with 57014, like any failed
  statement. The executor's row sources poll it every 1024 rows.
  - datascope bounds each request's statements by McpOptions::query_budget (60 s).
  - The HTTP transport takes notifications/cancelled on the reactor:
    - a running request is cancelled;
    - a queued one is answered with -32800 without running.
  - stop() cancels what runs and what is queued.
  - Tests: sql_test "a running statement is interrupted" (I1-I4) and datascope.http.mcp_http_interrupt.
- Q-R16 (docs/sql-ctr-review.md): statement_timeout was accepted and ignored; it bounds each
  statement, the earlier of it and the interrupt's budget. msqld's CancelRequest stays open:
  msqld runs a statement on the connection's reactor fiber without yielding, so it cannot
  read the cancel while the statement runs.
- M-R7: hrpc.reactor.quic.faults "drain under loss" failed in about 1 run in 130: 3 of 400
  runs, 8 in parallel. Cause:
  - Over QUIC, SESSION_CLOSE is the CONNECTION_CLOSE itself, one datagram.
  - The server's closing period is three PTOs, about 3 ms on a loopback (traced: PTO 1.06 ms),
    so the client's PINGs every 200 ms never reached it.
  - With the close lost (5%), the client waited for its idle timeout, 30 s, while the test
    allows 10 s.

  Fix: a session whose peer drained closes itself once no handler runs and no call of its own
  waits, as an HTTP/2 client does after GOAWAY. A call after it is REFUSED, not CLOSED; two
  tests that pinned CLOSED were rewritten. After the fix: 0 failures in 600 runs.
- M-R12: counters and eviction-queue chain blocks were sealed alone. Nothing tied them to
  their header's consistency point, so after a lost write a sealed block two consistency
  points old in the slot's area read as the current one.
  - Format 9: each block names its consistency point, and a read refuses another one.
  - Test "damaged images: counters blocks of an older consistency point": the area of CP 5
    replaced by that of CP 3.
  - Without the check the test image was refused too, by the chain's counts: the count of
    counters grows with the history, and no pair of CPs 1..12 had equal counts. The check makes
    the refusal independent of the counts.
- M-R16: a document that writ_find() reads in place is mutable over the store's block. The
  fix belongs in Logos: over_bytes() documents the bytes as borrowed read-only, and nothing
  refuses a write to them. Logos is not changed from here.
  - The options and a recommendation are in docs/writ-read-only-design.md (draft, waiting for
    a decision); the recommendation is that Logos refuse writes to a borrowed chunk.
  - Meanwhile writ_find()'s comment says that such a document must not be modified, and how to
    copy it to edit it.
  - Done 2026-12-11 with Logos 0.191.0 (`LOGOS_WRIT_BORROWED_READ_ONLY`): a write into the
    borrowed bytes is refused (`read_only`). The gated test found that Memoria's documents were
    not seen as borrowed: `writ_find()` gave `over_bytes()` a `keep` of a null pointer
    (`shared_ptr(nullptr, deleter)`), and Logos tests the chunk's `keep` as a pointer. It is now
    the bytes, in Map's and Multimap's `writ_find()`; the test covers both. With an older Logos
    such a document stays read-only by convention.
- M-R16, dead arena content, decided by measurement (benchmarks/writ_upsert_bench, callgrind,
  10 000 edited 640-byte orders into a Map):
  - Written as it is, an image is 683 bytes and an upsert costs 30 409 instructions.
  - Compactified, it is 640 bytes and costs 41 796 (+37%).
  - The SQL tables do not write Writ images on the row path: only the catalog's objects go
    through writ_image().
  - Decision: writ_image() and writ_upsert() take a WritImageMode, AS_IS by default (the
    cheaper one, as SQLite's secure_delete is off by default). COMPACT writes only what the
    root reaches, so data removed by an edit is not stored.
  - Test "M-R16: WritImageMode::COMPACT writes no dead content".
  - WritDoc's equality over raw words stays: two equal documents built differently are
    equal after COMPACT.
