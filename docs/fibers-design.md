# Memoria fibers

Memoria runs its I/O and request handling on fibers: user-space threads with their own stacks,
switched cooperatively on one OS thread. Until now the fibers came from Boost.Fiber on top of
Boost.Context, and a second runtime (Boost.Asio with a Boost.Fiber round-robin adapter) lived
beside the reactor. This note describes the replacement: a small fiber library owned by Memoria,
used by the reactor and by the SWMR store's cache, I/O queue and locks (docs/swmr-aio-design.md,
S5). It targets Linux, C++23 and x86-64. AArch64 is left out until it is needed (see Context switch).

The library is `runtimes/fibers` (CMake target `FibersLib`, namespace `memoria::fibers`). It sits
in `runtimes` because it is a runtime facility, like the reactor: the core library and the
containers do not use fibers and should not depend on them. The reactor links it publicly.

## Model

Each OS thread that runs fibers has one `Scheduler`. A fiber is created on a scheduler and stays
on it until it finishes; there is no migration between threads. This keeps the scheduler and
almost every primitive free of atomics, and it matches the reactor, where each reactor thread owns
its fibers and talks to other reactors through messages.

The thread's own stack is the main context. It takes part in scheduling like any fiber: when it
yields, the next ready fiber runs, and the main context runs again when its turn in the ready
queue comes. The reactor's event loop runs on the main context and yields once per iteration.
There is no hidden dispatcher fiber.

A fiber that blocks (on a mutex, a condition variable, a join, an I/O message) leaves the ready
queue and switches directly to the next ready fiber. If no fiber is ready, the scheduler runs its
idle step: it waits for a timer deadline or for a wakeup posted from another thread. The reactor
never reaches that step from its event loop because the loop itself is always ready; it reaches it
only if the main context blocks, which the reactor does not do.

## Context switch

The switch is a hand-written assembly routine, `runtimes/fibers/fibers/switch_x86_64.S`:

    void memoria_fibers_switch(void** save_sp, void* load_sp);

It pushes the callee-saved registers of the platform ABI on the current stack, stores the stack
pointer into `*save_sp`, loads `load_sp` and pops the same set. On x86-64 SysV that is rbx, rbp,
r12 to r15, the MXCSR control bits and the x87 control word. Everything else is caller-saved, so the compiler has already spilled it at the call.

A new fiber's stack is prepared so that the first switch into it "returns" into a trampoline. The
trampoline moves the fiber pointer from a callee-saved register into the first argument register
and calls the C++ entry function, which never returns. Its CFI marks the return address as
undefined, so debuggers and unwinders stop there instead of walking into garbage.

ucontext (`swapcontext`) would work on every Linux target without assembly, but it saves and
restores the signal mask with a system call on every switch, which makes it about two orders of
magnitude slower than the routine above, and glibc marks it obsolescent. The assembly is about
forty lines and has no other dependencies.

Only x86-64 is built. An AArch64 routine was written at first but never run (no hardware or
emulator here), so it was removed; adding it back means one more `.S` file saving x19 to x30
and d8 to d15, an AArch64 branch in `prepare_frame`, and a test run on real hardware. For other
architectures, ucontext is the fallback to add first.

The C++ ABI keeps the "currently caught exceptions" stack and the uncaught exception count in
per-thread storage (`__cxa_get_globals`). A fiber that yields inside a catch block would otherwise
leave its exception on the thread's stack for the next fiber to see. The scheduler saves and
restores those two words around every switch, so `throw;`, `std::current_exception()` and
`std::uncaught_exceptions()` stay per fiber. The swap is temporary: it is needed while code that
runs in fibers still throws (docs/error-model.md), and goes once nothing does.

## Stacks

Stacks are allocated with `mmap(PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS |
MAP_NORESERVE | MAP_STACK)`, and the lowest 64 KiB (`Stack::GUARD_SIZE`) are turned into guard
pages with `mprotect(PROT_NONE)`. A fiber that overflows its stack writes into the guard and gets
SIGSEGV at the faulting instruction, instead of overwriting the neighbouring allocation. The
guard is larger than a page because a frame larger than the guard jumps it (the code is not
built with `-fstack-clash-protection`), and C++26 zeroes large local arrays from their bottom
(docs/memoria-review.md, M-R4). A fiber's function, kept at the top of the stack, may take half
of it at most; a larger one panics at creation. The
mapping only reserves address space; pages are committed when touched, so a 16 MiB stack that
uses 20 KiB costs 20 KiB of memory.

