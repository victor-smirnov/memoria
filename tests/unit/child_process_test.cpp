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

#include <unistd.h>
#include <memoria/core/tools/child_process.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <csignal>
#include <thread>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria;
using memoria::tests::require_ok;

namespace {

const std::filesystem::path Shell = "/bin/sh";

ChildProcess run_shell(const std::string& script, const SpawnOptions& options = {}) {
    std::vector<std::string> args{"-c", script};
    return require_ok(ChildProcess::spawn(Shell, args, options));
}

std::string read_all_stdout(ChildProcess& child) {
    std::string out;
    char buf[256];
    while (std::size_t n = require_ok(child.read_stdout(buf))) {
        out.append(buf, n);
    }
    return out;
}

}

TEST_CASE("ChildProcess reports the exit code", "[child_process]")
{
    auto child = run_shell("exit 7", {.std_out = stdio::Null{}, .std_err = stdio::Null{}});
    CHECK(child.running());

    ExitStatus status = require_ok(child.wait());
    CHECK(status.is_exited());
    CHECK(status.exit_code() == 7);
    CHECK_FALSE(status.is_success());
    CHECK_FALSE(child.running());

    // wait() is idempotent once the process has been reaped.
    CHECK(require_ok(child.wait()) == status);
}

TEST_CASE("ChildProcess reports the terminating signal", "[child_process]")
{
    auto child = run_shell("kill -TERM $$; sleep 10");
    ExitStatus status = require_ok(child.wait());
    CHECK(status.is_signaled());
    CHECK(status.signal() == SIGTERM);
}

TEST_CASE("ChildProcess passes arguments without a shell", "[child_process]")
{
    std::vector<std::string> args{"-c", "printf '%s|' \"$@\"", "sh", "a b", "", "c"};
    auto child = require_ok(ChildProcess::spawn(Shell, args, {.std_out = stdio::Pipe{}}));

    CHECK(read_all_stdout(child) == "a b||c|");
    CHECK(require_ok(child.wait()).is_success());
}

TEST_CASE("ChildProcess captures stdout and stderr through pipes", "[child_process]")
{
    auto child = run_shell("echo out; echo err >&2",
                           {.std_out = stdio::Pipe{}, .std_err = stdio::Pipe{}});

    REQUIRE(child.has_stdout_pipe());
    REQUIRE(child.has_stderr_pipe());

    CHECK(read_all_stdout(child) == "out\n");

    std::string err;
    char buf[64];
    while (std::size_t n = require_ok(child.read_stderr(buf))) {
        err.append(buf, n);
    }
    CHECK(err == "err\n");

    CHECK(require_ok(child.wait()).is_success());
}

TEST_CASE("ChildProcess redirects output to a file", "[child_process]")
{
    auto path = std::filesystem::temp_directory_path() / (std::string("memoria-child-process-test-") + std::to_string(::getpid()) + ".txt");
    std::filesystem::remove(path);

    auto child = run_shell("echo to-file", {.std_out = stdio::File{path}});
    CHECK(require_ok(child.wait()).is_success());

    std::ifstream in(path);
    std::stringstream content;
    content << in.rdbuf();
    CHECK(content.str() == "to-file\n");

    std::filesystem::remove(path);
}

TEST_CASE("ChildProcess::try_wait does not block", "[child_process]")
{
    auto child = run_shell("sleep 10");
    CHECK_FALSE(require_ok(child.try_wait()).has_value());

    child.kill(SIGKILL);
    ExitStatus status = require_ok(child.wait());
    CHECK(status.is_signaled());
    CHECK(status.signal() == SIGKILL);
}

TEST_CASE("ChildProcess kills a running child on destruction", "[child_process]")
{
    pid_t pid{};
    {
        auto child = run_shell("sleep 10");
        pid = child.pid();
        REQUIRE(pid > 0);
    }
    // The destructor has reaped the child, so the pid no longer exists.
    CHECK(::kill(pid, 0) == -1);
}

TEST_CASE("ChildProcess::spawn fails for a missing program", "[child_process]")
{
    std::vector<std::string> args;
    CHECK_ERROR(ChildProcess::spawn("/nonexistent/program", args), ErrorCode::IO);
}

// M-R15 (docs/memoria-review.md): posix_spawn passed the parent's signal
// mask on, and SIG_IGN dispositions: a child of a process that blocks its
// stop signals (msqld, datascope) ignored SIGTERM.
TEST_CASE("ChildProcess starts with default signals and an empty mask", "[child_process]")
{
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    REQUIRE(pthread_sigmask(SIG_BLOCK, &block, &old) == 0);
    auto old_pipe = std::signal(SIGPIPE, SIG_IGN);

    // Not a shell: dash unblocks signals itself.
    std::vector<std::string> args{"10"};
    auto child = require_ok(ChildProcess::spawn("/bin/sleep", args, {}));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    child.kill(SIGTERM);
    ExitStatus status = require_ok(child.wait());

    std::signal(SIGPIPE, old_pipe);
    REQUIRE(pthread_sigmask(SIG_SETMASK, &old, nullptr) == 0);

    CHECK(status.is_signaled());
    CHECK(status.signal() == SIGTERM);
}
