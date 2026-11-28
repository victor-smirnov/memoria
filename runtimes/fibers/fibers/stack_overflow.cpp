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

#include <memoria/fibers/scheduler.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

namespace memoria::fibers {

namespace {

struct sigaction previous_segv_action{};

// Async-signal-safe output helpers.
void write_str(const char* str, std::size_t len) noexcept
{
    while (len > 0) {
        ssize_t res = ::write(STDERR_FILENO, str, len);
        if (res <= 0) {
            if (res < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        str += res;
        len -= static_cast<std::size_t>(res);
    }
}

void write_str(const char* str) noexcept {
    write_str(str, std::strlen(str));
}

void write_u64(std::uint64_t value) noexcept
{
    char buf[24];
    char* pos = buf + sizeof(buf);
    do {
        *--pos = static_cast<char>('0' + value % 10);
        value /= 10;
    }
    while (value > 0);
    write_str(pos, static_cast<std::size_t>(buf + sizeof(buf) - pos));
}

void segv_handler(int sig, siginfo_t* info, void* ucontext)
{
    // The scheduler pointer is a thread_local of this thread that was already
    // initialized, reading it allocates nothing.
    if (Scheduler* scheduler = Scheduler::current_if_any())
    {
        const FiberContext* ctx = scheduler->running();
        if (ctx && ctx->stack().in_guard_page(info->si_addr))
        {
            write_str("memoria::fibers: stack overflow in fiber ");
            write_u64(static_cast<std::uint64_t>(ctx->id()));
            write_str(" '");
            write_str(ctx->name().data(), ctx->name().size());
            write_str("', stack size ");
            write_u64(ctx->stack_size());
            write_str(" bytes\n");
            std::abort();
        }
    }

    // Not ours: hand over to the previous handler, or restore the default
    // action and let the faulting instruction run again.
    if (previous_segv_action.sa_flags & SA_SIGINFO) {
        previous_segv_action.sa_sigaction(sig, info, ucontext);
    }
    else if (previous_segv_action.sa_handler != SIG_DFL && previous_segv_action.sa_handler != SIG_IGN) {
        previous_segv_action.sa_handler(sig);
    }
    else {
        ::signal(SIGSEGV, SIG_DFL);
    }
}

// The alternate signal stack of one thread. The handler has to run somewhere
// else than the overflowed stack.
class AltStack {
    void* memory_{};
    std::size_t size_{};
    stack_t previous_{};

public:
    AltStack()
    {
        long min_size = ::sysconf(_SC_SIGSTKSZ);
        size_ = std::max<std::size_t>(min_size > 0 ? static_cast<std::size_t>(min_size) : 0, 128 * 1024);

        memory_ = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
        // Out of address space: terminates, as out of memory does.
        if (memory_ == MAP_FAILED) {
            panic("memoria::fibers: can't map an alternate signal stack: {}", std::strerror(errno));
        }

        stack_t ss{};
        ss.ss_sp = memory_;
        ss.ss_size = size_;
        ss.ss_flags = 0;

        // EINVAL or ENOMEM for a stack of this size: a programming error.
        if (::sigaltstack(&ss, &previous_) != 0) {
            panic("memoria::fibers: can't install an alternate signal stack: {}", std::strerror(errno));
        }
    }

    // Puts this stack back if something replaced the thread's alternate
    // signal stack since.
    void ensure_installed() noexcept
    {
        stack_t current{};
        if (::sigaltstack(nullptr, &current) == 0 && current.ss_sp != memory_)
        {
            stack_t ss{};
            ss.ss_sp = memory_;
            ss.ss_size = size_;
            ::sigaltstack(&ss, nullptr);
        }
    }

    AltStack(const AltStack&) = delete;
    AltStack& operator=(const AltStack&) = delete;

    ~AltStack() noexcept
    {
        if (memory_) {
            // Put back what the thread had, then free ours.
            ::sigaltstack(&previous_, nullptr);
            ::munmap(memory_, size_);
        }
    }
};

}

void install_stack_overflow_handler()
{
    // Installed again when someone replaced it since (test frameworks do).
    static std::mutex install_mutex;
    {
        std::lock_guard<std::mutex> lock(install_mutex);

        struct sigaction current{};
        ::sigaction(SIGSEGV, nullptr, &current);

        bool ours = (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == segv_handler;
        if (!ours)
        {
            struct sigaction action{};
            action.sa_sigaction = segv_handler;
            action.sa_flags = SA_SIGINFO | SA_ONSTACK;
            sigemptyset(&action.sa_mask);

            // sigaction() of SIGSEGV fails only for invalid arguments.
            if (::sigaction(SIGSEGV, &action, &previous_segv_action) != 0) {
                panic("memoria::fibers: can't install the SIGSEGV handler: {}", std::strerror(errno));
            }
        }
    }

    thread_local AltStack alt_stack;
    alt_stack.ensure_installed();
}

}
