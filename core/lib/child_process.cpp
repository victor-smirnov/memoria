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

#include <memoria/core/tools/child_process.hpp>

#include <fcntl.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

extern char** environ;

namespace memoria {

namespace {

Unexpected errno_error(int err, const char* what) {
    return make_error(ErrorCode::IO, "{}: {}", what, std::strerror(err));
}

// RAII owner of posix_spawn_file_actions_t. Its calls fail only with ENOMEM
// or for a bad descriptor (a bug here), so a failure terminates.
class FileActions {
    posix_spawn_file_actions_t actions_;
public:
    FileActions() {
        if (int err = posix_spawn_file_actions_init(&actions_)) {
            panic("posix_spawn_file_actions_init: {}", std::strerror(err));
        }
    }

    ~FileActions() noexcept {
        posix_spawn_file_actions_destroy(&actions_);
    }

    FileActions(const FileActions&) = delete;
    FileActions& operator=(const FileActions&) = delete;

    posix_spawn_file_actions_t* get() noexcept { return &actions_; }

    void open(int fd, const char* path, int flags, mode_t mode) {
        if (int err = posix_spawn_file_actions_addopen(&actions_, fd, path, flags, mode)) {
            panic("posix_spawn_file_actions_addopen: {}", std::strerror(err));
        }
    }

    void dup2(int from, int to) {
        if (int err = posix_spawn_file_actions_adddup2(&actions_, from, to)) {
            panic("posix_spawn_file_actions_adddup2: {}", std::strerror(err));
        }
    }
};

struct PipeEnds {
    UniqueFd read;
    UniqueFd write;
};

Expected<PipeEnds> make_pipe() {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        return errno_error(errno, "pipe2");
    }
    return PipeEnds{UniqueFd(fds[0]), UniqueFd(fds[1])};
}

// Configures `target_fd` (1 or 2) of the child according to `target`.
// For stdio::Pipe, returns the pipe ends: the parent keeps the read end
// and closes the write end after spawning.
Expected<std::optional<PipeEnds>> setup_stream(FileActions& actions, int target_fd, const StdioTarget& target)
{
    struct Visitor {
        FileActions& actions;
        int fd;

        Expected<std::optional<PipeEnds>> operator()(const stdio::Inherit&) const {
            return std::nullopt;
        }

        Expected<std::optional<PipeEnds>> operator()(const stdio::Null&) const {
            actions.open(fd, "/dev/null", O_WRONLY, 0);
            return std::nullopt;
        }

        Expected<std::optional<PipeEnds>> operator()(const stdio::File& file) const {
            actions.open(fd, file.path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            return std::nullopt;
        }

        Expected<std::optional<PipeEnds>> operator()(const stdio::Pipe&) const {
            LOGOS_TRY(PipeEnds ends, make_pipe());
            // dup2() clears O_CLOEXEC on the new descriptor.
            actions.dup2(ends.write.get(), fd);
            return std::optional<PipeEnds>(std::move(ends));
        }
    };

    return std::visit(Visitor{actions, target_fd}, target);
}

Expected<std::size_t> read_fd(const UniqueFd& fd, std::span<char> buffer)
{
    if (!fd) {
        panic("ChildProcess: the stream is not a pipe");
    }

    while (true) {
        ssize_t res = ::read(fd.get(), buffer.data(), buffer.size());
        if (res >= 0) {
            return static_cast<std::size_t>(res);
        }
        if (errno != EINTR) {
            return errno_error(errno, "read");
        }
    }
}

}

void UniqueFd::reset(int fd) noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = fd;
}

ExitStatus ExitStatus::from_wait_status(int status) noexcept {
    if (WIFSIGNALED(status)) {
        return killed_by(WTERMSIG(status));
    }
    return exited(WEXITSTATUS(status));
}

Expected<ChildProcess> ChildProcess::spawn(
    const std::filesystem::path& program,
    std::span<const std::string> args,
    const SpawnOptions& options
)
{
    FileActions actions;
    LOGOS_TRY(auto out_pipe, setup_stream(actions, STDOUT_FILENO, options.std_out));
    LOGOS_TRY(auto err_pipe, setup_stream(actions, STDERR_FILENO, options.std_err));

    const std::string program_str = program.string();

    std::vector<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(program_str.c_str()));
    for (const std::string& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    // The child starts with an empty signal mask and default dispositions
    // (M-R15: it inherited a server's blocked SIGTERM and ignored SIGPIPE).
    posix_spawnattr_t attr;
    if (int err = posix_spawnattr_init(&attr)) {
        panic("posix_spawnattr_init: {}", std::strerror(err));
    }
    sigset_t empty, all;
    sigemptyset(&empty);
    sigfillset(&all);
    sigdelset(&all, SIGKILL);
    sigdelset(&all, SIGSTOP);
    posix_spawnattr_setsigmask(&attr, &empty);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);

    pid_t pid{};
    int spawn_err = posix_spawn(&pid, program_str.c_str(), actions.get(), &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    if (int err = spawn_err) {
        return make_error(ErrorCode::IO, "posix_spawn {}: {}", program_str, std::strerror(err));
    }

    // The write ends now belong to the child; closing them here lets
    // the parent see EOF when the child exits.
    UniqueFd out_read = out_pipe ? std::move(out_pipe->read) : UniqueFd{};
    UniqueFd err_read = err_pipe ? std::move(err_pipe->read) : UniqueFd{};

    return ChildProcess(pid, std::move(out_read), std::move(err_read));
}

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
        if (running()) {
            kill(SIGKILL);
            (void)wait();
        }
        pid_ = std::exchange(other.pid_, -1);
        stdout_ = std::move(other.stdout_);
        stderr_ = std::move(other.stderr_);
        status_ = std::exchange(other.status_, std::nullopt);
    }
    return *this;
}

ChildProcess::~ChildProcess() noexcept {
    if (running()) {
        kill(SIGKILL);
        (void)wait();
    }
}

Expected<ExitStatus> ChildProcess::wait()
{
    if (status_) {
        return *status_;
    }
    if (pid_ <= 0) {
        panic("ChildProcess::wait: no process");
    }

    int raw{};
    while (::waitpid(pid_, &raw, 0) < 0) {
        if (errno != EINTR) {
            return errno_error(errno, "waitpid");
        }
    }

    status_ = ExitStatus::from_wait_status(raw);
    return *status_;
}

Expected<std::optional<ExitStatus>> ChildProcess::try_wait()
{
    if (status_ || pid_ <= 0) {
        return status_;
    }

    int raw{};
    pid_t res;
    do {
        res = ::waitpid(pid_, &raw, WNOHANG);
    } while (res < 0 && errno == EINTR);

    if (res < 0) {
        return errno_error(errno, "waitpid");
    }
    if (res == pid_) {
        status_ = ExitStatus::from_wait_status(raw);
    }
    return status_;
}

void ChildProcess::kill(int signal) noexcept {
    if (running()) {
        ::kill(pid_, signal);
    }
}

void ChildProcess::detach() noexcept {
    pid_ = -1;
    status_.reset();
}

Expected<std::size_t> ChildProcess::read_stdout(std::span<char> buffer) {
    return read_fd(stdout_, buffer);
}

Expected<std::size_t> ChildProcess::read_stderr(std::span<char> buffer) {
    return read_fd(stderr_, buffer);
}

}
