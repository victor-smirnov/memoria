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

// A body on its way out, as pieces: bytes the stream copied (write()), or
// bytes handed over with their owner (write_owned()). Private to the library.

#include <memoria/http/message.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>

namespace memoria::http {

// One piece: `text` when the stream copied the bytes, `owned` otherwise.
struct OutChunk {
    std::string text;
    OwnedBytes owned;

    OutChunk() = default;
    explicit OutChunk(std::string t) noexcept: text(std::move(t)) {}
    explicit OutChunk(OwnedBytes o) noexcept: owned(std::move(o)) {}

    bool is_owned() const noexcept {return !owned.empty();}

    const uint8_t* data() const noexcept {
        return is_owned() ? owned.data() : reinterpret_cast<const uint8_t*>(text.data());
    }
    std::size_t size() const noexcept {
        return is_owned() ? owned.size() : text.size();
    }
};

// The pieces of an HTTP/2 body, which nghttp2's data source copies out
// from the front. Small writes go into the last piece while it holds copied
// bytes, is under GATHER and is not partly taken already.
class OutQueue {
    static constexpr std::size_t GATHER = 16 * 1024;

    std::deque<OutChunk> chunks_;
    std::size_t pos_{0};        // taken of the front piece
    std::size_t bytes_{0};      // not taken yet

public:
    std::size_t size() const noexcept {return bytes_;}
    bool empty() const noexcept {return bytes_ == 0;}

    void append(std::string_view data)
    {
        if (data.empty()) {
            return;
        }
        bool into_back = !chunks_.empty() && !chunks_.back().is_owned() &&
                         chunks_.back().text.size() < GATHER && (chunks_.size() > 1 || pos_ == 0);
        if (into_back) {
            chunks_.back().text.append(data);
        }
        else {
            chunks_.emplace_back(std::string(data));
        }
        bytes_ += data.size();
    }

    void push(std::string&& text)
    {
        if (text.empty()) {
            return;
        }
        bytes_ += text.size();
        chunks_.emplace_back(std::move(text));
    }

    void push(OwnedBytes&& owned)
    {
        if (owned.empty()) {
            return;
        }
        bytes_ += owned.size();
        chunks_.emplace_back(std::move(owned));
    }

    // Copies up to `size` bytes from the front; what is taken in full is
    // released.
    std::size_t take(uint8_t* out, std::size_t size) noexcept
    {
        std::size_t n = 0;
        while (n < size && !chunks_.empty())
        {
            OutChunk& front = chunks_.front();
            std::size_t k = std::min(size - n, front.size() - pos_);
            std::memcpy(out + n, front.data() + pos_, k);
            n += k;
            pos_ += k;
            if (pos_ == front.size()) {
                chunks_.pop_front();
                pos_ = 0;
            }
        }
        bytes_ -= n;
        return n;
    }

    void clear() noexcept
    {
        chunks_.clear();
        pos_ = 0;
        bytes_ = 0;
    }
};

}
