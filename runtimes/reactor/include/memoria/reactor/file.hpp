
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

#include <memoria/core/config.hpp>

#include "linux/linux_file.hpp"

#include <memoria/core/tools/pimpl_base.hpp>
#include <memoria/core/tools/iostreams.hpp>

#include <filesystem>

namespace memoria {
namespace reactor {

class BufferedFileImpl;
class DMAFileImpl;

// Files of the calling thread's reactor. A failed system call is an error,
// ErrorCode::IO with the system's message and the file's path.
class File: public PimplBase<BufferedFileImpl> {
    using Base = PimplBase<BufferedFileImpl>;
public:
    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(File)

    [[nodiscard]] Expected<void> close();
    bool is_closed() const;

    [[nodiscard]] Expected<uint64_t> size();

    [[nodiscard]] Expected<uint64_t> fpos();
    [[nodiscard]] Expected<uint64_t> seek(uint64_t pos);

    [[nodiscard]] Expected<size_t> read(uint8_t* buffer, size_t size);
    [[nodiscard]] Expected<size_t> write(const uint8_t* buffer, size_t size);

    [[nodiscard]] Expected<size_t> read(uint8_t* buffer, uint64_t offset, size_t size);
    [[nodiscard]] Expected<size_t> write(const uint8_t* buffer, uint64_t offset, size_t size);

    [[nodiscard]] Expected<void> fsync();
    [[nodiscard]] Expected<void> fdsync();

    BinaryInputStream istream();
    BinaryOutputStream ostream();

    const std::filesystem::path& path();
};


[[nodiscard]] Expected<File> open_buffered_file(std::filesystem::path file_path, FileFlags flags, FileMode mode = FileMode::IDEFLT);


class DMAFile: public PimplBase<DMAFileImpl> {
    using Base = PimplBase<DMAFileImpl>;
public:
    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(DMAFile)

    [[nodiscard]] Expected<void> close();
    bool is_closed() const;

    uint64_t alignment();
    [[nodiscard]] Expected<uint64_t> size();

    [[nodiscard]] Expected<size_t> read(uint8_t* buffer, uint64_t offset, size_t size);
    [[nodiscard]] Expected<size_t> write(const uint8_t* buffer, uint64_t offset, size_t size);

    // Submits the batch and waits for it; returns the number of blocks
    // processed. A block's own failure is in its status (check_status()).
    [[nodiscard]] Expected<size_t> process_batch(IOBatchBase& batch);

    const std::filesystem::path& path();
};


[[nodiscard]] Expected<DMAFile> open_dma_file(std::filesystem::path file_path, FileFlags flags, FileMode mode = FileMode::IDEFLT);




}}

