
// Copyright 2017 Victor Smirnov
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

#pragma once

#include <memoria/core/config.hpp>
#include <memoria/core/strings/format.hpp>
#include <memoria/core/memory/ptr_cast.hpp>

#include <memoria/reactor/message/thread_pool_message.hpp>

#include <memoria/fibers/fibers.hpp>

#include <memoria/reactor/file.hpp>
#include <memoria/reactor/timer.hpp>
#include <memoria/reactor/shared_queue.hpp>

#include <memoria/reactor/linux/linux_smp.hpp>
#include <memoria/reactor/linux/linux_io_poller.hpp>

#include <memoria/reactor/thread_pool.hpp>
#include <memoria/reactor/ring_buffer.hpp>

#include <memoria/reactor/console_streams.hpp>
#include <memoria/reactor/streambuf.hpp>

#include <thread>
#include <memory>
#include <atomic>
#include <chrono>
#include <list>
#include <type_traits>
#include <vector>

namespace memoria {
namespace reactor {

class Reactor;

Reactor& engine();

namespace detail {

template <typename T> struct IsExpected: std::false_type {};
template <typename T> struct IsExpected<Expected<T>>: std::true_type {};

// What Reactor::call() returns for a task that returns R: R if it is an
// Expected already, else Expected<R>.
template <typename R>
using CallResult = std::conditional_t<IsExpected<R>::value, R, Expected<R>>;

}

class Reactor: public std::enable_shared_from_this<Reactor> {

    std::shared_ptr<Smp> smp_ {};
    int cpu_;

    // This reactor's side of the SPSC matrix (inbox.hpp): its rings to all
    // CPUs with their overflow lists, and its rings from all CPUs with its
    // queue from threads that are not reactors.
    Outgoing outgoing_;
    Incoming incoming_;

    // Kind 3: this reactor's lists of tasks for shared queues, and the
    // queues it takes tasks from (shared_queue.hpp).
    SharedOutgoing shared_out_;
    std::vector<SharedQueuePtr> subscriptions_;
    // Unsubscribed while the event loop walked subscriptions_; removed
    // after the walk.
    std::vector<const SharedQueue*> unsubscribed_;
    bool taking_shared_{false};
    // True while a shared queue's task runs (builds without NDEBUG).
    bool in_shared_task_{false};
    bool own_thread_;
    
    std::thread worker_;
    
    bool running_{false};
    
    // Created on the reactor's thread when its event loop starts.
    std::unique_ptr<fibers::Scheduler> scheduler_{};
    
    ThreadPool thread_pool_;
    
    RingBuffer<Message*> ring_buffer_{1024};
    
    IOPoller io_poller_;

    uint64_t io_poll_cnt_{};
    uint64_t yield_cnt_{};

    ConsoleOutputStream stdout_{1};
    ConsoleOutputStream stderr_{2};
    ConsoleInputStream stdin_{3};

    BinaryOStreamBuf<char> stdout_streambuf_{&stdout_};
    BinaryOStreamBuf<char> stderr_streambuf_{&stderr_};

    std::basic_ostream<char> cout_{&stdout_streambuf_};
    std::basic_ostream<char> cerr_{&stderr_streambuf_};

    int exit_status_{};

    bool shutdown_requested_{false};

