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

#include <memoria/reactor/reactor.hpp>

#include <filesystem>

#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>

namespace memoria {
namespace reactor {

class FileImplBase {
protected:
    std::filesystem::path path_;
    int fd_{-1};
public:
    FileImplBase(std::filesystem::path file_path, int fd) noexcept:
        path_(std::move(file_path)), fd_(fd)
    {}

    // Closes the fd if close() did not.
    virtual ~FileImplBase() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    const std::filesystem::path& path() const {return path_;}

    bool is_closed() const {return fd_ < 0;}

    [[nodiscard]] Expected<void> close();
    [[nodiscard]] Expected<uint64_t> size();
};



// The files are made by a static open() (the create() form of
// docs/error-model.md): the fallible open(2) first, then a constructor that
// takes the fd and can't fail.
class BufferedFileImpl: public FileImplBase, public IBinaryIOStream, public EnableSharedFromThis<BufferedFileImpl> {
public:
    BufferedFileImpl(std::filesystem::path file_path, int fd) noexcept:
        FileImplBase(std::move(file_path), fd)
    {}

    [[nodiscard]] static Expected<LocalSharedPtr<BufferedFileImpl>> open(std::filesystem::path file_path, FileFlags flags, FileMode mode);

    [[nodiscard]] virtual Expected<void> close() {return FileImplBase::close();}

    virtual bool is_closed() const {return FileImplBase::is_closed();}

    [[nodiscard]] virtual Expected<uint64_t> seek(uint64_t position);
    [[nodiscard]] virtual Expected<uint64_t> fpos();

    [[nodiscard]] virtual Expected<size_t> read(uint8_t* buffer, size_t size);
    [[nodiscard]] virtual Expected<size_t> write(const uint8_t* buffer, size_t size);

    [[nodiscard]] virtual Expected<size_t> read(uint8_t* buffer, uint64_t offset, size_t size);
    [[nodiscard]] virtual Expected<size_t> write(const uint8_t* buffer, uint64_t offset, size_t size);

    [[nodiscard]] virtual Expected<void> fsync();

    [[nodiscard]] virtual Expected<void> fdsync();

    [[nodiscard]] virtual Expected<void> flush() {return {};}

    virtual BinaryInputStream istream()
    {
        return BinaryInputStream(StaticPointerCast<IBinaryInputStream>(shared_from_this()));
    }

    virtual BinaryOutputStream ostream()
    {
        return BinaryOutputStream(StaticPointerCast<IBinaryOutputStream>(shared_from_this()));
    }
};




class DMAFileImpl: public FileImplBase, public EnableSharedFromThis<DMAFileImpl> {
public:
    DMAFileImpl(std::filesystem::path file_path, int fd) noexcept:
        FileImplBase(std::move(file_path), fd)
    {}

    [[nodiscard]] static Expected<LocalSharedPtr<DMAFileImpl>> open(std::filesystem::path file_path, FileFlags flags, FileMode mode);

    virtual uint64_t alignment() {return 512;}

    [[nodiscard]] virtual Expected<size_t> read(uint8_t* buffer, uint64_t offset, size_t size);

    [[nodiscard]] virtual Expected<size_t> write(const uint8_t* buffer, uint64_t offset, size_t size);

    [[nodiscard]] virtual Expected<size_t> process_batch(IOBatchBase& batch);


private:
    [[nodiscard]] Expected<size_t> process_single_io(uint8_t* buffer, uint64_t offset, uint64_t size, int command, const char* opname);
};




}}
