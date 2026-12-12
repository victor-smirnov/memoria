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

// A memory store's image file sealed with a CRC-32C trailer, verified before
// it is parsed (docs/memory-store-image.md).

#include <memoria/core/error.hpp>

#include <algorithm>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace memoria::store::memory_cow {

inline constexpr char ImageTrailerMagic[8] = {'M', 'M', 'A', 'I', 'M', 'G', 'C', '1'};
inline constexpr size_t ImageTrailerSize = 24;
// Byte 7 of the signature: 0 (1, big-endian, never written) and 2, sealed, are
// images of before the Merkle tree (docs/merkle-design.md 2.6), not read; 3 is
// an image with sealed blocks as do_store() writes it, 4 the same file sealed.
inline constexpr uint8_t ImageMerkle = 3;
inline constexpr uint8_t ImageSealed = 4;

namespace detail_image {

inline const std::array<uint32_t, 256>& crc32c_table() noexcept
{
    static const std::array<uint32_t, 256> t = [] {
        std::array<uint32_t, 256> r{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            r[i] = c;
        }
        return r;
    }();
    return t;
}

#if defined(__x86_64__)
__attribute__((target("sse4.2"))) inline uint32_t crc32c_hw(uint32_t crc, const uint8_t* p, size_t n) noexcept
{
    uint64_t c = crc;
    while (n >= 8) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        c = __builtin_ia32_crc32di(c, v);
        p += 8;
        n -= 8;
    }
    uint32_t c32 = uint32_t(c);
    while (n--) c32 = __builtin_ia32_crc32qi(c32, *p++);
    return c32;
}
#endif

}

// CRC-32C (Castagnoli) of n bytes, continuing `crc` (0 to start).
inline uint32_t crc32c(uint32_t crc, const void* data, size_t n) noexcept
{
    const auto* p = static_cast<const uint8_t*>(data);
    crc = ~crc;
#if defined(__x86_64__)
    static const bool hw = __builtin_cpu_supports("sse4.2");
    if (hw) return ~detail_image::crc32c_hw(crc, p, n);
#endif
    const auto& t = detail_image::crc32c_table();
    while (n--) crc = t[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

namespace detail_image {

struct Fd {
    int fd{-1};
    ~Fd() { if (fd >= 0) ::close(fd); }
};

inline Unexpected io_error(const char* path, const char* what)
{
    return make_error(ErrorCode::IO, "{}: {}: {}", path, what, std::strerror(errno));
}

inline Unexpected damaged(const char* path, const char* why)
{
    return make_error(ErrorCode::CORRUPT_DATA, "{} is damaged: {}", path, why);
}

// The CRC of the file's first n bytes.
inline Expected<uint32_t> crc_of(int fd, const char* path, uint64_t n)
{
    std::string buf(1 << 20, '\0');
    uint32_t crc = 0;
    uint64_t at = 0;
    while (at < n) {
        const size_t want = size_t(std::min<uint64_t>(buf.size(), n - at));
        const ssize_t r = ::pread(fd, buf.data(), want, off_t(at));
        if (r < 0) {
            if (errno == EINTR) continue;
            return io_error(path, "can't read");
        }
        if (r == 0) return damaged(path, "shorter than its image");
        crc = crc32c(crc, buf.data(), size_t(r));
        at += uint64_t(r);
    }
    return crc;
}

}

// Seals an image file do_store() wrote: byte 7 of its signature set to 4, the
// trailer (magic, the image's length, its CRC-32C) appended.
inline Expected<void> seal_image_file(const char* path)
{
    detail_image::Fd f{::open(path, O_RDWR | O_CLOEXEC)};
    if (f.fd < 0) return detail_image::io_error(path, "can't open to seal");
    struct stat st{};
    if (::fstat(f.fd, &st) != 0) return detail_image::io_error(path, "can't stat");
    const uint64_t n = uint64_t(st.st_size);
    if (n < 16) return detail_image::damaged(path, "no signature");
    const uint8_t sealed = ImageSealed;
    if (::pwrite(f.fd, &sealed, 1, 7) != 1) return detail_image::io_error(path, "can't write");
    LOGOS_TRY(const uint32_t crc, detail_image::crc_of(f.fd, path, n));
    uint8_t t[ImageTrailerSize] = {};
    std::memcpy(t, ImageTrailerMagic, 8);
    for (int i = 0; i < 8; i++) t[8 + i] = uint8_t(n >> (8 * i));
    for (int i = 0; i < 4; i++) t[16 + i] = uint8_t(crc >> (8 * i));
    if (::pwrite(f.fd, t, sizeof t, off_t(n)) != ssize_t(sizeof t)) return detail_image::io_error(path, "can't write");
    if (::close(f.fd) != 0) {
        f.fd = -1;
        return detail_image::io_error(path, "can't write");
    }
    f.fd = -1;
    return {};
}

// Verifies a sealed image file before it is parsed; an unsealed one (byte 7
// of its signature 3, saved to a stream) passes unverified: its blocks are
// checked when loaded (S3, E1).
inline Expected<void> verify_image_file(const char* path)
{
    detail_image::Fd f{::open(path, O_RDONLY | O_CLOEXEC)};
    if (f.fd < 0) return detail_image::io_error(path, "can't open");
    struct stat st{};
    if (::fstat(f.fd, &st) != 0) return detail_image::io_error(path, "can't stat");
    const uint64_t size = uint64_t(st.st_size);
    uint8_t sig[16];
    if (size < 16 || ::pread(f.fd, sig, 16, 0) != 16) return detail_image::damaged(path, "no signature");
    if (sig[7] != ImageSealed) {
        // An unsealed file has no trailer: one that has a whole trailer was
        // sealed and its format byte changed (M-R9: the checksum was
        // skipped, and the stream loader ignores the trailer).
        uint8_t t[ImageTrailerSize];
        if (size >= 16 + ImageTrailerSize &&
            ::pread(f.fd, t, sizeof t, off_t(size - ImageTrailerSize)) == ssize_t(sizeof t) &&
            std::memcmp(t, ImageTrailerMagic, 8) == 0)
        {
            uint64_t n = 0;
            for (int i = 0; i < 8; i++) n |= uint64_t(t[8 + i]) << (8 * i);
            if (n == size - ImageTrailerSize) {
                return detail_image::damaged(path, "it has a checksum trailer, but its format byte says unsealed");
            }
        }
        return {};
    }
    if (size < 16 + ImageTrailerSize) return detail_image::damaged(path, "cut short (no trailer)");
    uint8_t t[ImageTrailerSize];
    if (::pread(f.fd, t, sizeof t, off_t(size - ImageTrailerSize)) != ssize_t(sizeof t)) {
        return detail_image::io_error(path, "can't read");
    }
    if (std::memcmp(t, ImageTrailerMagic, 8) != 0) return detail_image::damaged(path, "cut short or grown (no trailer)");
    uint64_t n = 0;
    for (int i = 0; i < 8; i++) n |= uint64_t(t[8 + i]) << (8 * i);
    if (n != size - ImageTrailerSize) return detail_image::damaged(path, "its length differs from its trailer's");
    uint32_t want = 0;
    for (int i = 0; i < 4; i++) want |= uint32_t(t[16 + i]) << (8 * i);
    if (t[20] | t[21] | t[22] | t[23]) return detail_image::damaged(path, "its trailer is damaged");
    LOGOS_TRY(const uint32_t crc, detail_image::crc_of(f.fd, path, n));
    if (crc != want) return detail_image::damaged(path, "its checksum does not match");
    return {};
}

}
