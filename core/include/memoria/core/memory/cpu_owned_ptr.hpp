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

// An owning pointer to an object that belongs to one CPU (docs/memory-design.md,
// "Objects owned by one CPU"), as Seastar's foreign_ptr.
//
// Freeing memory on another CPU is safe (a remote free); running a
// destructor there may not be, when the destructor touches CPU-local state.
// CpuOwnedPtr remembers the CPU it was made on. Released on that CPU, it
// deletes the object at once; released anywhere else (another reactor, a
// thread-pool worker), it sends the deletion to the owner, where it runs as
// a reactor message.
//
//   auto ptr = memory::make_cpu_owned<Session>(args...);   // on CPU 2
//   engine().run_at(5, [p = std::move(ptr)] mutable { ... });
//   // the lambda dies on CPU 5; ~Session runs on CPU 2
//
// The sending is done by a function the reactor installs at startup
// (set_cpu_task_sender()). Where there is none, or the owner's reactor is not
// running (before startup, after shutdown), the object is deleted on the
// releasing thread.
//
// The deleter must be stateless: the owner gets only the pointer.

#include <memoria/core/memory/heaps.hpp>

#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace memoria::memory {

using CpuTask = void (*)(void* arg) noexcept;

// Runs `task(arg)` on `cpu`'s reactor later; false if it can't (no reactor
// runs on that CPU). Called on any thread.
using CpuTaskSender = bool (*)(int cpu, CpuTask task, void* arg) noexcept;

// Installs the sender; nullptr removes it. Returns the previous one.
CpuTaskSender set_cpu_task_sender(CpuTaskSender sender) noexcept;

// Sends `task(arg)` to `cpu` with the installed sender; false if there is no
// sender or it refused.
bool send_cpu_task(int cpu, CpuTask task, void* arg) noexcept;


template <typename T, typename Deleter = std::default_delete<T>>
class CpuOwnedPtr {
    static_assert(std::is_empty_v<Deleter> && std::is_default_constructible_v<Deleter>,
                  "the deleter runs on the owner CPU from the pointer alone, so it must be stateless");

    T* ptr_{};
    int cpu_{-1};

    template <typename, typename> friend class CpuOwnedPtr;

    static void destroy(void* ptr) noexcept {
        Deleter{}(static_cast<T*>(ptr));
    }

public:
    using element_type = T;
    using pointer = T*;

    constexpr CpuOwnedPtr() noexcept = default;
    constexpr CpuOwnedPtr(std::nullptr_t) noexcept {}

    // Takes `ptr`, owned by the calling thread's CPU (-1 on a thread bound
    // to no CPU: the object is then deleted wherever it is released).
    explicit CpuOwnedPtr(T* ptr) noexcept:
        ptr_(ptr), cpu_(ptr ? current_cpu() : -1)
    {}

    // Takes `ptr`, owned by `cpu`.
    CpuOwnedPtr(T* ptr, int cpu) noexcept:
        ptr_(ptr), cpu_(ptr ? cpu : -1)
    {}

    explicit CpuOwnedPtr(std::unique_ptr<T, Deleter>&& ptr) noexcept:
        CpuOwnedPtr(ptr.release())
    {}

    CpuOwnedPtr(CpuOwnedPtr&& other) noexcept:
        ptr_(std::exchange(other.ptr_, nullptr)), cpu_(std::exchange(other.cpu_, -1))
    {}

    template <typename U>
        requires std::is_convertible_v<U*, T*> && std::has_virtual_destructor_v<T>
    CpuOwnedPtr(CpuOwnedPtr<U, std::default_delete<U>>&& other) noexcept:
        ptr_(std::exchange(other.ptr_, nullptr)), cpu_(std::exchange(other.cpu_, -1))
    {}

    CpuOwnedPtr(const CpuOwnedPtr&) = delete;
    CpuOwnedPtr& operator=(const CpuOwnedPtr&) = delete;

    CpuOwnedPtr& operator=(CpuOwnedPtr&& other) noexcept
    {
        if (this != &other) {
            // Taken before the old object is deleted: `other` may live in it
            // (M-R1).
            T* ptr = std::exchange(other.ptr_, nullptr);
            int cpu = std::exchange(other.cpu_, -1);
            reset();
            ptr_ = ptr;
            cpu_ = cpu;
        }
        return *this;
    }

    CpuOwnedPtr& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    ~CpuOwnedPtr() noexcept {
        reset();
    }

    // Deletes the object: here on its owner CPU, else on the owner.
    void reset() noexcept
    {
        T* ptr = std::exchange(ptr_, nullptr);
        int cpu = std::exchange(cpu_, -1);
        if (!ptr) {
            return;
        }
        if (cpu < 0 || cpu == current_cpu() || !send_cpu_task(cpu, &destroy, ptr)) {
            destroy(ptr);
        }
    }

    // Gives the object up without deleting it.
    [[nodiscard]] T* release() noexcept {
        cpu_ = -1;
        return std::exchange(ptr_, nullptr);
    }

    T* get() const noexcept { return ptr_; }
    T& operator*() const noexcept { return *ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    // The CPU the object belongs to; -1 for none or for no object.
    int owner_cpu() const noexcept { return cpu_; }

    // True on the thread of the owner CPU (or if the object has no owner).
    bool on_owner() const noexcept { return cpu_ < 0 || cpu_ == current_cpu(); }
};

template <typename T, typename... Args>
CpuOwnedPtr<T> make_cpu_owned(Args&&... args) {
    return CpuOwnedPtr<T>(new T(std::forward<Args>(args)...));
}

}
