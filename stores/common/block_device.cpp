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

#include <memoria/store/device/block_device.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <climits>
#include <unistd.h>

namespace memoria::store {

namespace {

void check_aligned(const BlockDevice& dev, uint64_t pos, size_t size, const void* buffer, const char* op)
{
    const size_t a = dev.alignment();
    if (pos % a || size % a || reinterpret_cast<uintptr_t>(buffer) % a) {
        panic("{} {}: position {}, size {} and buffer {} must be multiples of {}",
              dev.describe(), op, pos, size, buffer, a);
    }
}

Expected<void> check_bounds(const BlockDevice& dev, uint64_t pos, size_t size, const char* op)
{
    if (pos > dev.size() || size > dev.size() - pos) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} {}: [{}, {}) is past the device's size {}",
                          dev.describe(), op, pos, pos + size, dev.size());
    }
    return {};
}

template <typename Seg>
size_t check_segments(const BlockDevice& dev, uint64_t pos, std::span<const Seg> segments, const char* op)
{
    size_t total = 0;
    for (const auto& seg: segments) {
        check_aligned(dev, pos + total, seg.size(), seg.data(), op);
        total += seg.size();
    }
    return total;
}

}

// ---------------------------------------------------------------- BlockDevice

Expected<void> BlockDevice::discard(uint64_t, uint64_t)
{
    return {};
}

Expected<void> BlockDevice::readv(uint64_t pos, std::span<const std::span<uint8_t>> segments)
{
    for (const auto& seg: segments) {
        LOGOS_TRY_VOID(read(pos, seg));
        pos += seg.size();
    }
    return {};
}

Expected<void> BlockDevice::writev(uint64_t pos, std::span<const std::span<const uint8_t>> segments, bool fua)
{
    for (const auto& seg: segments) {
        LOGOS_TRY_VOID(write(pos, seg));
        pos += seg.size();
    }
    if (fua) {
        return barrier();
    }
    return {};
}

// ---------------------------------------------------------------- AlignedBuffer

AlignedBuffer::AlignedBuffer(size_t size, size_t alignment):
    size_(size)
{
    if (size) {
        const size_t rounded = (size + alignment - 1) / alignment * alignment;
        data_ = static_cast<uint8_t*>(std::aligned_alloc(alignment, rounded));
        if (!data_) {
            panic("out of memory: an aligned buffer of {} bytes", rounded);
        }
        std::memset(data_, 0, rounded);
    }
}

AlignedBuffer::AlignedBuffer(size_t size, Uninitialized, size_t alignment):
    size_(size)
{
    if (size) {
        const size_t rounded = (size + alignment - 1) / alignment * alignment;
        data_ = static_cast<uint8_t*>(std::aligned_alloc(alignment, rounded));
        if (!data_) {
            panic("out of memory: an aligned buffer of {} bytes", rounded);
        }
    }
}

Expected<AlignedBuffer> AlignedBuffer::try_allocate(size_t size, size_t alignment)
{
    AlignedBuffer buffer;
    if (size) {
        const size_t rounded = (size + alignment - 1) / alignment * alignment;
        buffer.data_ = static_cast<uint8_t*>(std::aligned_alloc(alignment, rounded));
        if (!buffer.data_) {
            return make_error(ErrorCode::OUT_OF_SPACE, "out of memory: an aligned buffer of {} bytes", rounded);
        }
        buffer.size_ = size;
    }
    return std::move(buffer);
}

AlignedBuffer::AlignedBuffer(AlignedBuffer&& other) noexcept:
    data_(std::exchange(other.data_, nullptr)),
    size_(std::exchange(other.size_, 0))
{}

