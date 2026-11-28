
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

#include <memoria/reactor/file.hpp>
#include <memoria/reactor/dma_buffer.hpp>
#include <memoria/reactor/streambuf.hpp>

#include <memoria/core/memory/ptr_cast.hpp>


namespace memoria {
namespace reactor {
       
enum class FilePos {BEGIN, END};

template <typename Char = char> 
class FileStrembuf: public std::basic_streambuf<Char> {
    using Base = std::basic_streambuf<Char>;
    
    File file_; 
    std::unique_ptr<Char[]> buffer_;
    size_t buffer_size_;
    
    uint64_t processed_{};
    bool flushed_{false};

    // The first failure of the file; writes after it are dropped.
    Error status_;
        
public:
    using typename Base::int_type;
    using typename Base::traits_type;
    
    FileStrembuf(File file, FilePos pos = FilePos::BEGIN, size_t buffer_size = 4096): 
        file_(file),
        buffer_(std::make_unique<Char[]>(buffer_size)),
        buffer_size_(buffer_size)
    {
        reset();

        if (pos == FilePos::END)
        {
            auto size = file_.size();
            if (size) {
                processed_ = *size;
            }
            else {
                status_ = std::move(size.error());
            }
        }
    }

    // A destructor can't return the error; flush() first to see it.
    ~FileStrembuf() noexcept {
        (void)bflush();
    }

    // The first failure, which the stream that owns this buffer sees as
    // badbit.
    Error take_status() noexcept {
        return std::move(status_);
    }
    
    virtual int_type
    overflow(int_type c = traits_type::eof())
    { 
        *this->pptr() = c;

        if (!bflush(1)) {
            return traits_type::eof();
        }

        return traits_type::not_eof(c);
    }

    [[nodiscard]] Expected<void> fsync() {
        sync();
        LOGOS_TRY_VOID(flush());
        return file_.fdsync();
    }
    
    virtual int sync() {
        flushed_ = false;
        return 0;
    }
    
    [[nodiscard]] Expected<void> flush() {
        if (!bflush()) {
            return make_error(ErrorCode::IO, "file stream {}: {}", file_.path().string(), status_);
        }
        return {};
    }

private:
    bool bflush(size_t add = 0)
    {
        ptrdiff_t size = (this->pptr() - this->pbase()) + add;

        if (size > 0)
        {
            if (status_.empty())
            {
                auto written = file_.write(ptr_cast<uint8_t>(this->pbase()), processed_, size * sizeof(Char));
                if (written) {
                    processed_ += *written;
                }
                else {
                    status_ = std::move(written.error());
                }
            }
            reset();
        }

        return status_.empty();
    }
    
    void reset() {
        Base::setp(buffer_.get(), buffer_.get() + buffer_size_);
    }
};


template <typename Char = char> 
class BufferedFileOStream: public std::basic_ostream<Char> {
    using Base = std::basic_ostream<Char>;

    FileStrembuf<Char> buffer_;
public:
    BufferedFileOStream(File file, FilePos pos = FilePos::BEGIN, size_t buffer_size = 4096): 
	Base(nullptr),
        buffer_(file, pos, buffer_size)
    {
        this->init(&buffer_);
    }
    
    [[nodiscard]] Expected<void> flush() {
        return buffer_.flush();
    }

    [[nodiscard]] Expected<void> fsync() {
        return buffer_.fsync();
    }
};

using bfstream = BufferedFileOStream<char>;


template <typename CharT = char> class FileInputStream;

template <>
class FileInputStream<char>: public std::basic_istream<char> {
    using Base = std::basic_istream<char>;

    std::unique_ptr<std::basic_streambuf<char>> buf_;
    BinaryInputStream istream_;
public:
    FileInputStream(File file):
        Base(std::make_unique<BinaryIStreamBuf<char>>(file.istream().ptr().get()).release()),
        buf_(Base::rdbuf()),
        istream_(file.istream())
    {}

    FileInputStream(FileInputStream&&) = delete;
    FileInputStream(const FileInputStream&) = delete;
};

template <typename CharT = char> class FileOutputStream;

template <>
class FileOutputStream<char>: public std::basic_ostream<char> {
    using Base = std::basic_ostream<char>;

    std::unique_ptr<std::basic_streambuf<char>> buf_;
    BinaryOutputStream ostream_;
public:
    FileOutputStream(File file):
        Base(std::make_unique<BinaryOStreamBuf<char>>(file.ostream().ptr().get()).release()),
        buf_(Base::rdbuf()),
        ostream_(file.ostream())
    {}

    FileOutputStream(FileOutputStream&&) = delete;
    FileOutputStream(const FileOutputStream&) = delete;
};

}}
