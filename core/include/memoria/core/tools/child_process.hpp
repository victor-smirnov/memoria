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

// Minimal Linux child process launcher (posix_spawn + waitpid).
// It replaces Boost.Process in the test runners.

#include <memoria/core/error.hpp>

#include <sys/types.h>

#include <csignal>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace memoria {

/// Owning file descriptor. Closes the descriptor on destruction.
class UniqueFd {
    int fd_{-1};
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}

    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.fd_, -1));
        }
        return *this;
    }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    ~UniqueFd() noexcept { reset(); }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
    void reset(int fd = -1) noexcept;
};

/// How a child process terminated.
class ExitStatus {
    bool signaled_;
    int value_;

    constexpr ExitStatus(bool signaled, int value) noexcept :
        signaled_(signaled), value_(value) {}
public:
    /// Decodes a raw status as returned by waitpid().
    static ExitStatus from_wait_status(int status) noexcept;

    static constexpr ExitStatus exited(int code) noexcept { return {false, code}; }
    static constexpr ExitStatus killed_by(int signal) noexcept { return {true, signal}; }

    [[nodiscard]] constexpr bool is_exited() const noexcept { return !signaled_; }
    [[nodiscard]] constexpr bool is_signaled() const noexcept { return signaled_; }
    [[nodiscard]] constexpr bool is_success() const noexcept { return !signaled_ && value_ == 0; }

    /// Exit code. Meaningful only when is_exited().
    [[nodiscard]] constexpr int exit_code() const noexcept { return signaled_ ? -1 : value_; }

    /// Terminating signal. Meaningful only when is_signaled().
    [[nodiscard]] constexpr int signal() const noexcept { return signaled_ ? value_ : 0; }

    constexpr bool operator==(const ExitStatus&) const noexcept = default;
};

/// Where a child's standard stream goes.
namespace stdio {
    struct Inherit {};
    struct Null {};
    struct File { std::filesystem::path path; };
    struct Pipe {};
}

using StdioTarget = std::variant<stdio::Inherit, stdio::Null, stdio::File, stdio::Pipe>;

struct SpawnOptions {
    StdioTarget std_out{stdio::Inherit{}};
    StdioTarget std_err{stdio::Inherit{}};
};

/// A spawned child process.
///
/// The object owns the process: if it is destroyed while the process is
/// still running and was not detached, the process is killed with SIGKILL
/// and reaped, so no zombie is left behind.
class ChildProcess {
    pid_t pid_{-1};
    UniqueFd stdout_;
    UniqueFd stderr_;
    std::optional<ExitStatus> status_;

    ChildProcess(pid_t pid, UniqueFd out, UniqueFd err) noexcept :
        pid_(pid), stdout_(std::move(out)), stderr_(std::move(err)) {}

public:
    ChildProcess() noexcept = default;

    /// Starts `program` with `args` (not including argv[0]).
    /// ErrorCode::IO if the process can't be started.
    [[nodiscard]] static Expected<ChildProcess> spawn(
        const std::filesystem::path& program,
        std::span<const std::string> args,
        const SpawnOptions& options = {}
    );

    ChildProcess(ChildProcess&& other) noexcept :
        pid_(std::exchange(other.pid_, -1)),
        stdout_(std::move(other.stdout_)),
        stderr_(std::move(other.stderr_)),
        status_(std::exchange(other.status_, std::nullopt))
    {}

    ChildProcess& operator=(ChildProcess&& other) noexcept;

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    ~ChildProcess() noexcept;

    [[nodiscard]] pid_t pid() const noexcept { return pid_; }

    /// True if the process was started, is not detached and was not reaped yet.
    [[nodiscard]] bool running() const noexcept { return pid_ > 0 && !status_; }

    /// Exit status, once the process has been reaped by wait() or try_wait().
    [[nodiscard]] const std::optional<ExitStatus>& status() const noexcept { return status_; }

    /// Blocks until the process terminates. Idempotent. Terminates if there
    /// is no process.
    Expected<ExitStatus> wait();

    /// Reaps the process if it has terminated, without blocking.
    Expected<std::optional<ExitStatus>> try_wait();

    /// Sends a signal to a running process. Does nothing otherwise.
    void kill(int signal = SIGKILL) noexcept;

    /// Releases ownership: the process keeps running and will not be waited for.
    void detach() noexcept;

    /// Reads from the child's stdout/stderr pipe (stdio::Pipe only).
    /// Returns 0 at end of stream. Retries on EINTR; ErrorCode::IO on other
    /// errors. Terminates if the stream is not a pipe.
    [[nodiscard]] Expected<std::size_t> read_stdout(std::span<char> buffer);
    [[nodiscard]] Expected<std::size_t> read_stderr(std::span<char> buffer);

    [[nodiscard]] bool has_stdout_pipe() const noexcept { return stdout_.valid(); }
    [[nodiscard]] bool has_stderr_pipe() const noexcept { return stderr_.valid(); }
};

}