AlignedBuffer& AlignedBuffer::operator=(AlignedBuffer&& other) noexcept
{
    if (this != &other) {
        std::free(data_);
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

AlignedBuffer::~AlignedBuffer() noexcept {
    std::free(data_);
}

// ---------------------------------------------------------------- RamDevice

RamDevice::RamDevice(uint64_t size):
    own_(size), region_(own_.span()), size_(size)
{
    if (size % DEVICE_ALIGNMENT) {
        panic("ram device: size {} must be a multiple of {}", size, DEVICE_ALIGNMENT);
    }
}

RamDevice::RamDevice(std::span<uint8_t> region):
    RamDevice(region, region.size())
{}

RamDevice::RamDevice(std::span<uint8_t> region, uint64_t size):
    region_(region), size_(size), borrowed_(true)
{
    // The region's address may be anything: its bytes are copied.
    if (region.size() % DEVICE_ALIGNMENT || size % DEVICE_ALIGNMENT || size > region.size()) {
        panic("ram device: a region of {} bytes, size {}: both must be multiples of {}, the size within the region",
              region.size(), size, DEVICE_ALIGNMENT);
    }
}

Expected<void> RamDevice::read(uint64_t pos, std::span<uint8_t> out)
{
    check_aligned(*this, pos, out.size(), out.data(), "read");
    LOGOS_TRY_VOID(check_bounds(*this, pos, out.size(), "read"));
    std::memcpy(out.data(), region_.data() + pos, out.size());
    return {};
}

Expected<void> RamDevice::write(uint64_t pos, std::span<const uint8_t> in)
{
    check_aligned(*this, pos, in.size(), in.data(), "write");
    LOGOS_TRY_VOID(check_bounds(*this, pos, in.size(), "write"));
    std::memcpy(region_.data() + pos, in.data(), in.size());
    return {};
}

Expected<void> RamDevice::discard(uint64_t pos, uint64_t length)
{
    check_aligned(*this, pos, length, nullptr, "discard");
    LOGOS_TRY_VOID(check_bounds(*this, pos, length, "discard"));
    std::memset(region_.data() + pos, DISCARDED_BYTE, length);
    return {};
}

Expected<void> RamDevice::grow(uint64_t new_size)
{
    if (new_size % DEVICE_ALIGNMENT) {
        panic("ram device: size {} must be a multiple of {}", new_size, DEVICE_ALIGNMENT);
    }
    if (new_size <= size_) {
        return {};
    }
    if (borrowed_) {
        if (new_size > region_.size()) {
            return make_error(ErrorCode::OUT_OF_SPACE, "ram device: a caller's region of {} bytes cannot grow to {}",
                              region_.size(), new_size);
        }
    }
    else if (new_size > own_.size()) {
        auto next = AlignedBuffer::try_allocate(std::max<uint64_t>(new_size, own_.size() * 2));
        if (!next && new_size < own_.size() * 2) {
            next = AlignedBuffer::try_allocate(new_size);
        }
        if (!next) {
            return make_error(ErrorCode::OUT_OF_SPACE, "ram device: can't grow from {} to {} bytes: {}",
                              size_, new_size, std::string(next.error().message()));
        }
        std::memcpy(next->data(), own_.data(), size_);
        own_ = std::move(*next);
        region_ = own_.span();
    }
    std::memset(region_.data() + size_, 0, new_size - size_);
    size_ = new_size;
    return {};
}

// ---------------------------------------------------------------- FileDevice

FileDevice::FileDevice(std::filesystem::path path, int fd, uint64_t size, bool direct, bool read_only) noexcept:
    path_(std::move(path)), fd_(fd), size_(size), direct_(direct), read_only_(read_only)
{}

FileDevice::~FileDevice() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

bool is_block_device_path(const std::filesystem::path& path) noexcept
{
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISBLK(st.st_mode);
}

namespace {

// A file system's signature at the start of a partition (the ones a test
// machine has): what `create` refuses to overwrite.
const char* file_system_signature(int fd)
{
    constexpr size_t Bytes = 68 << 10;
    AlignedBuffer buf(Bytes);
    // What can't be read can't be told empty (L9 fails closed): a short
    // partition is read as far as it goes, an error is "unreadable".
    ssize_t n = ::pread(fd, buf.data(), Bytes, 0);
    if (n < 0) {
        return "unreadable (its first bytes could not be read)";
    }
    const uint8_t* b = buf.data();
    if (b[0x438] == 0x53 && b[0x439] == 0xEF) return "ext2/3/4";
    if (std::memcmp(b, "XFSB", 4) == 0) return "XFS";
    if (std::memcmp(b + 0x10040, "_BHRfS_M", 8) == 0) return "Btrfs";
    if (std::memcmp(b, "LUKS\xba\xbe", 6) == 0) return "LUKS";
    if (std::memcmp(b + 4086, "SWAPSPACE2", 10) == 0) return "swap";
    if (std::memcmp(b + 3, "NTFS    ", 8) == 0) return "NTFS";
    if (std::memcmp(b + 82, "FAT32   ", 8) == 0) return "FAT32";
    return nullptr;
}

Expected<void> discard_partition(int fd, const std::filesystem::path& path, uint64_t pos, uint64_t length)
{
    uint64_t range[2] = {pos, length};
    if (::ioctl(fd, BLKDISCARD, range) != 0) {
        int err = errno;
        if (err == EOPNOTSUPP || err == ENOTTY) {
            return {};
        }
        return make_io_error(err, "partition:{}: can't discard {} bytes at {}", path.string(), length, pos);
    }
    return {};
}

}

Expected<std::unique_ptr<FileDevice>> FileDevice::open(const std::filesystem::path& path, const FileDeviceOptions& options)
{
    if (options.initial_size % DEVICE_ALIGNMENT) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "file device {}: initial size {} is not a multiple of {}",
                          path.string(), options.initial_size, DEVICE_ALIGNMENT);
    }
    if (options.create && options.read_only) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "file device {}: cannot create a file read-only", path.string());
    }

    if (is_block_device_path(path)) {
        return open_partition(path, options);
    }

    int flags = (options.read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC;
    if (options.create) {
        flags |= O_CREAT | O_TRUNC;
    }

    bool direct = false;
    int fd = -1;
    if (options.direct) {
        fd = ::open(path.c_str(), flags | O_DIRECT, 0644);
        direct = fd >= 0;
        // EINVAL: the file system does not take O_DIRECT (tmpfs); buffered then.
        if (fd < 0 && errno != EINVAL) {
            int err = errno;
            return make_io_error(err, "file device {}: can't open", path.string());
        }
    }
    if (fd < 0) {
        fd = ::open(path.c_str(), flags, 0644);
        if (fd < 0) {
            int err = errno;
            return make_io_error(err, "file device {}: can't open", path.string());
        }
    }

    std::unique_ptr<FileDevice> dev(new FileDevice(path, fd, 0, direct, options.read_only));
    const char* fua_env = std::getenv("MEMORIA_DEVICE_FUA");
    dev->no_sync_ = options.no_sync;
    dev->native_fua_ = !options.no_sync && (options.native_fua || (fua_env && std::string_view(fua_env) == "native"));

    if (options.create) {
        LOGOS_TRY_VOID(dev->grow(options.initial_size));
    }
    if (options.create && !options.no_sync) {
        // The new file's name survives a crash after the first barrier.
        auto dir = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
        int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd < 0) {
            int err = errno;
            return make_io_error(err, "file device {}: can't open its directory", path.string());
        }
        int res = ::fsync(dfd);
        int err = errno;
        ::close(dfd);
        if (res != 0) {
            return make_io_error(err, "file device {}: can't sync its directory", path.string());
        }
    }
    else {
        struct stat st;
        if (::fstat(fd, &st) != 0) {
            int err = errno;
            return make_io_error(err, "file device {}: can't stat", path.string());
        }
        if (st.st_size % DEVICE_ALIGNMENT) {
            return make_error(ErrorCode::CORRUPT_DATA, "file device {}: its size {} is not a multiple of {}",
                              path.string(), st.st_size, DEVICE_ALIGNMENT);
        }
        dev->size_ = static_cast<uint64_t>(st.st_size);
    }
    return std::move(dev);
}

