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

// The store-wide block counters (SWMRBlockCounters): a delta that takes a
// counter below zero, or decrements a block without one, is a broken
// invariant and terminates with the message (it was dropped: the error was
// made and not thrown); a stored counter that is not positive fails the
// open with CORRUPT_DATA.

#include <memoria/core/tools/uid_256.hpp>
#include <memoria/profiles/defs/cow.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/store/swmr/common/swmr_store_counters.hpp>

#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <cstdio>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;

namespace {

using Counters = SWMRBlockCounters<CowProfile>;
using BlockID = ProfileBlockID<CowProfile>;

BlockID block(uint64_t n) {
    return BlockID{UID256(n, 1, 1, 1)};
}

// Runs fn in a child; its output, and whether it was aborted.
std::string run_child(auto&& fn, bool& aborted)
{
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    std::fflush(stdout);
    std::fflush(stderr);
    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::dup2(fds[1], STDOUT_FILENO);
        ::dup2(fds[1], STDERR_FILENO);
        ::close(fds[0]);
        fn();
        ::_exit(0);
    }
    ::close(fds[1]);
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = ::read(fds[0], buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
    return out;
}

}

TEST_CASE("swmr counters: deltas below zero terminate, stored counters below one fail the open", "[store][swmr]")
{
    {
        Counters c;
        c.apply(block(1), 2);
        c.apply(block(1), -1);
        CHECK(c.get(block(1)) == Optional<int64_t>{1});
        c.apply(block(1), -1);
        CHECK_FALSE(c.get(block(1)));
    }

    bool aborted = false;
    std::string out = run_child([] { Counters c; c.apply(block(2), -1); }, aborted);
    CHECK(aborted);
    CHECK(out.find("has no counter, and a delta of -1 is applied to it") != std::string::npos);

    out = run_child([] { Counters c; c.apply(block(3), 1); c.apply(block(3), -2); }, aborted);
    CHECK(aborted);
    CHECK(out.find("goes below zero: -1 after -2") != std::string::npos);

    Counters c;
    try {
        c.set(block(4), 0);
        FAIL("a stored counter of 0 was taken");
    }
    catch (const std::exception& ex) {
        CHECK(std::string(ex.what()).find("the stored counter of block") != std::string::npos);
    }
}
