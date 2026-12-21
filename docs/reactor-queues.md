# Reactor queues

Status: steps 1 to 5 done; 2026-11-27. Step 6, idle sleep: done 2026-12-06 (below, "Idle sleep"; the busy-path A/B still to run).

How work and memory travel between CPUs in the reactor, and what the event loop reads on each
iteration. Steps 3 and 4 replaced the single bounded MPMC inbox per CPU (`SmpBase::inboxes_`,
`atomic_queue::AtomicQueue<Message*, 1024>`) with kinds 1 and 2 below. Step 5 replaced the
unused subscription to shared queues (`Reactor::register_queue`, `MessageQueue`, `tasks_queues_`)
with kind 3, a worker pool on reactors.


## Before step 3

- Every CPU had one inbox, an MPMC queue of 1024 messages. Every other CPU and every
  thread-pool worker pushed into it; the owner popped up to 512 per event-loop iteration.
- All producers of an inbox did an atomic read-modify-write on the same cache line, so the cost
  of a send grew with the number of CPUs sending to one owner. The consumer side was MPMC too,
  with atomics it did not need: an inbox has one consumer.
- `send()` spun in `push()` while the inbox was full. Two CPUs that flooded each other spun in
  their sends and never drained their own inboxes: a deadlock. Step 2 removed it (see "Full
  queues").


## Three kinds of queues

### 1. The SPSC matrix: addressed messages between reactors

One single-producer, single-consumer ring for each ordered pair of reactor CPUs. Only the
sender writes the tail, only the receiver writes the head, so a send and a receive need no
atomic read-modify-write.

As built (step 3, `runtimes/reactor/include/memoria/reactor/inbox.hpp`):

- **Layout.** N x N rings of 1024 slots (`SpscRing`), the diagonal included: a reactor's
  messages to itself go through its own ring. They are one array in `SmpBase`, indexed
  `[receiver * N + sender]`, so a receiver's rings are adjacent. A ring has its published tail
  on one cache line, its head on another, then the slots. The tail is written only when the
  sender publishes, so a receiver's look at an idle ring reads a line that stays shared. The
  positions only one side needs are kept on that side: the sender's write position, last
  published tail and last seen head in its `Outgoing`, the receiver's head in its `Incoming`.
  A slot is 8 bytes: 8 KiB a ring, 4.6 MiB for 24 CPUs; the slots are not initialized, so a
  ring's pages are touched when it is used.
- **A slot** holds a `Message*`, or, with the low bit set, a batch of remote frees for the
  receiver's heap (see "Remote frees over the matrix").
- **Batching.** The sender writes slots and publishes with one release store of the tail:
  every 32 items (`Outgoing::BATCH`), at the end of each event-loop iteration, and at once for
  a request whose fiber waits for the answer (`run_at()`, `run_at_v()`). A reactor publishes
  the replies to one ring's messages before it reads the next ring. The benchmark found b (32
  a publish) and b1 (1 a publish) within 5% of each other, so the batch is kept simple; the
  two "at once" cases are for latency.
- **Finding work.** The receiver reads the tail of each of its N rings once per iteration and
  takes everything published, up to the tail it read (at most 1024 a ring), with one acquire
  load and one release store of its head per ring. There is no pending mask on the send path:
  the benchmark (b-scan against b) showed the mask's fences and atomic OR cost more at 24 CPUs
  than reading 23 idle tails (12 ns per idle iteration).
- **The wake word.** Each CPU has a `WakeWord` for idle sleep. A sender, after it publishes,
  reads the destination's word and wakes it if it is set; that read needs only a compiler
  barrier, because the receiver that goes to sleep pays the full barrier for both sides with
  `membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` (the asymmetric fence Seastar uses). The
  receiver's side: set the word, process barrier, look at all its rings and its kind 2 queue
  once more, and sleep on a futex only if they are empty (`Reactor::sleep_until_woken()`).
  Where membarrier cannot be registered, senders use a full fence instead. The event loop's
  own sleep (step 6, "Idle sleep") is in epoll: a wake-up also writes the CPU's eventfd. While a
  CPU is awake the word costs a sender one load of a line that does not change.
- **Traffic.** Replies to messages, function calls on another CPU, remote frees of memory and
  the releases of CPU-owned pointers.

The draft had a pending mask per receiver to avoid the scan. The benchmark contradicted it at 24
CPUs (see "Measurement first"); the mask is not built. A cheaper mask protocol, or more CPUs (64
and up), can change that.

### 2. A per-CPU MPSC queue: messages from threads that are not reactors

Thread-pool workers, threads that tools and tests start, the main thread before the reactors
run, and a reactor thread outside its event loop are not in the matrix. They send to a CPU
through one MPSC queue per CPU (`ThreadInbox`). The volume is small (a completion per blocking
call), so contention on it does not matter.

As built (step 3): an intrusive stack (Treiber's, the benchmark's c) linked through
`Message::next_out_`. A send is one compare-and-swap of the head; the owner takes the whole stack
with one exchange each iteration and reverses it, so each sender's messages run in the order
sent. The stack has no capacity. What bounds it is a counter of queued messages, `LIMIT` = 4096
per CPU: a send above it spins about 10 us, then sleeps on a futex until the owner takes
messages out (the futex wait of step 2, kept here because this is the one queue a thread with no
event loop can fill without end). A thread that floods a CPU whose event loop is stuck in a long
function is what the bound is for. When the owner's event loop ends (`ThreadInbox::close()`),
senders no longer wait; what they send then is not run, as before. The counter costs a send one
more atomic add, on a line of its own.

### 3. Shared MPMC queues: work without an owner CPU

A shared queue holds tasks that any of its subscribed reactors may run. A reactor subscribes to
it explicitly; a set of CPUs that subscribe to one queue is a worker pool on reactors (for
example, CPUs 8 to 15 for computation while the others serve the network).

- **Bounded per iteration.** A reactor takes at most a small batch from each shared queue per
  iteration, so shared work cannot starve the CPU's own fibers and I/O. An idle reactor may
  poll its shared queues more often.
- **Contention.** All subscribers pop from the same queue, so it keeps MPMC's cost; it is paid
  per batch, by tasks coarser than messages, and only where a pool is wanted. The cost is per
  batch only with a queue that claims a batch with one atomic operation: the MPMCQueue under
  the old MessageQueue paid one per task, and the benchmark shows it at 2.4 to 5.6 M tasks/s
  whatever the batch (see "Measurement first"). Step 5 built the batch-claim ring instead.
- **The task contract.** A task runs on whatever CPU takes it:
  - its allocations come from that CPU's heap;
  - it must not touch CPU-local state of the CPU that submitted it (reactor registrations,
    CPU-owned caches, fibers);
  - objects it hands back travel as CPU-owned pointers, and its result goes back to the
    submitter as an addressed message (kind 1);
  - it must not block: blocking system calls stay in the thread pool.

The thread pool stays for blocking system calls (buffered file I/O today). A worker pool on
reactors is for non-blocking work. If file I/O moves to io_uring, the thread pool has less to
do; that is a separate decision.

As built (step 5, `batch_ring.hpp`, `shared_queue.hpp`, `reactor/shared_queue.cpp`):

