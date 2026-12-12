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


#include <memoria/reactor/linux/linux_file.hpp>
#include <memoria/reactor/linux/linux_io_poller.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/file_streams.hpp>

#include <memoria/reactor/message/fiber_io_message.hpp>

#include <memoria/core/memory/ptr_cast.hpp>
#include <memoria/core/tools/bzero_struct.hpp>

#include <filesystem>

#include "linux_file_impl.hpp"


#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <string.h>
#include <stdint.h>
#include <tuple>
#include <memory>


namespace memoria {
namespace reactor {

namespace {

// A system call's result and its errno, from the reactor's thread pool.
struct SysResult {
    int64_t value;
    int err;
};

template <typename Fn>
SysResult in_thread_pool(Fn&& fn)
{
    return engine().run_in_thread_pool([&]{
        int64_t value = fn();
        return SysResult{value, value < 0 ? errno : 0};
    });
}

}


Expected<void> FileImplBase::close()
{
    if (fd_ < 0) {
        return {};
    }

    if (::close(std::exchange(fd_, -1)) < 0) {
        int err = errno;
        return make_io_error(err, "can't close file {}", path_.string());
    }
    return {};
}

Expected<uint64_t> FileImplBase::size()
{
    std::error_code ec;
    uint64_t size = std::filesystem::file_size(path_, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "can't get the size of file {}: {}", path_.string(), ec.message());
    }
    return size;
}


Expected<LocalSharedPtr<BufferedFileImpl>> BufferedFileImpl::open(std::filesystem::path file_path, FileFlags flags, FileMode mode)
{
    SysResult res = in_thread_pool([&]{
        return ::open(file_path.c_str(), (int)flags, (mode_t)mode);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't open file {}", file_path.string());
    }

    return MakeLocalShared<BufferedFileImpl>(std::move(file_path), static_cast<int>(res.value));
}

Expected<uint64_t> BufferedFileImpl::seek(uint64_t position)
{
    SysResult res = in_thread_pool([&]{
        return lseek64(fd_, position, SEEK_SET);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't seek to {} in file {}", position, path_.string());
    }
    return static_cast<uint64_t>(res.value);
}


Expected<uint64_t> BufferedFileImpl::fpos()
{
    SysResult res = in_thread_pool([&]{
        return lseek64(fd_, 0, SEEK_CUR);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't get the position in file {}", path_.string());
    }
    return static_cast<uint64_t>(res.value);
}


Expected<size_t> BufferedFileImpl::read(uint8_t* buffer, uint64_t offset, size_t size)
{
    // Moves the file position, as a seek and a read do. The data are read
    // by pread(): a seek then a read in the pool raced with another fiber's
    // seek (M-R5: the wrong block was read). The position after concurrent
    // calls is one of theirs.
    SysResult res = in_thread_pool([&]() -> int64_t {
        ssize_t r = ::pread64(fd_, buffer, size, static_cast<off64_t>(offset));
        if (r >= 0 && lseek64(fd_, static_cast<off64_t>(offset) + r, SEEK_SET) < 0) {
            return -1;
        }
        return r;
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't read {} bytes at {} from file {}", size, offset, path_.string());
    }
    return static_cast<size_t>(res.value);
}


Expected<size_t> BufferedFileImpl::read(uint8_t* buffer, size_t size)
{
    SysResult res = in_thread_pool([&]{
        return ::read(fd_, buffer, size);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't read {} bytes from file {}", size, path_.string());
    }
    return static_cast<size_t>(res.value);
}


Expected<size_t> BufferedFileImpl::write(const uint8_t* buffer, uint64_t offset, size_t size)
{
    // Moves the file position, as a seek and a write do; pwrite(), as
    // read() above.
    SysResult res = in_thread_pool([&]() -> int64_t {
        ssize_t r = ::pwrite64(fd_, buffer, size, static_cast<off64_t>(offset));
        if (r >= 0 && lseek64(fd_, static_cast<off64_t>(offset) + r, SEEK_SET) < 0) {
            return -1;
        }
        return r;
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't write {} bytes at {} to file {}", size, offset, path_.string());
    }
    return static_cast<size_t>(res.value);
}

Expected<size_t> BufferedFileImpl::write(const uint8_t* buffer, size_t size)
{
    SysResult res = in_thread_pool([&]{
        return ::write(fd_, buffer, size);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't write {} bytes to file {}", size, path_.string());
    }
    return static_cast<size_t>(res.value);
}


Expected<void> BufferedFileImpl::fsync()
{
    SysResult res = in_thread_pool([&]{
        return ::fsync(fd_);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't fsync file {}", path_.string());
    }
    return {};
}

Expected<void> BufferedFileImpl::fdsync()
{
    SysResult res = in_thread_pool([&]{
        return ::fdatasync(fd_);
    });

    if (res.value < 0) {
        return make_io_error(res.err, "can't fdatasync file {}", path_.string());
    }
    return {};
}

Expected<File> open_buffered_file(std::filesystem::path file_path, FileFlags flags, FileMode mode)
{
    LOGOS_TRY(auto impl, BufferedFileImpl::open(std::move(file_path), flags, mode));
    return File(std::move(impl));
}

}}