Expected<std::unique_ptr<FileDevice>> FileDevice::open_partition(const std::filesystem::path& path,
                                                                 const FileDeviceOptions& options)
{
    // O_EXCL on a block device: the kernel refuses it while the partition is
    // mounted or another O_EXCL holder has it. An inspector shares it.
    const int flags = (options.read_only ? O_RDONLY : (O_RDWR | O_EXCL)) | O_CLOEXEC | O_DIRECT;
    int fd = ::open(path.c_str(), flags);
    if (fd < 0) {
        int err = errno;
        if (err == EBUSY) {
            return make_error(ErrorCode::IO, "partition:{}: busy: mounted, or open by another writer", path.string());
        }
        return make_io_error(err, "partition:{}: can't open", path.string());
    }
    uint64_t size = 0;
    int logical = 0;
    if (::ioctl(fd, BLKGETSIZE64, &size) != 0 || ::ioctl(fd, BLKSSZGET, &logical) != 0) {
        int err = errno;
        ::close(fd);
        return make_io_error(err, "partition:{}: can't get its size", path.string());
    }
    if (logical <= 0 || DEVICE_ALIGNMENT % static_cast<size_t>(logical) != 0) {
        ::close(fd);
        return make_error(ErrorCode::UNSUPPORTED, "partition:{}: its logical block of {} bytes does not divide {}",
                          path.string(), logical, DEVICE_ALIGNMENT);
    }
    size -= size % DEVICE_ALIGNMENT;

    std::unique_ptr<FileDevice> dev(new FileDevice(path, fd, size, true, options.read_only));
    dev->block_ = true;
    dev->capacity_ = size;
    const char* fua_env = std::getenv("MEMORIA_DEVICE_FUA");
    dev->native_fua_ = options.native_fua || (fua_env && std::string_view(fua_env) == "native");

    if (options.create) {
        if (options.initial_size > size) {
            return make_error(ErrorCode::OUT_OF_SPACE, "partition:{}: {} bytes do not hold a store of {}",
                              path.string(), size, options.initial_size);
        }
        if (!options.overwrite) {
            if (const char* fs = file_system_signature(fd)) {
                return make_error(ErrorCode::INVALID_ARGUMENT,
                                  "partition:{} holds a {} file system; a store is created over it only with "
                                  "FileDeviceOptions::overwrite", path.string(), fs);
            }
        }
        // HS6: an old store's header slots are zeroed, durable, before the
        // discard: a crash after it finds no store (an old header surviving
        // a discard that took its blocks opened them as garbage).
        {
            AlignedBuffer zeros(2 * DEVICE_ALIGNMENT);
            std::memset(zeros.data(), 0, zeros.size());
            LOGOS_TRY_VOID(dev->write(0, zeros.span()));
            LOGOS_TRY_VOID(dev->barrier());
        }
        // A new store holds nothing: the drive is told so, once. The store
        // starts at its initial size and grows within the partition (R1).
        LOGOS_TRY_VOID(discard_partition(fd, path, 0, size));
        if (options.initial_size) {
            dev->size_ = options.initial_size;
        }
    }
    return std::move(dev);
}