The fiber control block (state, links, the stored callable) is placed at the top of the fiber's
own stack, so creating a fiber is one mapping (or a reuse from the pool) and no heap allocation.

Each scheduler keeps a small pool of free stacks of its default size (16 by default). A finished
fiber's stack goes back to the pool unless the pool is full.

`fibers::install_stack_overflow_handler()` installs a SIGSEGV handler on an alternate signal stack
for the calling thread. When the faulting address is inside the guard page of the running
fiber, it prints the fiber's id and name and aborts. Other faults go to the previous handler.
A scheduler installs it for its thread unless `SchedulerOptions::report_stack_overflow` is off.

## Fiber lifecycle and ownership

`fibers::fiber` is a move-only handle, shaped after `std::thread`:

- `fiber(fn, args...)` copies the callable and arguments into the control block and puts the new
  fiber at the back of the ready queue. `fiber(launch::dispatch, ...)` runs the new fiber
  immediately and puts the creator into the ready queue. `fiber(attributes{...}, fn, ...)` sets the
  name and stack size.
- `join()` blocks the calling fiber until the fiber finishes. `detach()` gives up the handle; the
  fiber then owns itself and frees its stack when it finishes.
- Destroying a joinable handle terminates, like `std::thread`. A silent join in a destructor
  can deadlock during unwinding, and a silent detach hides lifetime bugs.

The control block is reference counted (not atomically; it never leaves its thread). The handle
holds one reference and the running fiber holds one. A finished fiber cannot free the stack it is
running on, so it switches away and the next context to run releases it.

A fiber's result is an `Expected` (docs/error-model.md). `basic_fiber<T>::join()` returns
`Expected<T>`: the value of the fiber's function, or the error of the `Expected` it returned.
`fiber` is `basic_fiber<void>`; its function may return void, a value, which is dropped, or an
`Expected`, whose error is kept. `spawn(fn, args...)` gives a handle typed by the function's value.
The value lives in the control block next to the error.

A detached fiber that finishes with an error has nowhere to send it: the library terminates with
the fiber's id, name and the error's chain. Detaching a fiber that has already failed does the
same. Misuse of a handle (join or detach of an empty handle, join from another thread, a fiber
joining itself) terminates too.

Temporary, while code that runs in fibers still throws: in code built with exceptions,
`FiberImpl::run()` catches what escapes the fiber's function; `join()` rethrows it, and a detached
fiber reports its `what()` and terminates. The library itself is built with `-fno-exceptions`.

When a scheduler is destroyed, it first runs ready fibers until none is ready. Fibers still
blocked after that, and finished fibers whose handle was never joined or detached, are reported
on stderr with their names and wait reasons, and leaked. Unwinding a blocked fiber could block
again, and freeing a control block that a handle still points to would turn a reported bug into
a use-after-free. All fibers must be joined or detached before their scheduler goes away.

## Scheduler and the reactor

`Scheduler` is a concrete class, not an interface with virtual scheduling hooks. The ready queue
is an intrusive FIFO list. The operations are:

- `yield()`: the current context goes to the back of the ready queue and the next one runs.
- `suspend(reason)`: the current context blocks until someone calls `resume()` on it. `reason` is
  a static string kept for introspection ("mutex", "join", "socket io").
- `resume(ctx)`: makes a blocked context ready. Only the scheduler's own thread may call it.
- `resume_remote(ctx)`: thread-safe. It pushes the context onto a mutex-protected remote queue and
  wakes the scheduler's thread if it is idle, or calls the waker of a parked scheduler (below).
  The owner thread moves the remote queue into the ready queue at each scheduling point.
- `park(waker, arg)` / `unpark()`, `next_deadline()`: for an event loop that sleeps itself
  instead of the scheduler's idle step (the reactor sleeps in epoll, docs/reactor-queues.md,
  "Idle sleep"). `park()` fails if a context is ready or a remote wakeup is queued; until
  `unpark()`, `resume_remote()` calls `waker(arg)` under the remote mutex. `next_deadline()` is
  the earliest timer, the sleep's timeout.
