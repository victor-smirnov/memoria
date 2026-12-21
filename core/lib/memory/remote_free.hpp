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

// The transport of remote frees (docs/memory-design.md, "Remote frees").
//
// The heaps use it through a few operations only: push(block) on any thread,
// drain(fn) and empty() on the thread that holds the owner's heap, and
// maybe_pending() on any thread. It is one intrusive multi-producer,
// single-consumer queue per owner CPU (Vyukov's). Threads that are not
// reactors use it; the reactors send their remote frees in batches over
// their SPSC matrix instead (heaps.hpp, start_remote_batches()), and fall back
// to this queue when a batch cannot go there.
//
// The queue links blocks through their first 8 bytes; every block of a CPU
// heap has at least 16. A push is two atomic exchanges, one on the queue's
// tail and one that links the block. The consumer never waits: a block whose
// push is half done (exchanged, not yet linked) stops the drain, and the
// next drain takes it.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace memoria::memory::detail {

class RemoteFreeQueue {
    struct Node {
        void* next;
    };

    static std::atomic_ref<void*> link(const Node* node) noexcept {
        return std::atomic_ref<void*>(const_cast<Node*>(node)->next);
    }

    static Node* next_of(const Node* node) noexcept {
        return static_cast<Node*>(link(node).load(std::memory_order_acquire));
    }

    // Written by the producers.
    alignas(64) std::atomic<Node*> tail_;

    // The consumer's end. The stub is the node the queue holds when it has no
    // blocks.
    alignas(64) Node* head_;
    Node stub_;

    // The link is an exchange too, and sequentially consistent: a pusher
    // reads the owner's holder state after it, and an owner that leaves
    // reads the queue after giving the heap up (heaps.cpp, release_heap()),
    // so one of the two sees the other.
    void push_node(Node* node) noexcept
    {
        link(node).store(nullptr, std::memory_order_relaxed);
        Node* prev = tail_.exchange(node, std::memory_order_acq_rel);
        (void)link(prev).exchange(node, std::memory_order_seq_cst);
    }

    // The next block, or nullptr if there is none or the next one's push is
    // not finished.
    Node* pop() noexcept
    {
        Node* head = head_;
        Node* next = next_of(head);
        if (head == &stub_) {
            if (!next) {
                return nullptr;
            }
            head_ = next;
            head = next;
            next = next_of(next);
        }
        if (next) {
            head_ = next;
            return head;
        }
        if (head != tail_.load(std::memory_order_acquire)) {
            return nullptr;
        }
        push_node(&stub_);
        next = next_of(head);
        if (next) {
            head_ = next;
            return head;
        }
        return nullptr;
    }

public:
    RemoteFreeQueue() noexcept:
        tail_(&stub_), head_(&stub_), stub_{nullptr}
    {}

    RemoteFreeQueue(const RemoteFreeQueue&) = delete;
    RemoteFreeQueue& operator=(const RemoteFreeQueue&) = delete;

    // Any thread. The block must not be touched by the caller afterwards.
    void push(void* block) noexcept {
        push_node(static_cast<Node*>(block));
    }

    // The consumer. Calls fn(block) for each block it can take; returns how
    // many it took.
    template <typename Fn>
    size_t drain(Fn&& fn)
    {
        size_t count = 0;
        while (Node* node = pop()) {
            fn(static_cast<void*>(node));
            count++;
        }
        return count;
    }

    // The consumer: true if no block was pushed since the last drain. Two
    // loads, one of them of a line the producers write only when the queue
    // goes from empty to not empty.
    bool empty() const noexcept {
        return head_ == &stub_ && next_of(&stub_) == nullptr;
    }

    // Any thread: false if every pushed block has been drained. After a
    // drain that took everything, the stub is the queue's last node again.
    bool maybe_pending() const noexcept {
        return tail_.load(std::memory_order_seq_cst) != &stub_;
    }

    // The consumer, for statistics and checks: calls fn(block) for each
    // linked block of the queue, without taking it; at most `max` of them.
    template <typename Fn>
    size_t for_each(Fn&& fn, size_t max = SIZE_MAX) const
    {
        size_t count = 0;
        for (const Node* node = head_; node && count < max; node = next_of(node)) {
            if (node != &stub_) {
                fn(static_cast<const void*>(node));
                count++;
            }
        }
        return count;
    }
};

}
