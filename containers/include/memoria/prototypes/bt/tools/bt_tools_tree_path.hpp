
// Copyright 2020 Victor Smirnov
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

#include <memoria/core/tools/assert.hpp>
#include <memoria/core/types.hpp>

#include <memoria/core/tools/generic_error.hpp>

#include <array>
#include <limits>
#include <vector>

namespace memoria {

template <typename NodeT>
class TreePath {
    std::vector<NodeT> path_;
    size_t size_;

    // Where a level's node was in its parent the last time a walk put it
    // there (ctr_get_next_node, ctr_get_prev_node): a hint only. A node is
    // set through operator[] by any code, so a hint is checked against the
    // child's id before it is taken, and a wrong one costs the search it
    // saves (docs/packed-performance.md, 5.23). In place, for the levels a
    // tree has: a vector of them was an allocation at every copy of a path
    // (a chunk's iterator copies one a leaf). Levels above have none.
    static constexpr uint32_t NoHint = std::numeric_limits<uint32_t>::max();
    static constexpr size_t MaxHints = 16;

    std::array<uint32_t, MaxHints> hints_ = make_no_hints();

    static constexpr std::array<uint32_t, MaxHints> make_no_hints() noexcept {
        std::array<uint32_t, MaxHints> hh{};
        hh.fill(NoHint);
        return hh;
    }
public:
    TreePath() : path_(), size_() {}

    TreePath(size_t size) : path_(size), size_(size) {}

    TreePath(const TreePath& other) :
        path_(other.path_),
        size_(other.size_),
        hints_(other.hints_)
    {}

    TreePath(const TreePath& other, size_t level) :
        path_(other.path_.size()),
        size_(other.size_)
    {
        for (size_t ll = level; ll < size_; ll++) {
            path_[ll] = other.path_[ll];
        }
    }

    TreePath(TreePath&& other) :
        path_(std::move(other.path_)),
        size_(other.size_),
        hints_(other.hints_)
    {}

    TreePath& operator=(const TreePath& other)  {
        path_ = other.path_;
        size_ = other.size_;
        hints_ = other.hints_;
        return *this;
    }

    TreePath& operator=(TreePath&& other)  {
        path_ = std::move(other.path_);
        size_ = other.size_;
        hints_ = other.hints_;
        return *this;
    }

    // The hint of the node at `level`: its index in its parent, or
    // NoHint. To be checked against the child's id.
    uint32_t child_idx_hint(size_t level) const noexcept {
        return level < MaxHints ? hints_[level] : NoHint;
    }

    void set_child_idx_hint(size_t level, size_t idx) noexcept
    {
        if (level < MaxHints) {
            hints_[level] = static_cast<uint32_t>(idx);
        }
    }

    void resize(size_t size)
    {
        if (size > size_) {
            path_.resize(size);
            size_ = size;
        }
        else {
            size_ = size;
            for (size_t c = size; c < path_.size(); c++) {
                path_[c] = NodeT{};
            }
        }
    }

    NodeT& leaf()  {
        return path_[0];
    }

    const NodeT& leaf() const  {
        return path_[0];
    }

    NodeT& root()  {
        return path_[size_ - 1];
    }

    NodeT& operator[](size_t idx)
    {
        if (MMA_UNLIKELY(idx >= size_)) {
            terminate("Invalid tree path access");
        }

        return path_[idx];
    }

    const NodeT& operator[](size_t idx) const
    {
        if (MMA_UNLIKELY(idx >= size_)) {
            terminate("Invalid tree path access");
        }

        return path_[idx];
    }

    void set(size_t idx, const NodeT& node) {
        MEMORIA_ASSERT(idx, <=, size_);
        path_[idx] = node;
    }

    size_t size() const  {
        return size_;
    }

    void add_root(NodeT node)
    {
        if (path_.size() > size_)
        {
            path_[size_] = node;
            size_++;
        }
        else {
            path_.push_back(node);
            size_ = path_.size();
        }
    }

    void remove_root()
    {
        MEMORIA_ASSERT(size_, >, 0);
        path_[size_ - 1] = NodeT{};
        size_--;
    }

    void clear() {
        for (NodeT& node: path_) {
            node = NodeT{};
        }
        size_ = 0;
    }

    static TreePath build(const NodeT& top_node, size_t height)
    {
        TreePath path(height);
        path.set(height - 1, top_node);
        return path;
    }

    void reset_state() noexcept {
        clear();
    }
};

}