- **The ring** (`BatchRing<T>`). A bounded ring of cells with a sequence number each, as in
  Vyukov's bounded MPMC queue, but a producer claims up to a batch of free cells with one CAS of
  the tail, and a consumer up to a batch of filled cells with one CAS of the head. The positions
  are 64-bit counters that only grow; the cell of position p holds p while free for p, p + 1
  while filled, and p + capacity once taken. A claim first counts the cells from its position
  that are in the state it needs, then moves the counter over them. Once a cell is free for p,
  only the claimer of p changes it, and claiming p needs the CAS from the position read, so a
  scan that read a stale position (and saw a cell another thread claimed but has not written
  yet) fails its CAS. A cell's number names one position exactly (free and filled values differ
  modulo the capacity for a capacity of 2 or more), and 64-bit positions do not wrap, so there
  is no ABA on the cells or the counters. The acquire load of a cell's number pairs with the
  release store of the other side, which orders the value; the CASes need no ordering. A
  consumer claims only filled cells and never spins on a producer that claimed and has not
  written (the benchmark's prototype did); a producer stopped between its CAS and its writes
  holds up the consumers of the positions after it until it writes, as in Vyukov's queue. Cells
  are 16 bytes, four to a cache line. The capacity is a power of two, 1024 by default.
- **Consumers.** A reactor subscribed to a queue takes at most one batch from it per event-loop
  iteration (step 5 of the loop) and runs the tasks there, in the event loop and outside any
  fiber, in ring order. The batch is the queue's option: 8 to 256, 32 by default. Idle reactors
  get nothing extra: an idle iteration is short (no fibers to run, an `epoll` every 32), so an
  idle subscriber looks at its queues again within a microsecond or so.
- **Reactors as producers.** A submit on a reactor thread in its event loop never waits. The
  task goes to the reactor's list for that queue (`SharedOutgoing`, one list per queue the
  reactor submits to, linked through `Message::next_out_`), which is pushed into the ring, at
  most 64 cells per CAS: when it holds a batch of tasks, at once for a call (its fiber waits),
  and at the end of each iteration. What the ring has no room for stays in the list, in order;
  after a push finds the ring full, the list is tried again only at the end of the next
  iteration, as the matrix's overflow lists are. A list holds a reference to its queue.
- **Other threads as producers** (thread-pool workers, threads that tools and tests start, a
  reactor thread outside its event loop) push each task into the ring themselves. On a full
  ring they try for about 10 us, then sleep on a futex; a consumer that took a batch wakes them
  (a counter of sleepers and a full fence on both sides, as in the kind 2 queue).
- **Order.** Each producer's tasks enter the ring in the order submitted, and a consumer takes
  ring positions in order, so one consumer runs one producer's tasks in the order submitted.
  There is no order across consumers: two tasks of one producer taken by two CPUs run in
  parallel, and either may finish first.
- **Closing.** `SharedQueue::close()` refuses new tasks: submits and calls fail with
  `ErrorCode::CLOSED`, and threads asleep on the full ring wake with it. The tasks accepted
  before still run on the subscribers. Running them was chosen over dropping them because a
  call's fiber waits for its task and would wait for ever on a dropped one. `Reactor::drain()`
  waits until every accepted task has run, and fails with `CONFLICT` if tasks are left and no
  CPU is subscribed. Tasks still in a reactor's list when its event loop ends, and
  fire-and-forget tasks in the ring when the last reference to the queue goes, are disposed
  without running (`dropped` in the counters).
- **The task contract, where it is enforced.** The reactor threads route malloc to their CPU
  heaps, so a task's allocations come from the heap of the CPU that runs it; the task message
  itself is freed there, a remote free to the submitter. A call's result goes back to the
  submitter's CPU as a message over the matrix (`Reactor::call()` is `run_at()` for a pool).
  Objects handed back travel as `memory::CpuOwnedPtr`, and their destructors run where they were
  made (a test checks it); nothing stops a task from returning a plain pointer. Builds without
  NDEBUG stop a task that calls a reactor function that waits (`run_at`, `call`, `sleep_for`,
  `run_in_thread_pool`, `suspend_fiber`, `drain`) and report a task that runs longer than the
  queue's `long_task_ns` (10 ms by default): one line on stderr per CPU and queue, and a
  counter. A blocking system call is not detected, only its length.
- **API** (`Reactor`): `make_shared_queue(options)`; `subscribe(queue, cpus)` and
  `unsubscribe(queue, cpus)` from a fiber, or `subscribe_here()` and `unsubscribe_here()` on the
  CPU itself, also from a task (the change takes effect after the current batch);
  `submit(queue, fn, args...)` for a fire-and-forget task, `submit_task()` for the same from any
  thread; `call(queue, fn, args...)`, which returns the task's Expected, or Expected<R> for any
  other R, to the fiber that waits; `drain(queue)`; `SharedQueue::close()`, `idle()` and
  `stats()`. A fire-and-forget task whose function fails (an Expected with an error, or an
  exception where they are on) prints the failure to stderr; tasks whose failures matter are
  calls.
- Tests: tests/reactor/queues/batch_ring_test.cpp (the ring on plain threads: capacities 2 to
  1024, random batches of 1 to 64, up to 48 threads on 24 CPUs, every value once and in
  producer order within each consumer; a mutation that releases a cell before reading it fails
  every case) and tests/reactor/queues/reactor_shared_queue_test.cpp, one ctest entry per
  scenario: pools of 4 and 8 fed by reactors, plain threads and a thread-pool worker; a
  reactor that submits ten times the ring's capacity to a queue with no subscribers, and a
  thread asleep on the full ring until consumers wake it; subscribe and unsubscribe while
  producers flood, from a controller and from tasks; close with pending tasks; calls, failures
  as Expected, CpuOwnedPtr results; tasks that allocate and free across CPUs, with
  `check_heap()` on every CPU after; the long-task report and the options' checks. Both run
  under the asan preset too.


## Full queues

A send never spins and never blocks the sending reactor.

