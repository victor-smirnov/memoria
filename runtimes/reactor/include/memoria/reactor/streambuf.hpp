
// Copyright 2018 Victor Smirnov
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

#include <memoria/core/tools/iostreams.hpp>
#include <memoria/reactor/file.hpp>
#include <memoria/core/memory/ptr_cast.hpp>

#include <memoria/core/memory/malloc.hpp>

#include <iterator>

namespace memoria {
namespace reactor {

template<class CharT = char>
class BinaryOStreamBuf;

template <>
class BinaryOStreamBuf<char>: public std::basic_streambuf<char> {

    using CharT         = char;

    using Base          = std::basic_streambuf<CharT>;
    using char_type     = typename Base::char_type;
    using int_type      = typename Base::int_type;
    using Traits        = typename Base::traits_type;

    size_t size_;
    UniquePtr<CharT> buffer_;

    IBinaryOutputStream* output_stream_{};
    Error status_;

public:
    BinaryOStreamBuf(IBinaryOutputStream* output_stream, size_t size = 1024):
        size_(size),
        buffer_(allocate_system_zeroed<CharT>(size)),
        output_stream_(output_stream)
    {
        Base::setp(buffer_.get(), buffer_.get() + size_);
    }

    // The first write error; the stream that owns this buffer sees badbit.
    // Writes after an error are dropped.
    Error take_status() noexcept {
        return std::move(status_);
    }

protected:
    int_type overflow(int_type ch)
    {
        if (sync() < 0) {
            return Traits::eof();
        }

        if (ch != Traits::eof())
        {
            *buffer_.get() = Traits::to_char_type(ch);
            Base::pbump(1);
        }

        return ch;
    }

    int sync()
    {
        auto size = std::distance(Base::pbase(), Base::pptr());
        if (size > 0)
        {
            if (!status_.empty()) {
                Base::setp(buffer_.get(), buffer_.get() + size_);
                return -1;
            }

            auto written = output_stream_->write(ptr_cast<uint8_t>(buffer_.get()), size);
            if (!written) {
                status_ = std::move(written.error());
                Base::setp(buffer_.get(), buffer_.get() + size_);
                return -1;
            }
            Base::pbump(-(int32_t)*written);
        }

        return 0;
    }
};


template<class CharT = char>
class BinaryIStreamBuf;

template <>
class BinaryIStreamBuf<char>: public std::basic_streambuf<char> {

    using CharT         = char;

    using Base          = std::basic_streambuf<CharT>;
    using char_type     = typename Base::char_type;
    using int_type      = typename Base::int_type;
    using Traits        = typename Base::traits_type;

    size_t size_;
    UniquePtr<CharT> buffer_;
    IBinaryInputStream* input_stream_{};
    Error status_;

public:
    BinaryIStreamBuf(IBinaryInputStream* input_stream, size_t size = 1024):
        size_(size),
        buffer_(allocate_system_zeroed<CharT>(size)),
        input_stream_(input_stream)
    {
        Base::setg(buffer_.get(), buffer_.get() + size_, buffer_.get() + size_);
    }

    // The read error that ended the stream, if one did; the stream that owns
    // this buffer sees the end of the input.
    Error take_status() noexcept {
        return std::move(status_);
    }

protected:
    int_type underflow()
    {
        if (!status_.empty()) {
            return Traits::eof();
        }

        auto result = input_stream_->read(ptr_cast<uint8_t>(buffer_.get()), size_);
        if (!result) {
            status_ = std::move(result.error());
            return Traits::eof();
        }

        size_t read = *result;
        if (read != 0)
        {
            setg(buffer_.get(), buffer_.get(), buffer_.get() + read);
            return Traits::to_int_type(*gptr());
        }
        else {
            return Traits::eof();
        }
    }
};



}}
