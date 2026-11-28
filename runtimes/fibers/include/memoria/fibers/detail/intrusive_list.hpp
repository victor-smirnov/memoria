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

#include <cassert>
#include <concepts>
#include <cstddef>

namespace memoria::fibers::detail {

// A node of a circular doubly linked list. An unlinked node points to itself,
// so a node can leave whatever list holds it without knowing that list.
class ListNode {
    ListNode* prev_{this};
    ListNode* next_{this};

public:
    ListNode() noexcept = default;
    ListNode(const ListNode&) = delete;
    ListNode& operator=(const ListNode&) = delete;

    ~ListNode() noexcept {
        assert(!is_linked());
    }

    bool is_linked() const noexcept {
        return next_ != this;
    }

    void unlink() noexcept
    {
        prev_->next_ = next_;
        next_->prev_ = prev_;
        prev_ = next_ = this;
    }

    void link_before(ListNode* pos) noexcept
    {
        assert(!is_linked());
        prev_ = pos->prev_;
        next_ = pos;
        pos->prev_->next_ = this;
        pos->prev_ = this;
    }

    ListNode* next() const noexcept {return next_;}
};

// An element type links into a List<T, Hook> by deriving from Hook, a
// distinct subclass of ListNode per list kind. One element can then sit in
// lists of different kinds at once.
template <typename T, typename Hook>
concept ListElement = std::derived_from<Hook, ListNode> && std::derived_from<T, Hook>;

// An intrusive FIFO list. It does not own its elements. T may be incomplete
// where the list type is named; ListElement is checked where it is used.
template <typename T, typename Hook>
class List {
    ListNode head_;

    static T* owner(ListNode* node) noexcept
    {
        static_assert(ListElement<T, Hook>);
        return static_cast<T*>(static_cast<Hook*>(node));
    }

    static Hook* hook(T* item) noexcept
    {
        static_assert(ListElement<T, Hook>);
        return static_cast<Hook*>(item);
    }

public:
    List() noexcept = default;
    List(const List&) = delete;
    List& operator=(const List&) = delete;

    ~List() noexcept {
        assert(empty());
    }

    bool empty() const noexcept {
        return !head_.is_linked();
    }

    void push_back(T* item) noexcept {
        hook(item)->link_before(&head_);
    }

    T* front() const noexcept
    {
        assert(!empty());
        return owner(head_.next());
    }

    T* pop_front() noexcept
    {
        T* item = front();
        hook(item)->unlink();
        return item;
    }

    static void erase(T* item) noexcept {
        hook(item)->unlink();
    }

    static bool is_linked(const T* item) noexcept {
        return static_cast<const Hook*>(item)->is_linked();
    }

    // Moves every element of `other` to the back of this list, keeping order.
    void splice_back(List& other) noexcept
    {
        while (!other.empty()) {
            push_back(other.pop_front());
        }
    }

    // `fn` may unlink the element it is given.
    template <typename Fn>
    void for_each(Fn&& fn) const
    {
        for (ListNode* node = head_.next(); node != &head_;) {
            ListNode* next = node->next();
            fn(owner(node));
            node = next;
        }
    }

    std::size_t size() const noexcept
    {
        std::size_t cnt{};
        for (const ListNode* node = head_.next(); node != &head_; node = node->next()) {
            ++cnt;
        }
        return cnt;
    }
};

}