- Kinds 1 and 3: when a queue is full, the sender keeps the messages in a local overflow list
  for that destination (for kind 3, the reactor's list for that shared queue) and sends them on
  its next iterations, in order. A message is never
  dropped; the overflow list is bounded only by memory.
- Kind 2: a thread that is not a reactor may block on a full queue (it has no event loop to
  keep running), with a wake-up from the owner when it drains.

This removes the deadlock above for any queue type, and was fixed first (step 2, on the old
inbox).

Step 2, on the old inbox:

- `Smp::submit_to()` is the one way into a CPU. On a reactor thread in its event loop it goes
  through the reactor's `Outgoing`; any other thread used to try 1000 times with a pause, then
  sleep on a futex in the inbox, woken by the owner after each batch it took out.
- While a destination has an overflow list, a new message to it goes behind the list, so each
  destination gets one reactor's messages in the order sent. The list links messages through
  `Message::next_out_`, so overflow allocates nothing.
- When its event loop ends, a reactor keeps flushing its lists to the CPUs that still run (the
  shutdown messages of the others may be in them) and drops the lists of CPUs that stopped,
  whose messages would never run, as messages left in a stopped CPU's queues.
- `Application::send_cpu_task` (the CPU-owned pointer's release) just sends; its own pending
  list and sender fiber are gone.
- In step 2 a send to a destination with a list first retried the list with `try_push`. Under
  a flood those failing attempts contended with the owner's pops: the benchmark's a+ovf
  received 3.6 M msg/s from 4 senders against 16 for a.

Step 3 changed the retry policy and kept the rest. A full ring puts the message on the
destination's list, and so does any send while the list is not empty; the lists are retried
once per event-loop iteration, at its end (`Outgoing::flush()`), not on every send. A message
that goes to a list also publishes what the sender wrote to that ring, so the receiver can take
it. A batch of remote frees does not wait behind a list (frees have no order with messages): it
goes into the ring if there is room, and otherwise stays with the heaps for the next flush.
Kind 2 keeps the futex wait (see above).

- Counters: `Reactor::outgoing_stats()` (messages sent, overflowed, the longest list, flushes
  that found lists, messages moved from lists, dropped, pending, publishes, free batches put
  into rings and those that found the ring full) and `Reactor::inbox_stats(cpu)` (the kind 2
  queue's size, messages taken, blocked sends, wake-ups of blocked senders, sleepers, and the
  CPU's wake-ups from idle sleep).
- Tests: tests/reactor/queues/reactor_queues_test.cpp, one ctest entry per scenario: pair
  flood; fan-in (seven CPUs flood one, order per sender); 4- and 8-CPU ring floods; requests
  under flood on 4 and 8 CPUs; a thread-pool worker asleep on a full kind 2 queue (a plain
  thread fills it while the owner runs a function that does not yield); the wake-up of a CPU
  asleep on its wake word; reactors and plain threads and a thread-pool worker flooding one
  CPU at once, no message lost, each sender in order.


## Remote frees over the matrix

Step 4 (docs/memory-design.md, "Remote frees"). A free on a reactor thread of a block that
another reactor CPU owns does not touch the owner's queue. The block joins a batch for that CPU
on the freeing thread, linked through its first 8 bytes (`memory::start_remote_batches()`, in
Core, which does not know the reactor). A batch of 64 blocks is offered to the reactor at once,
and every batch at the end of the iteration; the reactor puts it into the ring to the owner as
one tagged slot (`Outgoing::send_free_batch()`), and the owner frees it when it reads the slot
(`memory::free_remote_batch()`), in the same pass as its messages. Nothing allocates. This is
Seastar's scheme: frees batched per destination and sent over the per-pair queues.

- A batch whose ring is full stays with the heaps and keeps growing; it is offered again at the
  next flush, not on every free. Under a flood batches therefore grow past 64 blocks (the test
  saw about 85 on average).
- A batch to a CPU whose event loop has ended is freed as other threads free (queued to the
  owner, or freed on the spot when no thread holds the owner's heap). A batch put into the ring
  of a CPU that stops before it reads it is freed after every reactor has stopped
  (`SmpBase::free_batches_left()`, called by `Application::run()`).
- A reactor stops batching when its event loop ends (`memory::stop_remote_batches()`): what it
  still holds, and every later free on its thread, goes through the owners' queues.
- Frees on threads that are not reactors keep using the per-owner MPSC queue of step 3 of the
  memory work, which the owner drains at the top of each iteration.

The heap statistics count both: `remote_pending` includes the blocks handed to a sender and not
yet freed, `remote_drained` includes the blocks freed from batches, and `remote_batches` and
`remote_batched` count the batches and their blocks (`remote_queued` and `remote_in_batches`
split the pending ones). `check_heap()` checks that no more blocks were freed from batches than
were sent, and that the blocks on their way fit in the blocks in use. A block in a sender's batch
that was not handed over yet is counted nowhere, so `remote_pending` can be 0 and rise again
after the sender's next flush; the memory test lets every CPU run a few iterations before it
checks (it failed about one run in ten before it did). Test: `small frees in batches` in tests/reactor/memory/reactor_memory_test.cpp (500,000
blocks of 16 to 128 bytes per CPU, each freed by the next CPU, then `check_heap()` on every
CPU).


## The event loop

Each iteration, in this order (as built):

1. Remote frees queued to this CPU by threads that are not reactors (`drain_remote_frees()`).
2. I/O events (epoll), every 32 iterations.
3. Event-loop tasks.
4. The SPSC matrix: every ring's published items, batches of remote frees included; the replies
   to each ring's messages are published before the next ring is read. Then the kind 2 queue.
5. Each subscribed shared queue: at most one batch from each, run in the event loop.
6. Run the fiber scheduler.
7. Flush: push the lists for shared queues, retry the overflow lists, hand the batched remote
   frees over, publish every ring written to this iteration.
8. Idle accounting: an iteration that ran nothing counts; after `idle_spin` of them the loop
   sleeps in epoll until something wakes it ("Idle sleep").

The draft had the flush before the scheduler; it is now last, so that what the fibers sent in
this iteration goes out in the same iteration. The order is a starting point; the HTTP server's
latency numbers may change it.


## Idle sleep

Step 6, accepted 2026-12-06. Until it, an idle reactor spun: every iteration polled epoll with
a zero timeout every 32 iterations, read its rings and yielded, so a server with nothing to do
(msqld) kept each of its CPUs at 100%. A reactor now sleeps when it has been idle for a while,
and everything that gives it work wakes it.

**Idle.** An iteration is idle when it ran no message (matrix, kind 2), no I/O event, no
event-loop task, no shared-queue task and switched to no fiber. The loop counts idle
iterations; it reads the clock every 64 of them, and after `idle_spin` of idle time (200 us by
default, `--idle-spin` in microseconds; -1: never sleep) it tries to sleep. The spin keeps the
latency of a busy reactor what it was: a reactor that gets work every few microseconds never
sleeps.

**Going to sleep** (on the reactor's thread):

1. Announce: set the CPU's wake word, mark the CPU asleep in each shared queue it subscribes to
   (a per-CPU flag and the queue's count of sleepers), and tell the fiber scheduler it is
   parked (under its remote mutex, as its own idle wait does).
2. The process barrier (`membarrier`, as `prepare_sleep()` has it), so that every sender's
   publish before this point is visible below and every sender after it sees the word.
3. Look once more: the matrix and the kind 2 queue, the shared queues, the scheduler's remote
   queue and ready queue, the event-loop tasks, this CPU's own overflow lists (a send that
   found a ring full is retried by the loop: such a CPU does not sleep). Anything there: undo
   1 and go on.
4. Sleep in `epoll_pwait2` on the reactor's epoll set with the timeout of the scheduler's
   earliest timer (none: no timeout). The epoll set holds a wake `eventfd` of the CPU beside
   the sockets, the timerfds and the AIO eventfd, so I/O, a reactor timer and a wake-up all end
   the sleep.
5. Undo 1, count the sleep, and go on with the loop.

**Waking.** A wake-up clears the word and writes the CPU's eventfd (and still notifies the futex
for `sleep_until_woken()`):

- a reactor that published to the CPU's rings: as built, `wake_if_sleeping()` at its flush;
- a thread that is not a reactor, after its push to the kind 2 queue (new: the push is a CAS,
  a full barrier, so the read of the word needs no fence);
- a fiber woken from another thread (`Scheduler::resume_remote()`): the scheduler calls the
  reactor's waker when it is parked;
- a producer of a shared queue, after it pushed cells: if the queue's count of sleepers is not
  0 it wakes the subscribers marked asleep (one load on the common path, as the word);
- I/O and reactor timers through epoll; fiber timers by the timeout.

Remote frees from threads that are not reactors do not wake a CPU; it takes them when it wakes.

**Costs.** A busy loop pays the idle accounting (a compare per iteration, a clock read every 64
idle iterations); a sender to a ring pays nothing new; a thread's send to the kind 2 queue
pays one load; a shared queue's push one load. The probes are `reactor_bench` (one CPU, the
loop's iteration in a round trip) and `cross_cpu_bench --cases small` under callgrind, before
and after; and the CPU time of an idle `msqld` over 10 s, and the latency of a `run_at()` to a
sleeping CPU.

**Tests** (`tests/reactor/queues`, scenario `idle`): a reactor left idle sleeps (its sleeps are
counted) and uses next to no CPU time; it wakes for a message from a reactor, from a plain
thread, for a fiber resumed from a plain thread, for a fiber's `sleep_for`, for a socket's
data, for a shared-queue task submitted from a plain thread; each with a watchdog.

**As built (2026-12-06).** `Reactor::idle_iteration()` and `try_idle_sleep()`
(runtimes/reactor/reactor/reactor.cpp), `IOPoller::wait()` (`epoll_pwait2`) and the wake eventfd,
`WakeWord::set_fd()`, `Scheduler::park()` / `unpark()` / `next_deadline()`,
`SharedQueue::announce_sleep()` / `end_sleep()` / `wake_sleepers()`, `Application::idle_spin()`
(`--idle-spin`). The kind 2 queue's senders already called `wake_if_sleeping()`. Met on the way:

- The AIO eventfd was in the epoll set with `EPOLLOUT`: an eventfd is always writable, so every
  poll returned it. It is `EPOLLIN` now. Client sockets and pipes were level-triggered with
  `EPOLLOUT`, an event in every poll while they are writable: they are edge-triggered now, as a
  server's connections were (their reads and writes try the call first and wait only on EAGAIN).
  A listening socket stays level-triggered (it is not writable).
- `epoll_pwait` was called with an empty signal mask: for the call, every signal was unblocked in
  the reactor's thread. Programs that block SIGINT and SIGTERM there and take them with
  `sigtimedwait` (msqld, datascope) were killed by the default action once the thread slept in
  epoll (datascope's SIGTERM test). The thread's mask stays now (`epoll_wait`, a null mask).
- An iteration is idle when no fiber switch happened (the old accounting counted up to two
  switches, one ready fiber, as idle).
- The existing scenario `wake` drives the word by hand and counts its wake-ups; it runs with
  `--idle-spin -1`.

Measured: an idle msqld (`--threads 1`, 2 threads) used 10.0 s of CPU in 10 s before, 0.02 s
after (0.04 s with `--threads 4`); in the `idle` scenario CPU 1 uses 0.23 ms of CPU time in 300
ms idle; a `run_at()` round trip to a CPU asleep in epoll is 17 to 26 us (1 to 2 us to one awake);
`sleep_for(50 ms)` on a sleeping CPU returns after 50 ms. The idle scenario passed 50 runs in a
row, and under ThreadSanitizer (idle, mixed, pool, requests; the shared queues' pool4, subscribe,
close). The full ctest takes 216 s against 236 s before (fewer threads spin beside the tests).
Not yet measured: the busy-path costs above (`reactor_bench`, `cross_cpu_bench`) before and after
on a quiet machine; the A/B was built (HEAD before the change, the same release options) but the
machine was loaded (load average 35 to 45, another build) and the user asked to commit without
it. A run to do: both binaries in turn, gated on load, as "Steps 3 and 4, measured".


## Measurement first

Before the change, a benchmark of cross-CPU messages on this machine, on the current inboxes:
throughput and latency (one-way and round trip) with 1, 4, 12 and 23 senders to one receiver,
and all-to-all. The same benchmark then compares the SPSC matrix (and the shared MPMC queue for
the pool case). The numbers go into this document.

Done (step 1): benchmarks/queues_bench.cpp, targets `queues_bench` and `queues_bench_ndebug`
(the same source with NDEBUG). The prototypes are in the benchmark, not in the reactor. The
tables come from `queues_bench --reps 5`, `queues_bench --reps 5 --a-only --no-pool` and
`queues_bench_ndebug --reps 5 --a-only`; a full run takes about 40 minutes on a quiet machine.

### What runs

The machine is an AMD Ryzen AI 9 HX PRO 370: 12 cores, 2 threads each, in two clusters.
Cores 0 to 3 are Zen 5 (up to 5.16 GHz) and share a 16 MiB L3; cores 4 to 11 are Zen 5c (up to
3.29 GHz) and share an 8 MiB L3. CPU n and CPU n + 12 are the two threads of core n
(`lscpu -e`). Each thread is pinned to one CPU in this order: the receiver (thread 0) on CPU 0,
then CPUs 1 to 11 (one per core), then the SMT siblings 13 to 23, and CPU 12, the receiver's
sibling, last. So "1 to 1" is CPU 1 to CPU 0 in one cluster; "4 to 1" has one sender (CPU 4)
in the other cluster; "12 to 1" puts its twelfth sender on CPU 13, the sibling of sender 1;
"23 to 1" and "all to all 24" use every CPU, SMT siblings included; "all to all 12" uses CPUs
0 to 11, one per core.

The implementations:

- a: the inbox as `SmpBase` used it before step 2: one `MPMCQueue<Message*, 1024>` per CPU,
  `send()` spins in `push()` while the inbox is full, the owner pops up to 512 per iteration.
  Without NDEBUG the queue is `AtomicQueue2`, with NDEBUG `AtomicQueue`; rows marked NDEBUG
  are from `queues_bench_ndebug`.
- a+ovf: the same queue sent to as the reactor sends since step 2 (`Outgoing`): `try_push`,
  and on a full inbox a local overflow list per destination; a send to a destination with a
  list first flushes the list. This is a copy of the policy in the benchmark, not the
  reactor's code.
- b: the SPSC matrix, 24 x 24 rings of 1024. The sender publishes every 32 messages (and on
  flush) with one release store, the receiver takes all published with one acquire load. The
  pending mask: after a publish the sender does a full fence and reads the head; if the queue
  was empty before the publish it sets its bit with an atomic OR. The receiver exchanges the
  mask with 0, drains the rings of the bits, stores the head, does a full fence and reads the
  tail again. Overflow lists as in a+ovf.
- b-scan: b without the mask; the receiver reads the tail of all 23 rings each iteration.
- b1: b with a publish after every message.
- c: a Treiber-style intrusive MPSC stack per owner. The sender links 32 messages and pushes
  them with one CAS; the owner takes the whole stack with one exchange and reverses it.
  Unbounded.

Messages are 64-byte objects from per-pair pools; a credit window bounds the messages in
flight to 2048 per sender and receiver. Time stamps are the TSC: `rdtsc` on send, `rdtscp` on
receive.

- Flood: each sender sends as fast as it can for 300 ms. Throughput counts the messages
  received before the stop. One in 64 messages carries a time stamp. The one-way latency in a
  flood is mostly the time a message waits in a full queue (queue depth divided by the
  receive rate), so it compares buffering, not the transport.
- Ping-pong: each client has one ping in flight; the server answers each with a pong on the
  reverse queue. All to all: every thread pings the others round robin and answers their
  pings. RTT is measured by the client; one-way is the ping's time stamp against the server's
  receive time. 1,000,000 round trips in total, split between the clients (plus 1000 each).
- Each measurement runs in a forked child killed after 30 s, so a deadlock is reported, not
  waited on. The implementations of a case run in turn (a, a+ovf, b, ..., a, a+ovf, b, ...),
  5 times each. Cells show the median, and the minimum in parentheses for throughput.

Load: before each run the benchmark waits until the number of runnable tasks other than its
own, sampled 10 times over 1 s, is at most 1.5 (the one-minute load average counts the
benchmark's own threads, so it is not the gate). Other agents built in parallel; runs were
held until quiet, and the "load" column is the largest median of that count over the rows'
runs. All tables below were measured with it at 1.2 or less, so none needs a rerun for load.
Built with the dev preset (-O2 -g, asserts on), clang 21, 2026-11-27. The a and a+ovf rows
are from a second run, after a+ovf was changed to flush first as `Outgoing` does; the other
rows are from the first run of all implementations.

### Results

One table per case. Throughput: median of 5 runs, the minimum in parentheses. Latencies:
medians of 5 runs.

#### 1 to 1

| impl | flood M msg/s | flood one-way p50 / p99 / p99.9, us | M round trips/s | RTT p50 / p99 / p99.9, ns | ping one-way p50 / p99 / p99.9, ns | load |
|---|---|---|---|---|---|---|
| a | 26.6 (20.6) | 0.21 / 29.6 / 34.9 | 5.18 (5.06) | 160 / 220 / 892 | 70 / 130 / 210 | 0.6 |
| a+ovf | 17.5 (16.7) | 0.45 / 66.0 / 70.4 | 4.32 (4.24) | 200 / 250 / 1082 | 90 / 110 / 271 | 0.4 |
| a, NDEBUG | 32.0 (27.7) | 0.14 / 22.8 / 27.0 | 5.75 (5.73) | 140 / 180 / 952 | 60 / 90 / 210 | 0.5 |
| a+ovf, NDEBUG | 19.8 (19.6) | 28.2 / 83.6 / 90.0 | 4.49 (4.42) | 190 / 230 / 1062 | 80 / 110 / 230 | 0.5 |
| b | 170.0 (163.8) | 3.9 / 6.1 / 9.2 | 4.06 (2.58) | 200 / 240 / 1162 | 70 / 110 / 260 | 0.6 |
| b-scan | 168.3 (135.5) | 4.0 / 6.6 / 9.6 | 3.26 (2.69) | 220 / 311 / 1212 | 70 / 120 / 271 | 0.4 |
| b1 | 154.6 (50.5) | 4.0 / 6.8 / 9.4 | 4.38 (4.13) | 170 / 240 / 1002 | 70 / 110 / 250 | 0.5 |
| c | 415.8 (415.4) | 3.4 / 4.9 / 7.5 | 5.37 (5.30) | 170 / 210 / 1072 | 100 / 110 / 260 | 0.8 |

#### 4 to 1

| impl | flood M msg/s | flood one-way p50 / p99 / p99.9, us | M round trips/s | RTT p50 / p99 / p99.9, ns | ping one-way p50 / p99 / p99.9, ns | load |
|---|---|---|---|---|---|---|
| a | 16.3 (15.4) | 2.5 / 4.4 / 12.6 | 4.48 (3.53) | 671 / 1393 / 2645 | 461 / 1062 / 2034 | 0.6 |
| a+ovf | 3.6 (3.5) | 1844.4 / 5629.7 / 6171.7 | 3.63 (3.61) | 781 / 1653 / 2655 | 571 / 1232 / 2064 | 0.4 |
| a, NDEBUG | 16.1 (15.8) | 63.5 / 87.0 / 94.1 | 4.63 (4.32) | 591 / 1323 / 2415 | 421 / 1082 / 1884 | 0.6 |
| a+ovf, NDEBUG | 4.2 (4.2) | 1587.4 / 4447.8 / 4829.9 | 4.02 (3.93) | 701 / 1483 / 2525 | 491 / 1212 / 1954 | 1.0 |
| b | 360.7 (350.3) | 6.2 / 25.4 / 29.6 | 4.10 (4.06) | 761 / 1403 / 2595 | 471 / 952 / 1623 | 0.7 |
| b-scan | 356.2 (327.6) | 6.5 / 25.0 / 29.0 | 3.54 (3.23) | 671 / 1663 / 2485 | 230 / 691 / 1252 | 0.8 |
| b1 | 343.7 (294.2) | 6.8 / 25.4 / 31.0 | 4.33 (3.96) | 501 / 1202 / 2344 | 341 / 892 / 1593 | 1.2 |
| c | 318.5 (300.4) | 18.9 / 31.4 / 44.4 | 4.41 (3.75) | 501 / 1383 / 2375 | 331 / 882 / 1583 | 0.6 |

#### 12 to 1

| impl | flood M msg/s | flood one-way p50 / p99 / p99.9, us | M round trips/s | RTT p50 / p99 / p99.9, ns | ping one-way p50 / p99 / p99.9, ns | load |
|---|---|---|---|---|---|---|
| a | 2.2 (2.2) | 465.5 / 521.1 / 633.8 | 3.36 (3.34) | 3306 / 6933 / 10119 | 3006 / 6342 / 8847 | 0.4 |
| a+ovf | 2.4 (2.3) | 9767.0 / 18403.9 / 19588.9 | 2.74 (2.52) | 4268 / 5761 / 9739 | 3907 / 5300 / 8907 | 0.8 |
| a, NDEBUG | 6.9 (6.9) | 148.1 / 173.2 / 302.4 | 4.17 (3.94) | 2715 / 5190 / 8476 | 2425 / 4629 / 7474 | 0.6 |
| a+ovf, NDEBUG | 2.6 (2.6) | 9449.9 / 20591.8 / 21350.9 | 2.86 (2.64) | 4068 / 6031 / 10029 | 3717 / 5541 / 9177 | 0.9 |
| b | 378.7 (372.1) | 15.0 / 74.8 / 92.6 | 4.52 (4.47) | 2314 / 4348 / 6643 | 1433 / 3046 / 4839 | 0.5 |
| b-scan | 385.0 (374.6) | 17.4 / 67.1 / 86.6 | 6.23 (6.06) | 1553 / 3487 / 5831 | 611 / 1823 / 3527 | 0.6 |
| b1 | 368.0 (332.0) | 17.6 / 72.9 / 89.4 | 4.93 (4.87) | 1713 / 4158 / 7644 | 1453 / 3867 / 6933 | 0.6 |
| c | 256.6 (249.5) | 72.8 / 129.0 / 150.7 | 5.85 (5.52) | 1633 / 4148 / 6763 | 1192 / 3086 / 5020 | 0.4 |

#### 23 to 1

| impl | flood M msg/s | flood one-way p50 / p99 / p99.9, us | M round trips/s | RTT p50 / p99 / p99.9, ns | ping one-way p50 / p99 / p99.9, ns | load |
|---|---|---|---|---|---|---|
| a | 2.0 (2.0) | 511.0 / 699.0 / 2316.6 | 2.28 (2.07) | 6683 / 13776 / 34987 | 6332 / 13125 / 28504 | 1.1 |
| a+ovf | 2.2 (2.0) | 17604.3 / 50916.0 / 65114.9 | 2.41 (1.93) | 8717 / 11342 / 28534 | 8316 / 10781 / 20429 | 1.2 |
| a, NDEBUG | 6.6 (6.3) | 150.8 / 310.2 / 617.1 | 3.42 (3.05) | 5490 / 11852 / 29085 | 5170 / 11161 / 27793 | 0.5 |
| a+ovf, NDEBUG | 2.2 (2.1) | 13990.8 / 51174.7 / 70013.9 | 2.63 (2.57) | 8356 / 11041 / 28484 | 7975 / 10199 / 21090 | 0.5 |
| b | 347.6 (272.3) | 51.2 / 157.8 / 572.0 | 3.88 (3.35) | 4348 / 9358 / 25548 | 2375 / 7424 / 12604 | 0.9 |
| b-scan | 314.4 (290.7) | 54.3 / 150.7 / 767.7 | 5.48 (5.10) | 3286 / 7364 / 13826 | 1373 / 4048 / 7494 | 0.6 |
| b1 | 348.3 (325.2) | 51.6 / 163.8 / 637.0 | 4.22 (3.28) | 3947 / 9388 / 29205 | 3647 / 9027 / 25278 | 0.5 |
| c | 171.3 (127.9) | 211.0 / 338.8 / 1161.5 | 5.81 (5.71) | 3046 / 7394 / 15570 | 2354 / 5761 / 10089 | 0.8 |

#### all to all 24

| impl | flood M msg/s | flood one-way p50 / p99 / p99.9, us | M round trips/s | RTT p50 / p99 / p99.9, ns | ping one-way p50 / p99 / p99.9, ns | load |
|---|---|---|---|---|---|---|
| a | 62.7 (52.3) (2 hung) | 3.4 / 129.9 / 2838.7 | 13.03 (12.39) | 1092 / 3176 / 62740 | 561 / 2224 / 54173 | 0.9 |
| a+ovf | 51.0 (44.7) | 5.9 / 3208.9 / 9252.7 | 11.03 (5.47) | 1182 / 3386 / 58932 | 601 / 2405 / 52049 | 0.6 |
| a, NDEBUG | 71.8 (69.9) (2 hung) | 2.4 / 47.7 / 1704.8 | 9.50 (2.48) | 922 / 2715 / 83809 | 461 / 1914 / 68911 | 0.7 |
| a+ovf, NDEBUG | 62.8 (53.3) | 3.9 / 7337.8 / 26431.4 | 9.14 (5.02) | 1022 / 3106 / 126230 | 501 / 2204 / 101523 | 0.6 |
| b | 107.3 (69.7) | 7.4 / 751.9 / 4111.0 | 9.80 (4.74) | 1292 / 3937 / 70614 | 561 / 2435 / 58301 | 0.6 |
| b-scan | 206.3 (186.6) | 3.8 / 161.3 / 2787.1 | 10.59 (7.04) | 1192 / 3557 / 54052 | 461 / 2114 / 43783 | 0.8 |
| b1 | 104.6 (98.0) | 4.1 / 822.5 / 5696.9 | 11.06 (3.80) | 1182 / 3396 / 76275 | 571 / 2465 / 65334 | 0.6 |
| c | 82.5 (69.4) | 9.7 / 2167.1 / 8223.8 | 10.06 (0.31) | 1042 / 3296 / 93147 | 531 / 2244 / 79070 | 0.8 |

#### all to all 12

| impl | flood M msg/s | flood one-way p50 / p99 / p99.9, us | M round trips/s | RTT p50 / p99 / p99.9, ns | ping one-way p50 / p99 / p99.9, ns | load |
|---|---|---|---|---|---|---|
| a | 44.7 (44.4) | 3.6 / 9.1 / 13.5 | 8.41 (7.93) | 952 / 2455 / 4589 | 501 / 1663 / 3246 | 0.5 |
| a+ovf | 20.6 (20.5) | 8.4 / 21.5 / 27.4 | 7.88 (7.73) | 1032 / 2835 / 5410 | 541 / 1884 / 3727 | 0.5 |
| a, NDEBUG | 50.4 (50.3) | 2.8 / 6.7 / 11.2 | 9.92 (9.33) | 822 / 2084 / 4308 | 401 / 1323 / 3056 | 1.0 |
| a+ovf, NDEBUG | 29.9 (29.5) | 4.9 / 14.6 / 28.3 | 8.98 (8.87) | 902 / 2334 / 4709 | 451 / 1513 / 3376 | 0.6 |
| b | 112.7 (110.7) | 3.5 / 7.5 / 14.0 | 8.17 (7.97) | 1122 / 2645 / 5530 | 491 / 1603 / 3677 | 0.5 |
| b-scan | 234.2 (229.6) | 1.8 / 3.4 / 10.1 | 8.99 (8.68) | 902 / 2024 / 4799 | 341 / 1052 / 3106 | 0.4 |
| b1 | 94.1 (93.3) | 2.2 / 6.0 / 12.1 | 9.31 (8.97) | 1012 / 2405 / 4999 | 481 / 1663 / 3687 | 0.7 |
| c | 102.2 (101.2) | 4.5 / 8.8 / 17.0 | 11.14 (10.51) | 882 / 2274 / 5240 | 461 / 1413 / 3597 | 0.7 |

In "all to all 24", a hung in 2 of its first 3 runs (both builds) and was not run further; its
throughput is from the one run that finished. Every thread there drains its own inbox after
each 32 sends, so the deadlock needs no burst larger than the inbox: 23 senders with up to
2048 messages in flight each fill an inbox of 1024 while its owner spins in a send of its own.

The ping-pong rate in round trips per second includes thread start and join; the RTT
percentiles are the better measure for short cases such as "1 to 1".

#### Receive on empty queues

One thread, 24-wide structures, best of 5 runs of 10 million receives:

| impl | ns per empty receive |
|---|---|
| a | 0.39 |
| b | 0.23 |
| b-scan (23 rings) | 12.3 |
| c | 0.23 |

#### Two threads flood each other

CPUs 1 and 2, capacity 1024. Each thread sends a burst to the other, then drains its own
inbox, 2000 times. A run is killed after 5 s. The same in both builds:

| impl | burst 512 | burst 1025 | burst 2048 |
|---|---|---|---|
| a | done | hangs, 0 messages received by either thread | hangs, 0 received |
| a+ovf | done | done | done |
| b | done | done | done |

This is the deadlock of "Before step 3": with a burst one message larger than the inbox, both threads
spin in `push()` and neither drains. The overflow list (a+ovf, b) removes it. Step 2 fixed it
in the reactor; tests/reactor/queues has the reactor-level tests.

#### Shared pool (kind 3)

P producers push tasks into one queue of 1024 for 400 ms; K consumers pop up to a batch per
iteration and spend the task's work on each. Producers on CPUs 0 to P - 1, consumers on the
next K CPUs, one per core. M tasks/s, median of 5:

| P producers, K consumers, work per task | MPMCQueue, batch 1 / 8 / 64 | MPMCQueue NDEBUG, 1 / 8 / 64 | batch-claim ring, 1 / 8 / 64 | load |
|---|---|---|---|---|
| P 4, K 4, 0 ns | 4.6 / 4.6 / 4.6 | 5.2 / 5.5 / 5.3 | 7.8 / 36.6 / 236.9 | 1.1 |
| P 4, K 4, 200 ns | 5.0 / 5.1 / 5.0 | 5.6 / 5.6 / 5.6 | 7.7 / 16.5 / 18.0 | 0.8 |
| P 4, K 8, 0 ns | 3.3 / 3.4 / 3.4 | 3.4 / 3.7 / 3.7 | 7.0 / 36.8 / 197.1 | 0.9 |
| P 4, K 8, 200 ns | 3.2 / 3.2 / 3.2 | 3.2 / 3.2 / 3.2 | 6.6 / 29.2 / 35.8 | 0.9 |
| P 1, K 8, 0 ns | 2.5 / 2.5 / 2.4 | 2.8 / 2.8 / 2.7 | 8.0 / 55.7 / 224.3 | 1.0 |
| P 1, K 8, 200 ns | 2.5 / 2.4 / 2.4 | 2.7 / 2.6 / 2.6 | 9.0 / 34.2 / 36.4 | 1.2 |

The batch-claim ring is a prototype in the benchmark: a bounded ring with a sequence number per
cell, where a producer claims up to a batch of free cells and a consumer up to a batch of
filled cells with one CAS each. MPMCQueue pays one atomic operation per task on each side, and
its producers push one at a time.

### Conclusions

- The SPSC matrix wins on throughput from one sender on, and the gap grows with the senders:
  170 against 27 M msg/s (dev; 32 with NDEBUG) at 1 sender, 360 against 16 at 4, 380 against
  2.2 (6.9 with NDEBUG) at 12, 350 against 2.0 (6.6) at 23. With 12 or more senders the inbox
  delivers 2 to 7 M msg/s in total, so its cost per send grows with the senders, as "Before step 3"
  says. All to all on 12 cores: b-scan 234, a 45 (50). All to all on 24 CPUs: b-scan 206, a 63
  (72), and a deadlocks there.
- On latency with one message in flight the matrix does not win at low fan-in: RTT p50 is 160
  ns for a, 170 for b1, 200 for b, 170 for c at 1 to 1. It wins from about 12 senders to one
  receiver: RTT p50 3.3 us for a, 1.6 us for b-scan and c at 12 to 1; 6.7 us and 3.0 to 3.3 us
  at 23 to 1. All to all, every implementation has RTT p50 near 1 us (cache-line transfer
  dominates).
- The pending mask, as built here, does not pay at 24 CPUs. Each publish and each drain needs
  a full fence, and with one message in flight every send finds its queue empty and does the
  atomic OR. b-scan beats b by 1.4 times in round trips at 12 and 23 to 1 (6.2 against 4.5,
  5.5 against 3.9 M/s) and by 2 times in the all-to-all floods. What the mask saves is the idle
  poll: 0.23 ns against 12.3 ns per empty receive. 12 ns per event-loop iteration is small next
  to an iteration's other work, so step 3 should start with scanning the tails and keep the mask
  for waking a reactor that sleeps (set only when the receiver says it is going to sleep). This
  contradicted the draft's "Finding work" in kind 1 (step 3 scans); a cheaper mask protocol, or more CPUs (64 and up), can
  change it.
- Batching in the matrix matters little here: b (32 per publish) and b1 (1 per publish) are
  within 5% at 4 to 23 senders, where the receiver is the limit; at 1 to 1, 170 against 155.
- The MPSC stack (c) is the fastest at one sender (416 M msg/s) and in ping-pong (RTT as good
  as b-scan), but its single head is a CAS hot spot under load: 257 M msg/s at 12 senders, 171
  at 23, with 4 to 5 times the flood latency of b. It fits kind 2 (low volume) and remote frees.
- The shared pool needs a queue that claims in batches. MPMCQueue gives 2.4 to 5.6 M tasks/s
  whatever the batch (1, 8 or 64), even with 200 ns tasks that 8 consumers could run at 40 M/s.
  With the batch-claim ring and 200 ns tasks, a batch of 8 reaches 73 to 85% of what the
  consumers can run (29 to 34 of 40 M/s with 8 consumers, 16.5 of 20 with 4) and a batch of 64
  reaches 90% (36 of 40, 18 of 20). With empty tasks, 64 gives 200 to 237 M/s. A batch of 8 is
  the least that helps; 32 to 64 for tasks under about 1 us.
- NDEBUG (`AtomicQueue` instead of `AtomicQueue2`) changes the inbox's numbers under contention:
  3 times the flood throughput at 12 and 23 senders (6.9 and 6.6 against 2.2 and 2.0 M msg/s),
  1.2 times at 1 sender, and 10 to 20% lower RTT. The comparison with the matrix stays.
- The step 2 send path (a+ovf) costs 40 to 50 ns of RTT at 1 to 1 (200 against 160 ns, 190 against 140 with NDEBUG), a
  little more than the 17 to 21 ns per round trip in "Full queues". In a sustained flood it
  costs more: at 4 senders a+ovf receives 3.6 M msg/s against 16 for a (4.2 against 16 with
  NDEBUG), and 21 against 45 all to all on 12 cores. Each send to a full inbox first retries
  the list with `try_push`, and those failing attempts contend with the owner's pops. Retrying
  a destination's list once per event-loop iteration, not on every send, should avoid it; it
  is worth a test when step 3 replaces the inbox anyway. With 12 or more senders a and a+ovf
  are equal (about 2.2 M msg/s).

Nothing here needs a rerun for load. A rerun is worth it after step 3, against the reactor's
own matrix.

The rerun against the reactor's own matrix is in "Steps 3 and 4, measured".


## Steps 3 and 4, measured

`benchmarks/cross_cpu_bench.cpp` runs on the reactor itself, with the public API only, so the
same source builds against step 2 (dev at da8d010e8, "before") and against steps 3 and 4
("after"). `--cases small` (2 reactors, not pinned) is the benchmark of step 2. `--cases matrix`
(24 reactors pinned one per CPU in queues_bench's order: CPU 0, one thread of each other core,
then the SMT siblings) floods reactor 0 from reactors 1..N for 300 ms with at most 2048 messages
in flight per sender (credit handed back every 256), floods all to all, and runs `run_at()`
round trips from N clients to reactor 0 for 300 ms. `--cases frees` (4 reactors): reactor 1
allocates 1M blocks of 64 bytes, reactor 2 frees them all. The flood's messages return a value:
a function that returns void runs in a fiber of its own (`LambdaMessage<void>`), which measured
fiber starts at about 4 M/s whatever the queue.

The two builds ran in turn, five times each (before, after, after, before, ...), each run gated
on fewer than 1.5 other runnable tasks over 1 s (another agent was building in parallel). No run
waited past the gate; the largest load seen was 1.5. Dev preset (-O2 -g, asserts on), clang 21,
2026-11-27. Median of the five runs (each run's own figure is the best of 7 for small and frees,
the median of 5 for matrix):

| | before | after |
|---|---|---|
| one-way send, reactor to reactor, ns | 22.0 | 7.6 |
| one-way send, thread to reactor, ns | 215 | 152 |
| run_at() round trip, CPU 0 to CPU 1, 2 reactors, ns | 331 | 339 |
| flood 1 to 1, M msg/s | 6.9 | 29.0 |
| flood 4 to 1, M msg/s | 1.6 | 47.1 |
| flood 12 to 1, M msg/s | 1.4 | 34.2 |
| flood 23 to 1, M msg/s | 1.8 | 31.8 |
| flood all to all 12, M msg/s | 13.1 | 50.3 |
| flood all to all 24, M msg/s | 29.4 | 57.0 |
| round trips 1 to 1: M/s, mean ns | 1.41, 709 | 1.30, 771 |
| round trips 4 to 1: M/s, mean ns | 1.69, 2366 | 2.48, 1612 |
| round trips 12 to 1: M/s, mean ns | 1.04, 11515 | 1.52, 7907 |
| round trips 23 to 1: M/s, mean ns | 1.02, 22656 | 1.52, 15135 |
| cross-CPU free of a 64-byte block, the free, ns | 27.5 | 3.3 |
| the same, until the owner took it back, ns | 27.5 | 4.8 |

`heaps_bench` (threads that are not reactors, so the queue path in both builds): the
single-thread patterns are equal within 0.1 ns but for one (lifo 16 KiB, 10.4 against 11.0, in
the noise of its range); the cross-thread frees are 22.2 against 22.4 ns (16 to 256 bytes),
18.1 against 20.5 ns (64 bytes) and 31.9 against 33.0 ns (512 to 16384 bytes), with
overlapping ranges. A free on such a thread now loads `tls_batches` before it takes the queue
path.

What the numbers say:

- Floods gain 4 to 30 times: 29 to 47 M msg/s against 1.4 to 6.9 into one CPU, 50 and 57
  against 13 and 29 all to all. The inbox's shared cache lines were the limit before; now the
  limit is the message itself (an allocation, a virtual call, a free that goes back in a
  batch), which is why the reactor reaches 30 to 50 M msg/s where the bare rings of queues_bench
  reached 170 to 385.
- Round trips from 4 or more clients gain about a third (mean round trip 1.6 against 2.4 us at
  4 clients, 7.9 against 11.5 at 12, 15.1 against 22.7 at 23).
- A cross-CPU free is 3.3 ns instead of 27.5, and all of the million blocks are back with their
  owner 4.8 ns per block after the first free; the queue's two atomic exchanges per block, on
  lines all freeing threads share, are gone.
- Slower: a round trip with one client, by 62 ns at 24 reactors (771 against 709, 9%) and by
  8 ns at 2 (339 against 331). Each event-loop iteration now reads the tails of all N rings, so
  an idle iteration is longer at 24 CPUs, and a round trip waits for parts of two iterations.
  Publishing a waiting request at once and the replies after each ring took most of the rest:
  before that change the round trip at 24 reactors was about 1000 ns (in runs not gated on
  load).
- One-way sends from a thread that is not a reactor are faster (152 against 215 ns): one
  compare-and-swap and one atomic add instead of the MPMC queue.


## Step 5, measured

`benchmarks/pool_bench.cpp` runs a worker pool through the reactor's public API, so the same
source builds against step 5 ("SharedQueue") and, with `-DPOOL_BENCH_MESSAGE_QUEUE`, against
dev before step 5 (60bfbf4d5, "MessageQueue", which took a fixed 64 per iteration with one
atomic operation per task and has no batch option). 12 reactors pinned one per core in
queues_bench's order; P producers are reactors 0 to P - 1, K consumers the next K. Each producer
submits fire-and-forget tasks for 300 ms with at most 1024 / P of its own in flight, so the ring
of 1024 is never full; a task spins for its work and counts itself on its consumer. The tasks
return a value, so the old queue runs them inline too, not in a fiber each. One task in 64
carries its submit time; the latency is from the submit to the start of the task, so with a
full window it is mostly the window divided by the rate. Median of 3 runs. Dev preset (-O2 -g,
asserts on, so each task is also timed for the long-task check), clang 21, 2026-11-27. Each run
waited for at most 3 runnable tasks over 10 s, and each row for fewer than 1.5 other runnable
tasks; other agents were building and benchmarking, and the rows below are from the runs where
every row passed the gate (the others were thrown away).

M tasks/s:

| P, K, work per task | MessageQueue (64) | SharedQueue, batch 8 / 32 / 64 | what K consumers can run |
|---|---|---|---|
| P 1, K 4, 0 ns | 4.4 | 13.2 / 20.2 / 22.7 | |
| P 1, K 4, 200 ns | 2.6 | 12.9 / 14.4 / 15.2 | 20 |
| P 1, K 4, 2000 ns | 1.80 | 1.90 / 1.93 / 1.93 | 2 |
| P 1, K 8, 0 ns | 2.0 | 12.0 / 15.2 / 20.6 | |
| P 1, K 8, 200 ns | 2.1 | 12.2 / 15.6 / 16.8 | 40 |
| P 1, K 8, 2000 ns | 3.6 | 3.83 / 3.85 / 3.86 | 4 |
| P 4, K 4, 0 ns | 5.9 | 27.8 / 44.7 / 45.8 | |
| P 4, K 4, 200 ns | 6.2 | 11.9 / 13.5 / 13.9 | 20 |
| P 4, K 4, 2000 ns | 1.79 | 1.83 / 1.89 / 1.90 | 2 |
| P 4, K 8, 0 ns | 6.6 | 40.1 / 46.4 / 49.6 | |
| P 4, K 8, 200 ns | 8.5 | 25.7 / 28.7 / 29.3 | 40 |
| P 4, K 8, 2000 ns | 3.55 | 3.73 / 3.83 / 3.84 | 4 |

Latency from submit to start, p50 / p99 / p99.9, us:

| P, K, work per task | MessageQueue (64) | SharedQueue, batch 32 |
|---|---|---|
| P 1, K 4, 0 ns | 186 / 281 / 297 | 1.7 / 3.5 / 5.6 |
| P 4, K 8, 0 ns | 150 / 187 / 202 | 2.2 / 4.4 / 6.4 |
| P 4, K 8, 200 ns | 111 / 129 / 142 | 32 / 39 / 42 |
| P 4, K 8, 2000 ns | 285 / 318 / 327 | 267 / 305 / 321 |

A call's round trip (`call()`, or `run(MessageQueue&)` before), one fiber on reactor 0, nothing
else running: 462 ns against 552 to 602 to a pool of one CPU, 1221 to 1285 against 1385 to 1430
to a pool of four.

What the numbers say:

- At 2000 ns the pool runs 95 to 97% of what four or eight CPUs can (the old queue 90%); at
  200 ns, 70 to 77% (29 of 40 M/s with eight consumers and four producers, 14 to 15 of 20 with
  four); empty tasks go at 45 to 50 M/s with four producers. MessageQueue gave 2 to 8.5 M tasks/s whatever the
  work below 2000 ns, as queues_bench's MPMCQueue rows showed (2.4 to 5.6 M).
- The batch matters most for empty tasks and few producers: 28, 45 and 46 M/s for 8, 32 and 64
  with four producers and four consumers. At 200 ns a batch of 8 gives 73 to 88% of what 64
  gives, as queues_bench found. 32, the default, is within 12% of 64 in every row but one: one
  producer, eight consumers, empty tasks (15 against 21 M/s).
- With one producer the producer is the limit: 13 to 25 M/s of empty tasks, about 40 to 75 ns a
  submit (the task's allocation, the list, the push, and the remote free of the task when it
  has run). At 200 ns the gap to what the consumers could run is the per-task cost on the
  consumer: the virtual call, the task's free (a remote free to the producer), its two TSC reads
  in this build, and the counters.
- Latency with empty tasks falls from 150 to 190 us to 2 to 4 us at the median: the old queue's
  consumers were slower than the producers, so the window stayed full. With work, the latency is
  the window over the rate for both.
- A call to a pool of four costs more than to a pool of one (about 1.2 against 0.46 us): all
  four idle consumers read the head cell of the ring in every iteration, and the producer's
  write to that line has to take it from them.
- Nothing measured here is slower than before. In runs where other processes took the CPUs,
  the debug-build long-task check reported tasks of 10 to 35 ms: it times wall clock, so a
  preempted task counts as a long one.

## What still uses atomic_queue

Nothing. The reactor stopped using it in step 5 (`MessageQueue`, `Reactor::run(MessageQueue&)`,
`run_async(MessageQueue&)`, `send_message(MessageQueue&)`, `add_queue_to()`, `register_queue()`,
`unregister_queue()` and `tasks_queues_` are gone). `benchmarks/queues_bench.cpp` with
`benchmarks/mpmc_queue.hpp` (MPMCQueue over `atomic_queue::AtomicQueue`), and
`sandbox/queue_bench_atomic.cpp`, were removed on 2026-12-01: the library is not in the build's
dependencies, and they no longer built. Their results stay in this document.


## Order of work

1. The benchmark, on the current inboxes, plus a standalone SPSC-matrix prototype in the
   benchmark for comparison. Done, see "Measurement first".
2. Full queues no longer spin: overflow lists (on the current inbox, so the deadlock is fixed
   independently). Done, see "Full queues".
3. The SPSC matrix and the per-CPU MPSC queue replace the inboxes. Done, see kinds 1 and 2, "Full
   queues" and "Steps 3 and 4, measured". The pending mask is not built (the benchmark
   contradicted it); the wake word is there for idle sleep, which is a later task.
4. Remote frees in batches over the matrix, beside the per-owner MPSC queue of the memory work,
   which threads that are not reactors keep using. Done, see "Remote frees over the matrix".
5. Shared MPMC queues and subscription: `register_queue` / `MessageQueue` replaced by kind 3,
   a batch-claim ring with subscribed reactors, and a test worker pool. Done, see kind 3 and
   "Step 5, measured".
6. Idle sleep: a reactor idle for `idle_spin` sleeps in epoll; every sender wakes it. See
   "Idle sleep".
