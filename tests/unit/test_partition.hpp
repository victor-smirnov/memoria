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

// The raw partition the tests may overwrite (docs/raw-device-design.md, R4):
// MEMORIA_TEST_PARTITION, set by ctest from the CMake cache variable of that
// name when the partition exists. A test that needs it skips without it, and
// holds a PartitionLease while it uses it: the tests of one partition, of
// any build directory, run one at a time.

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <cerrno>
#include <cstdlib>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace memoria::tests {

// The partition's path; empty when there is none.
inline std::string test_partition()
{
    const char* p = std::getenv("MEMORIA_TEST_PARTITION");
    return p ? std::string(p) : std::string();
}

class PartitionLease {
public:
    PartitionLease()
    {
        // A fixed path, not TMPDIR: every build's tests share the partition,
        // whoever runs them. The file is made with its maker's umask, so
        // another user may only read it; flock() takes any open descriptor,
        // a read-only one too.
        fd_ = ::open(kLockPath, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (fd_ < 0 && errno == EACCES) {
            fd_ = ::open(kLockPath, O_RDONLY | O_CLOEXEC);
        }
        REQUIRE(fd_ >= 0);
        while (::flock(fd_, LOCK_EX) != 0) {}
    }
    ~PartitionLease() noexcept
    {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
    PartitionLease(const PartitionLease&) = delete("a lease is held by one scope");
    PartitionLease& operator=(const PartitionLease&) = delete("a lease is held by one scope");

private:
    static constexpr const char* kLockPath = "/dev/shm/memoria-test-partition.lock";

    int fd_{-1};
};

}

// The partition, or SKIP the test case.
#define MEMORIA_REQUIRE_TEST_PARTITION(var)                                                 \
    const std::string var = ::memoria::tests::test_partition();                             \
    if (var.empty()) {                                                                      \
        SKIP("no test partition (MEMORIA_TEST_PARTITION, docs/raw-device-design.md, R4)");  \
    }                                                                                       \
    ::memoria::tests::PartitionLease var##_lease