Expected<void> FileDevice::read(uint64_t pos, std::span<uint8_t> out)
{
    check_aligned(*this, pos, out.size(), out.data(), "read");
    LOGOS_TRY_VOID(check_bounds(*this, pos, out.size(), "read"));
    size_t done = 0;
    while (done < out.size()) {
        ssize_t n = ::pread(fd_, out.data() + done, out.size() - done, static_cast<off_t>(pos + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return make_io_error(err, "{}: can't read {} bytes at {}", describe(), out.size(), pos);
        }
        if (n == 0) {
            return make_error(ErrorCode::END_OF_FILE, "{}: the file ends at {}, before {}", describe(), pos + done,
                              pos + out.size());
        }
        done += static_cast<size_t>(n);
    }
    return {};
}

Expected<void> FileDevice::write(uint64_t pos, std::span<const uint8_t> in)
{
    check_aligned(*this, pos, in.size(), in.data(), "write");
    if (read_only_) {
        return make_error(ErrorCode::UNSUPPORTED, "{}: opened read-only", describe());
    }
    LOGOS_TRY_VOID(check_bounds(*this, pos, in.size(), "write"));
    size_t done = 0;
    while (done < in.size()) {
        ssize_t n = ::pwrite(fd_, in.data() + done, in.size() - done, static_cast<off_t>(pos + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return make_io_error(err, "{}: can't write {} bytes at {}", describe(), in.size(), pos);
        }
        done += static_cast<size_t>(n);
    }
    return {};
}

DeviceLimits FileDevice::limits() const noexcept
{
    return DeviceLimits{
        .max_bytes = 4 << 20,
        .max_segments = IOV_MAX,
        .native_fua = native_fua_,
        .discard = true,
    };
}

namespace {

// Advances `iov` past `n` transferred bytes; returns the first segment left.
size_t advance_iovecs(std::vector<struct iovec>& iov, size_t first, size_t n) noexcept
{
    while (n > 0 && first < iov.size()) {
        if (n >= iov[first].iov_len) {
            n -= iov[first].iov_len;
            iov[first].iov_len = 0;
            first++;
        }
        else {
            iov[first].iov_base = static_cast<uint8_t*>(iov[first].iov_base) + n;
            iov[first].iov_len -= n;
            n = 0;
        }
    }
    return first;
}

}

Expected<void> FileDevice::readv(uint64_t pos, std::span<const std::span<uint8_t>> segments)
{
    const size_t total = check_segments(*this, pos, segments, "readv");
    LOGOS_TRY_VOID(check_bounds(*this, pos, total, "readv"));
    std::vector<struct iovec> iov(segments.size());
    for (size_t c = 0; c < segments.size(); c++) {
        iov[c] = {segments[c].data(), segments[c].size()};
    }
    size_t done = 0, first = 0;
    while (done < total) {
        const int count = static_cast<int>(std::min<size_t>(iov.size() - first, IOV_MAX));
        ssize_t n = ::preadv(fd_, iov.data() + first, count, static_cast<off_t>(pos + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return make_io_error(err, "{}: can't read {} bytes at {}", describe(), total, pos);
        }
        if (n == 0) {
            return make_error(ErrorCode::END_OF_FILE, "{}: the file ends at {}, before {}", describe(), pos + done,
                              pos + total);
        }
        done += static_cast<size_t>(n);
        first = advance_iovecs(iov, first, static_cast<size_t>(n));
    }
    return {};
}

Expected<void> FileDevice::writev(uint64_t pos, std::span<const std::span<const uint8_t>> segments, bool fua)
{
    const size_t total = check_segments(*this, pos, segments, "writev");
    if (read_only_) {
        return make_error(ErrorCode::UNSUPPORTED, "{}: opened read-only", describe());
    }
    LOGOS_TRY_VOID(check_bounds(*this, pos, total, "writev"));
    std::vector<struct iovec> iov(segments.size());
    for (size_t c = 0; c < segments.size(); c++) {
        iov[c] = {const_cast<uint8_t*>(segments[c].data()), segments[c].size()};
    }
    const int flags = fua && !no_sync_ ? RWF_DSYNC : 0;
    size_t done = 0, first = 0;
    while (done < total) {
        const int count = static_cast<int>(std::min<size_t>(iov.size() - first, IOV_MAX));
        ssize_t n = ::pwritev2(fd_, iov.data() + first, count, static_cast<off_t>(pos + done), flags);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return make_io_error(err, "{}: can't write {} bytes at {}", describe(), total, pos);
        }
        done += static_cast<size_t>(n);
        first = advance_iovecs(iov, first, static_cast<size_t>(n));
    }
    return {};
}

Expected<void> FileDevice::barrier()
{
    if (read_only_ || no_sync_) {
        return {};
    }
    while (::fdatasync(fd_) != 0) {
        if (errno != EINTR) {
            int err = errno;
            return make_io_error(err, "{}: fdatasync failed", describe());
        }
    }
    return {};
}

Expected<bool> FileDevice::check_discard(uint64_t pos, uint64_t length) const
{
    check_aligned(*this, pos, length, nullptr, "discard");
    LOGOS_TRY_VOID(check_bounds(*this, pos, length, "discard"));
    return !read_only_ && length != 0;
}

Expected<void> FileDevice::check_transfer(uint64_t pos, std::span<const uint8_t> segment, bool write) const
{
    const char* op = write ? "write" : "read";
    check_aligned(*this, pos, segment.size(), segment.data(), op);
    if (write && read_only_) {
        return make_error(ErrorCode::UNSUPPORTED, "{}: opened read-only", describe());
    }
    return check_bounds(*this, pos, segment.size(), op);
}

Expected<void> FileDevice::discard(uint64_t pos, uint64_t length)
{
    LOGOS_TRY(bool todo, check_discard(pos, length));
    if (!todo) {
        return {};
    }
    if (block_) {
        return discard_partition(fd_, path_, pos, length);
    }
    // In a file: a hole (zeros when read). A file system without holes keeps
    // the bytes: the hint is lost, nothing else.
    while (::fallocate(fd_, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(pos),
                       static_cast<off_t>(length)) != 0) {
        int err = errno;
        if (err == EINTR) {
            continue;
        }
        if (err == EOPNOTSUPP || err == ENOSYS) {
            return {};
        }
        return make_io_error(err, "{}: can't discard {} bytes at {}", describe(), length, pos);
    }
    return {};
}

Expected<void> FileDevice::grow(uint64_t new_size)
{
    if (new_size % DEVICE_ALIGNMENT) {
        panic("{}: size {} must be a multiple of {}", describe(), new_size, DEVICE_ALIGNMENT);
    }
    if (new_size <= size_) {
        return {};
    }
    if (read_only_) {
        return make_error(ErrorCode::UNSUPPORTED, "{}: opened read-only, cannot grow", describe());
    }
    if (block_) {
        if (new_size > capacity_) {
            return make_error(ErrorCode::OUT_OF_SPACE, "{}: the partition holds {} bytes, not {}", describe(),
                              capacity_, new_size);
        }
        size_ = new_size;
        return {};
    }
    // Interrupted by a signal, or by task work the kernel has for this thread
    // (an io_uring's): asked again, the space allocated so far stays.
    int res;
    do {
        res = ::posix_fallocate(fd_, 0, static_cast<off_t>(new_size));
    } while (res == EINTR);
    if (res == EOPNOTSUPP || res == EINVAL) {
        // A file system without fallocate: the size alone (a sparse file).
        if (::ftruncate(fd_, static_cast<off_t>(new_size)) != 0) {
            int err = errno;
            return make_io_error(err, "{}: can't grow to {}", describe(), new_size);
        }
    }
    else if (res != 0) {
        if (res == ENOSPC) {
            return make_error(ErrorCode::OUT_OF_SPACE, "{}: no space to grow to {} bytes", describe(), new_size);
        }
        return make_io_error(res, "{}: can't grow to {}", describe(), new_size);
    }
    size_ = new_size;
    return {};
}

// ---------------------------------------------------------------- CrashDevice

CrashDevice::CrashDevice(std::span<const uint8_t> image, uint64_t crash_at):
    now_(image.size()), start_(image.begin(), image.end()), grown_to_(image.size()), crash_at_(crash_at)
{
    std::memcpy(const_cast<uint8_t*>(now_.bytes().data()), image.data(), image.size());
}

Expected<void> CrashDevice::step()
{
    if (crashed_) {
        return make_error(ErrorCode::IO, "crash device: crashed at operation {}", crash_at_);
    }
    ++ops_;
    if (crash_at_ && ops_ == crash_at_) {
        crashed_ = true;
        return make_error(ErrorCode::IO, "crash device: crashed at operation {}", crash_at_);
    }
    return {};
}

Expected<void> CrashDevice::read(uint64_t pos, std::span<uint8_t> out)
{
    if (crashed_) {
        return make_error(ErrorCode::IO, "crash device: crashed at operation {}", crash_at_);
    }
    return now_.read(pos, out);
}

Expected<void> CrashDevice::write(uint64_t pos, std::span<const uint8_t> in)
{
    check_aligned(*this, pos, in.size(), in.data(), "write");
    LOGOS_TRY_VOID(check_bounds(*this, pos, in.size(), "write"));
    if (crashed_) {
        // After the crash nothing reaches the device.
        return step();
    }
    auto s = step();
    log_.push_back(Write{pos, std::vector<uint8_t>(in.begin(), in.end())});
    if (!s) {
        torn_write_ = true;
        return s;
    }
    return now_.write(pos, in);
}

Expected<void> CrashDevice::barrier()
{
    LOGOS_TRY_VOID(step());
    barriered_ = log_.size();
    return {};
}

Expected<void> CrashDevice::discard(uint64_t pos, uint64_t length)
{
    check_aligned(*this, pos, length, nullptr, "discard");
    LOGOS_TRY_VOID(check_bounds(*this, pos, length, "discard"));
    LOGOS_TRY_VOID(step());
    log_.push_back(Write{pos, {}, length});
    return now_.discard(pos, length);
}

Expected<void> CrashDevice::grow(uint64_t new_size)
{
    // Growing is ordered like a write and made durable by the next barrier;
    // a crash keeps the larger size either way (the file system's metadata
    // order is not modelled).
    LOGOS_TRY_VOID(step());
    LOGOS_TRY_VOID(now_.grow(new_size));
    grown_to_ = std::max(grown_to_, new_size);
    return {};
}

std::vector<uint8_t> CrashDevice::survivor(Mode mode) const
{
    std::vector<uint8_t> out(start_);
    out.resize(grown_to_, 0);
    size_t whole = mode == Mode::lose ? barriered_ : (torn_write_ ? log_.size() - 1 : log_.size());
    for (size_t c = 0; c < log_.size(); c++) {
        if (log_[c].discarded) {
            std::memset(out.data() + log_[c].pos, DISCARDED_BYTE, log_[c].discarded);
        }
        else if (c < whole) {
            std::memcpy(out.data() + log_[c].pos, log_[c].bytes.data(), log_[c].bytes.size());
        }
    }
    if (mode == Mode::kill && torn_write_) {
        const Write& w = log_.back();
        size_t sectors = w.bytes.size() / 512;
        std::memcpy(out.data() + w.pos, w.bytes.data(), sectors / 2 * 512);
    }
    return out;
}

}