    uint64_t service_fibers_{2};

public:
    using Clock = std::chrono::system_clock;
    using TimePoint = std::chrono::time_point<Clock>;

private:
    // Idle sleep (docs/reactor-queues.md, "Idle sleep"): the idle time after
    // which the event loop sleeps (negative: never), the idle iterations so
    // far, when the idle time started (read every IDLE_CLOCK_EVERY idle
    // iterations), and the sleeps.
    static constexpr uint64_t IDLE_CLOCK_EVERY = 64;
    int64_t idle_spin_ns_{200'000};
    uint64_t idle_iterations_{};
    std::chrono::steady_clock::time_point idle_since_{};
    std::atomic<uint64_t> idle_sleeps_{0};
    // The busy fraction (docs/msqld-parallelism-design.md, P5a): the time of
    // the iterations that worked, over a window of at least BUSY_WINDOW_NS,
    // folded into an EWMA of about BUSY_TAU_NS; permille.
    static constexpr int64_t BUSY_WINDOW_NS = 1'000'000;
    static constexpr double BUSY_TAU_NS = 100'000'000.0;
    std::atomic<uint32_t> busy_permille_{0};
    std::atomic<int64_t> busy_published_ns_{0};   // when busy_permille_ was written
    // Iterations are timed in the CPU's cycle counter (rdtsc: no system call,
    // two instructions; the clock read an iteration cost 1500 instructions a
    // point query in the idle spin); the window's end is told by its count
    // of ticks a millisecond, measured against steady_clock at each window.
    uint64_t busy_ticks_{};
    uint64_t busy_window_ticks_{};      // the window's start, in ticks
    int64_t busy_window_ns_{};          // and in steady_clock's ns
    uint64_t ticks_per_window_{1'000'000};
    double busy_ewma_{};
    void account_busy(uint64_t iteration_start, uint64_t now, bool worked) noexcept;
    static uint64_t busy_ticks() noexcept
    {
#if defined(__x86_64__) || defined(__i386__)
        return __builtin_ia32_rdtsc();
#else
        return uint64_t(steady_ns());
#endif
    }
    static int64_t steady_ns() noexcept
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

public:
	using EventLoopTask = std::function<void(void)>;
private:
	std::vector<EventLoopTask> event_loop_tasks_;

public:
    Reactor(std::shared_ptr<Smp> smp, int cpu, bool own_thread):
        smp_(smp), cpu_(cpu),
        outgoing_(cpu, smp->cpu_num(), smp->rings(), smp->wake_words()),
        incoming_(cpu, smp->cpu_num(), smp->rings(), smp->inbox(cpu)),
        shared_out_(cpu),
        own_thread_(own_thread), thread_pool_(1, 1000, smp_),
        io_poller_(cpu, ring_buffer_)
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    
    Reactor(const Reactor&) = delete;
    Reactor(Reactor&&) = delete;
    
    Reactor* operator=(const Reactor&) = delete;
    Reactor* operator=(Reactor&&) = delete;

    int exit_status() const {return exit_status_;}

    void start_service_fiber() {
        service_fibers_++;
    }

    void stop_service_fiber()
    {
        BOOST_ASSERT_MSG(service_fibers_ > 0, "No service tibers running");
        service_fibers_--;
    }

    // The idle sleeps of this reactor's event loop so far; any thread.
    uint64_t idle_sleeps() const noexcept {
        return idle_sleeps_.load(std::memory_order_relaxed);
    }

    // The next iteration of the event loop polls I/O (it does every 32): a
    // fiber yielding for others (a long statement, P6) lets the ones whose
    // sockets became ready run, not only those ready already.
    void poll_io_soon() noexcept { io_poll_cnt_ = uint64_t(1) << 40; }

    // The share of its time the event loop worked (messages, tasks, fibers,
    // I/O) over the last ~100 ms, in permille; any thread (P5a).
    // A loop asleep publishes nothing: the value read decays as an idle
    // loop's would since it was written.
    uint32_t busy() const noexcept;
    
    int cpu() const {return cpu_;}
    int cpu_num() const {return smp_->cpu_num();}

    // The counters of this reactor's sends; read on its thread.
    OutgoingStats outgoing_stats() const {return outgoing_.stats();}

    // The counters of `cpu`'s queue from threads that are not reactors, and
    // of its wake-ups; read on any thread.
    InboxStats inbox_stats(int cpu) const {return smp_->inbox_stats(cpu);}

    // Idle sleep (inbox.hpp, WakeWord), the receiver's half of the contract
    // without the event loop, for tests: on this reactor's thread, announces
    // the sleep, looks at the queues once more, and if nothing was published
    // to this CPU, blocks the thread on the word's futex until a sender wakes
    // it. Returns false if it found work and did not sleep. Nothing else runs
    // on the CPU meanwhile. (The event loop's own sleep is in epoll, with I/O
    // and timers: try_idle_sleep().)
    bool sleep_until_woken()
    {
        WakeWord& wake = smp_->wake_word(cpu_);
        wake.prepare_sleep();
        if (!incoming_.empty()) {
            wake.cancel_sleep();
            return false;
        }
        wake.wait();
        return true;
    }

    // True while `cpu` has announced an idle sleep that no sender ended yet.
    bool cpu_sleeping(int cpu) const {return smp_->wake_word(cpu).sleeping();}
    bool own_thread() const {return own_thread_;}
    
    IOPoller& io_poller() {return io_poller_;}
    const IOPoller& io_poller() const {return io_poller_;}

    // Blocks the calling fiber for `time`. The scheduler's timer wakes it:
    // the event loop runs the scheduler on every iteration, and nothing here
    // can fail. (A timerfd per sleep did this before, with three system
    // calls that could fail.)
    void sleep_for(const std::chrono::milliseconds& time) {
        assert_may_block();
        fibers::this_fiber::sleep_for(time);
    }
    
    void join() 
    {
        if (own_thread())
        {
            return worker_.join();
        }
    }

    // Stack size of the reactor's fibers. Stacks are reserved, not committed,
    // so the size costs address space only.
    static constexpr std::size_t FIBER_STACK_SIZE = 16 * 1024 * 1024;

    // Blocks the running fiber until resume_fiber() is called on it.
    void suspend_fiber(const char* reason)
    {
        assert_may_block();
        scheduler_->suspend(reason);
    }

    void resume_fiber(fibers::FiberContext* ctx)
    {
        scheduler_->resume(ctx);
    }

    fibers::FiberContext* running_fiber() const {
        return scheduler_->running();
    }
    
    template <typename Fn, typename... Args>
    auto run_at(int target_cpu, Fn&& task, Args&&... args)
    {
        if (target_cpu != cpu_) 
        {
            assert_may_block();
            auto ctx = scheduler_->running();

            auto msg = make_fiber_lambda_message(cpu_, this, ctx, std::forward<Fn>(task), std::forward<Args>(args)...);
            send_request(target_cpu, msg.get());
            scheduler_->suspend("run_at");

            return std::move(msg->result());
        }
        else {
            return task(std::forward<Args>(args)...);
        }
    }

    template <typename Fn, typename... Args>
    void run_at_v(int target_cpu, Fn&& task, Args&&... args)
    {
        if (target_cpu != cpu_)
        {
            assert_may_block();
            auto ctx = scheduler_->running();

            auto msg = make_fiber_lambda_message(cpu_, this, ctx, std::forward<Fn>(task), std::forward<Args>(args)...);
            send_request(target_cpu, msg.get());
            scheduler_->suspend("run_at");
        }
        else {
            return task(std::forward<Args>(args)...);
        }
    }

    // A message whose fiber waits for the answer is published at once:
    // holding it for the end of the iteration would only add to the wait.
    void send_request(int target_cpu, Message* msg)
    {
        smp_->submit_to(target_cpu, msg);
        if (Outgoing::current() == &outgoing_) {
            outgoing_.publish_all();
        }
    }

    
    template <typename Fn, typename... Args>
    void run_at_async(int target_cpu, Fn&& task, Args&&... args) 
    {
        if (target_cpu != cpu_) 
        {
            auto msg = make_one_way_lambda_message(cpu_, std::forward<Fn>(task), std::forward<Args>(args)...);
            smp_->submit_to(target_cpu, msg);
        }
        else {
            task(std::forward<Args>(args)...);
        }
    }


    
    // Shared queues (docs/reactor-queues.md, kind 3; shared_queue.hpp).

    // A queue for this application's reactors.
    Expected<SharedQueuePtr> make_shared_queue(const SharedQueueOptions& options = {}) {
        return SharedQueue::make(cpu_num(), options);
    }

    // From a fiber: makes each of `cpus` take tasks from `queue`, and returns
    // when all of them do. A CPU subscribed already stays so.
    void subscribe(const SharedQueuePtr& queue, const std::vector<int>& cpus)
    {
        for (int cpu : cpus) {
            run_at_v(cpu, [queue] { engine().subscribe_here(queue); });
        }
    }

    // From a fiber: each of `cpus` stops taking tasks from `queue` (after the
    // batch it runs, if any), and this returns when all of them did.
    void unsubscribe(const SharedQueuePtr& queue, const std::vector<int>& cpus)
    {
        for (int cpu : cpus) {
            run_at_v(cpu, [q = queue.get()] { engine().unsubscribe_here(*q); });
        }
    }

    // On this reactor's thread. False if it was subscribed already.
    bool subscribe_here(const SharedQueuePtr& queue);
    // On this reactor's thread. False if it was not subscribed.
    bool unsubscribe_here(const SharedQueue& queue);

    bool subscribed(const SharedQueue& queue) const;

    // A fire-and-forget task (submit_task()). Never waits on a reactor
    // thread in its event loop.
    template <typename Fn, typename... Args>
    Expected<void> submit(SharedQueue& queue, Fn&& task, Args&&... args) {
        return submit_task(queue, std::forward<Fn>(task), std::forward<Args>(args)...);
    }

    // From a fiber: runs `task(args...)` on a CPU subscribed to `queue` and
    // returns its result to this fiber, which waits for it. The result comes
    // back as an addressed message over the matrix. A task that returns an
    // Expected gives that Expected; any other R comes as Expected<R>. Fails
    // with CLOSED if the queue is closed. The task is pushed into the ring at
    // once (behind this reactor's earlier tasks for the queue).
    template <typename Fn, typename... Args>
    auto call(SharedQueue& queue, Fn&& task, Args&&... args)
    {
        using R = std::invoke_result_t<std::decay_t<Fn>, std::decay_t<Args>...>;
        using Result = detail::CallResult<R>;
        assert_may_block();

        SharedQueuePtr keep = queue.shared_from_this();
        auto ctx = scheduler_->running();
        auto msg = make_fiber_lambda_message(cpu_, this, ctx, std::forward<Fn>(task), std::forward<Args>(args)...);
        if (auto submitted = queue.submit(msg.get(), true); MMA_UNLIKELY(!submitted)) {
            return Result(std::unexpected(std::move(submitted.error())));
        }
        scheduler_->suspend("shared queue");

        if constexpr (std::is_void_v<R>) {
            msg->result();
            return Result{};
        }
        else {
            return Result(std::move(msg->result()));
        }
    }

    // From a fiber: waits until every task `queue` accepted has run. With
    // close() first, the queue is then empty for good. Fails with CONFLICT
    // if tasks are left and no CPU is subscribed to run them.
    Expected<void> drain(SharedQueue& queue)
    {
        assert_may_block();
        while (!queue.idle()) {
            if (queue.subscribers() == 0) {
                return make_error(ErrorCode::CONFLICT, "a shared queue with tasks left and no subscribers");
            }
            fibers::this_fiber::yield();
        }
        return {};
    }

    // Builds without NDEBUG: stops a shared queue's task that calls a
    // function that waits (the task runs in the event loop, outside any
    // fiber). Tasks must not block.
    void assert_may_block() const noexcept
    {
        // The event loop's own context (one-way messages with a result, CPU
        // tasks, event-loop tasks) cannot wait: suspending it stops the
        // loop, and what it waits for never arrives (M-R14: the CPU hung,
        // silently). One comparison, on the paths that wait.
        if (MMA_UNLIKELY(scheduler_ && scheduler_->in_main_context())) {
            panic("a function that waits was called outside a fiber, in the reactor's event loop "
                  "(a one-way message's or a CPU task's function); run it in a fiber");
        }
#ifndef NDEBUG
        if (MMA_UNLIKELY(in_shared_task_)) {
            panic("a shared queue's task called a function that waits; tasks must not block");
        }
#endif
    }

    template <typename Fn, typename... Args>
    auto run_in_thread_pool(Fn&& task, Args&&... args)
    {
        assert_may_block();
        auto ctx = scheduler_->running();
        BOOST_ASSERT_MSG(thread_pool_.pool_running(), "Thread pool has been alredy stopped");
        
        auto msg = make_fiber_lambda_message(cpu_, this, ctx, std::forward<Fn>(task), std::forward<Args>(args)...);
        
        while(!thread_pool_.try_run(msg.get())) 
        {
            scheduler_->yield();
        }
        
        scheduler_->suspend("thread pool");
        
        thread_pool_.release(msg.get());
        
        return msg->result();
    }

    template <typename Fn, typename RtnFn, typename... Args>
    void run_in_thread_pool_special(Fn&& task, RtnFn&& result_handler, Args&&... args)
    {
        auto ctx = scheduler_->running();
        BOOST_ASSERT_MSG(thread_pool_.pool_running(), "Thread pool has been alredy stopped");

        auto msg = make_thread_pool_lambda_message(
                    cpu_,
                    this,
                    ctx,
                    std::forward<Fn>(task),
                    std::forward<RtnFn>(result_handler),
                    std::forward<Args>(args)...
        );

        while(!thread_pool_.try_run(msg.get()))
        {
            scheduler_->yield();
        }

        msg.release();
    }

	void send_message(Message* message) {
		smp_->submit_to(message->cpu(), message);
	}

    void send_message(int cpu, Message* message) {
        smp_->submit_to(cpu, message);
    }


    friend class Application;
    friend Reactor& engine();
    friend bool has_engine();
    
    template <typename> friend class FiberMessage;
    template <typename, typename, typename, typename, typename...> friend class ThreadPoolMessage;
    friend class FiberIOMessage;
    
    void stop() {
        running_ = false;
    }
    
    fibers::Scheduler* scheduler() {return scheduler_.get();}
    const fibers::Scheduler* scheduler() const {return scheduler_.get();}
    
    void drain_pending_io_events(const Message* message)
    {
        using PMessage = Message*;
        ring_buffer_.for_each([=](PMessage& pending_event){
            if (pending_event == message){
                pending_event = nullptr;
            }
        });
    }

	void run_in_event_loop(EventLoopTask task) {
		event_loop_tasks_.push_back(task);
	}

    std::shared_ptr<Reactor> self() {return shared_from_this();}

    ConsoleOutputStream& stdout_stream() {return stdout_;}
    ConsoleOutputStream& stderr_stream() {return stderr_;}
    ConsoleInputStream& stdin_stream() {return stdin_;}

    std::basic_ostream<char>& cout() {return cout_;}
    std::basic_ostream<char>& cerr() {return cerr_;}

    template <typename... Args>
    std::basic_ostream<char>& cout(const char* fmt, Args&&... args)
    {
        cout_ << fmt::format(fmt::runtime(fmt), std::forward<Args>(args)...);
        return cout_;
    }

    template <typename... Args>
    std::basic_ostream<char>& println(const char* fmt, Args&&... args)
    {
        memoria::println(cout_, fmt, std::forward<Args>(args)...);
        return cout_;
    }

    template <typename... Args>
    std::basic_ostream<char>& coutln(const char* fmt, Args&&... args)
    {
        cout_ << fmt::format(fmt::runtime(fmt), std::forward<Args>(args)...) << std::flush << std::endl;
        return cout_;
    }

    template <typename... Args>
    std::basic_ostream<char>& cerr(const char* fmt, Args&&... args)
    {
        cerr_ << fmt::format(fmt::runtime(fmt), std::forward<Args>(args)...);
        return cerr_;
    }

    template <typename... Args>
    std::basic_ostream<char>& cerrln(const char* fmt, Args&&... args)
    {
        cerr_ << fmt::format(fmt::runtime(fmt), std::forward<Args>(args)...) << std::flush << std::endl;
        return cerr_;
    }

    bool shutdown_requested() const {return !running_;}


    // Starts a fiber that runs at once; the caller continues when the
    // fiber blocks or yields.
    template <typename Fn, typename... Args>
    fibers::fiber in_fiber(Fn&& fn, Args&&... args)
    {
        return fibers::fiber(
            fibers::launch::dispatch,
            std::forward<Fn>(fn),
            std::forward<Args>(args)...
        );
    }

private:

    // Step 5 of the event loop: one batch from each subscribed queue.
    size_t take_shared_tasks();
    void run_shared_task(SharedQueue& queue, Message* msg) noexcept;

    static thread_local Reactor* local_engine_;
    
    void start();
    void event_loop(uint64_t iopoll_timeout);

    // The idle accounting of one iteration of the event loop, and the sleep
    // when the loop has been idle for idle_spin_ns_.
    void idle_iteration(bool worked);
    void try_idle_sleep();
    static void wake_parked(void* word) noexcept;

    // The heaps' sender of remote-free batches (memory::start_remote_batches()).
    static bool send_free_batch(void* reactor, int owner, void* batch) noexcept;

    // True while the event loop runs: messages sent to this CPU are
    // processed. Read by other threads (Application's CPU task sender).
    std::atomic<bool> accepting_{false};
};

bool has_engine();

Reactor& engine();

template <typename Fn, typename... Args>
fibers::fiber in_fiber(Fn&& fn, Args&&... args)
{
    return engine().in_fiber(
        std::forward<Fn>(fn),
        std::forward<Args>(args)...
    );
}


template <typename Fn, typename... Args> 
auto engine_or_local(Fn&& fn, Args&&... args)
{
    if (has_engine()) {
        return engine().run_in_thread_pool(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }
    else {
        return fn(std::forward<Args>(args)...);
    }
}


namespace detail {

template <typename Fn>
void run_at_engine(int32_t cpu, Fn&& fn) {
    engine().run_at(cpu, std::forward<Fn>(fn));
}


template <typename T>
int32_t engine_current_cpu() {
    return engine().cpu();
}

template <typename T>
int32_t engine_cpu_num() {
    return engine().cpu_num();
}

}



}}