- `suspend_until(deadline, reason)`: `suspend()` with a timeout. Timers live in a
  deadline-ordered multimap that the scheduler checks at each scheduling point. A context that
  times out is taken out of the wait queue it was in, so the primitives need no timeout cleanup.
  `this_fiber::sleep_for` and the timed condition variable waits use it.

The reactor creates one scheduler per reactor thread when its event loop starts, sets the
default stack size to 16 MiB (the size its Boost.Fiber stack pool used), and uses the operations
above directly. I/O messages store the waiting fiber's context and call `resume()` when the epoll
or AIO event arrives. Messages from other reactors arrive through the existing SMP queues and are
processed by the event loop on the owner thread, so the reactor itself does not need
`resume_remote()`. The event loop keeps its current shape: poll I/O, process messages, yield.

## Synchronization primitives

All primitives queue waiters in FIFO order and wake them in that order.

- `mutex`: `unlock()` hands ownership to the first waiter directly, so a fiber that unlocks and
  immediately locks again cannot overtake a waiter. Works with `std::unique_lock` and
  `std::lock_guard`.
- `condition_variable`: `wait`, `wait(pred)`, `wait_for`, `wait_until`, `notify_one`,
  `notify_all`, with `fibers::mutex`.
- `promise<T>` / `future<T>`, `promise<void>`, and `async(fn, args...)` that runs `fn` in a new
  fiber and returns its future.
- `recursive_mutex`: a mutex its owning context may lock again (the SWMR store's writer and
  history locks, held across I/O that suspends); FIFO hand-off as `mutex`'s.
- `wait_list`: contexts waiting for a state to change, without a mutex (fibers of one thread
  switch only where they block, so a state checked then waited on can't change in between);
  the one who changes it calls `notify_all()`.
- `barrier`: cyclic, `wait()` returns true in exactly one fiber per generation.
- `latch`: `count_down`, `wait`, `try_wait`, `arrive_and_wait`, as in `std::latch`.

`mutex`, `condition_variable`, `barrier` and `latch` belong to one scheduler: all fibers that use
one object must run on the same thread. Debug builds assert this. They take no atomic operations.

`promise` / `future` are thread-safe. The shared state is protected by a `std::mutex`;
`set_value`, `set_error` or `set_result` from another thread wakes the waiting fiber through
`resume_remote()`. `future<T>::get()` returns `Expected<T>`; a promise destroyed before it was
satisfied gives an error. This is the primitive for handing a result from a thread pool or
another reactor to a fiber.

There is no fiber-local storage. Code that needs per-fiber state passes it explicitly; nothing in
Memoria used `fiber_specific_ptr`.

## Sanitizers

With ASan, every switch is bracketed by `__sanitizer_start_switch_fiber` (with the target stack's
bounds) and `__sanitizer_finish_switch_fiber`. A finishing fiber passes a null fake-stack pointer
so ASan frees its fake frames. The main context's stack bounds are learned from the first
`finish_switch_fiber` call that returns to it.

With TSan, each fiber gets a TSan fiber from `__tsan_create_fiber`, the scheduler calls
`__tsan_switch_to_fiber` right before each switch, and `__tsan_destroy_fiber` once the fiber has
been switched away from for the last time. The main context uses `__tsan_get_current_fiber()`.

Both are enabled by `__has_feature(address_sanitizer)` / `__has_feature(thread_sanitizer)`, so
the presets `asan` and `tsan` need no extra options.

## Introspection

Each scheduler keeps an intrusive list of its live fibers. `Scheduler::snapshot()` returns, for
each one, its id, name, state (ready, running, blocked, finished), wait reason, stack size and the
stack depth at its last switch, and `Scheduler::dump()` prints it one fiber per line.
`Scheduler::stats()` returns counters: fibers created and finished, context switches, remote and
timer wakeups, idle waits, stack pool hits. Boost.Fiber had no way to list live fibers.
`Reactor::scheduler()` gives access to a reactor thread's scheduler.

## What is left out

Work stealing and fiber migration, priorities, fiber-local storage, and a ucontext backend. None
of them is used by Memoria today, and each can be added later without changing the interfaces
above.
