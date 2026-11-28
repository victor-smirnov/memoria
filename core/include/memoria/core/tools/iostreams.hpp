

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

#include <memoria/core/types.hpp>

#include <memoria/core/error.hpp>
#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/tools/pimpl_base.hpp>

#include <functional>
#include <limits>
#include <memory>
#include <utility>
#include <type_traits>

#include <stdint.h>

namespace memoria {

// Byte streams of the reactor (sockets, pipes, files, the console). A failed
// read or write is an error, ErrorCode::IO with the system's message; the end
// of the stream, or a peer that closed the connection, is a read or write of
// 0 bytes.
class IBinaryInputStream: public Referenceable {
public:
    virtual ~IBinaryInputStream() noexcept {}
    [[nodiscard]] virtual Expected<size_t> read(uint8_t* data, size_t size) = 0;
    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() const = 0;
};


class IBinaryOutputStream: public Referenceable {
public:
    virtual ~IBinaryOutputStream() noexcept {}
    [[nodiscard]] virtual Expected<size_t> write(const uint8_t* data, size_t size) = 0;
    [[nodiscard]] virtual Expected<void> flush() = 0;
    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() const = 0;
};

class IBinaryIOStream: public IBinaryInputStream, public IBinaryOutputStream {
public:
    virtual ~IBinaryIOStream() noexcept {}
};


struct BinaryInputStream final: PimplBase<IBinaryInputStream> {

    using Base = PimplBase<IBinaryInputStream>;

    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(BinaryInputStream)


    [[nodiscard]] Expected<size_t> read(uint8_t* data, size_t size) {
        return ptr_->read(data, size);
    }

    // Reads until `size` bytes are read or the stream ends; returns the
    // number of bytes read.
    [[nodiscard]] Expected<size_t> read_fully(uint8_t* data, size_t size, std::function<void()> yield_fn = []{})
    {
        size_t cnt = 0;
        while (cnt < size) {
            LOGOS_TRY(size_t rr, read(data + cnt, size - cnt));
            if (MMA_UNLIKELY(rr == 0)) {
                break;
            }
            else if (MMA_UNLIKELY(rr < size - cnt)) {
                yield_fn();
            }
            cnt += rr;
        }
        return cnt;
    }

    bool is_closed() const {
        return this->ptr_->is_closed();
    }

    [[nodiscard]] Expected<void> close() {
        return this->ptr_->close();
    }

};


struct BinaryOutputStream final: PimplBase<IBinaryOutputStream>{

    using Base = PimplBase<IBinaryOutputStream>;

    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(BinaryOutputStream)

    [[nodiscard]] Expected<size_t> write(const uint8_t* data, size_t size) {
        return ptr_->write(data, size);
    }

    // Writes until `size` bytes are written or the stream is closed; returns
    // the number of bytes written.
    [[nodiscard]] Expected<size_t> write_fully(const uint8_t* data, size_t size, std::function<void()> yield_fn = []{})
    {
        size_t cnt = 0;
        while (cnt < size) {
            LOGOS_TRY(size_t rr, write(data + cnt, size - cnt));
            if (rr == 0) {
                if (!is_closed()) {
                    yield_fn();
                }
                else {
                    break;
                }
            }
            cnt += rr;
        }
        return cnt;
    }

    [[nodiscard]] Expected<void> flush() {
        return ptr_->flush();
    }

    [[nodiscard]] Expected<void> close() {
        return ptr_->close();
    }


    bool is_closed() const {
        return this->ptr_->is_closed();
    }
};


}
