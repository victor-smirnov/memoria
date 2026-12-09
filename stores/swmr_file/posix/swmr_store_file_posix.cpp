
// Copyright 2021 Victor Smirnov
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

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/swmr/block/swmr_file_store.hpp>

#include <mutex>
#include <unordered_map>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

using namespace memoria;

// A POSIX file descriptor.
using file_handle_t = int;

memoria::detail::FileLockHandler::~FileLockHandler() noexcept {}

namespace {

using GuardT = std::lock_guard<std::mutex>;

// The files this process holds locked, by (device, inode): a descriptor
// number names no file (it is reused once closed), and a second open of a
// locked file gets a new one.
struct FileKey {
    dev_t dev;
    ino_t ino;
    bool operator==(const FileKey&) const = default;
};

struct FileKeyHash {
    size_t operator()(const FileKey& k) const noexcept {
        return std::hash<uint64_t>{}(static_cast<uint64_t>(k.dev) * 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(k.ino));
    }
};

class FileHandleThreadLocks {
    std::mutex mtx_;
    std::unordered_map<FileKey, file_handle_t, FileKeyHash> locks_;

public:
    std::mutex& mtx() noexcept {
        return mtx_;
    }

    bool try_lock_for(const FileKey& key, file_handle_t handle) {
        return locks_.emplace(key, handle).second;
    }

    void remove_lock(const FileKey& key, file_handle_t handle) {
        auto ii = locks_.find(key);
        if (ii != locks_.end() && ii->second == handle) {
            locks_.erase(ii);
        }
    }
};

FileKey file_key(file_handle_t handle, const char* name)
{
    struct stat st;
    if (fstat(handle, &st)) {
        auto err = strerror(errno);
        close(handle);
        MEMORIA_MAKE_GENERIC_ERROR("Can't stat an SWMRStore file {}: {}", name, err).do_throw();
    }
    return FileKey{st.st_dev, st.st_ino};
}

class PosixFileLockImpl: public detail::FileLockHandler {
    std::string name_;
    file_handle_t handle_;
    FileKey key_;
    FileHandleThreadLocks& locks_;
public:
    PosixFileLockImpl(const char* name, file_handle_t handle, FileKey key, FileHandleThreadLocks& locks):
        name_(name),
        handle_(handle), key_(key), locks_(locks) {}

    // A store dropped without close() (a failed open, a store destroyed
    // open): the file is no longer locked by this process.
    ~PosixFileLockImpl() noexcept {
        if (handle_ >= 0)
        {
            GuardT guard(locks_.mtx());
            locks_.remove_lock(key_, handle_);
            flock(handle_, LOCK_UN);
            close(handle_);
        }
    }

    void unlock() {
        GuardT guard(locks_.mtx());
        locks_.remove_lock(key_, handle_);
        int res = flock(handle_, LOCK_UN);
        if (res) {
            auto err = strerror(errno);
            close(handle_);
            handle_ = -1;
            MEMORIA_MAKE_GENERIC_ERROR("Can't UNLOCK an SWMRStore file: {}, reason: {}", name_, err).do_throw();
        }

        close(handle_);
        handle_ = -1;
    }
};

}

using LockPtr = std::unique_ptr<detail::FileLockHandler>;

namespace {

FileHandleThreadLocks& thread_locks() {
    static FileHandleThreadLocks locks;
    return locks;
}

// Opens the file with open_flags and takes a non-blocking flock of
// lock_kind. An empty result means the file is locked by someone else.
LockPtr lock_file_with(const char* name, int open_flags, int lock_kind)
{
    FileHandleThreadLocks& locks = thread_locks();

    GuardT guard(locks.mtx());

    file_handle_t handle = open64(name, open_flags, S_IRUSR | S_IWUSR);
    if (handle < 0) {
        MEMORIA_MAKE_GENERIC_ERROR("Cant open file {} for locking: {}", name, strerror(errno)).do_throw();
    }

    // Shared locks (readers) may be many in one process; flock() keeps a
    // writer out of them and them out of a writer's file.
    const FileKey key = file_key(handle, name);
    const bool exclusive = lock_kind == LOCK_EX;
    if (!exclusive || locks.try_lock_for(key, handle)) {
        int res = flock(handle, lock_kind | LOCK_NB);

        if (res == 0) {
            return std::make_unique<PosixFileLockImpl>(name, handle, key, locks);
        }
        else if (errno == EWOULDBLOCK) {
            locks.remove_lock(key, handle);
            close(handle);
            return LockPtr{};
        }
        else {
            auto err = errno;
            locks.remove_lock(key, handle);
            close(handle);
            errno = err;
            MEMORIA_MAKE_GENERIC_ERROR("Can't LOCK an SWMRStore file: {}, reason: {}", name, strerror(errno)).do_throw();
        }
    }
    else {
        // the file has been already locked in this process
        close(handle);
        return LockPtr{};
    }
}

}

LockPtr detail::FileLockHandler::lock_file(const char* name, bool create_file) {
    return lock_file_with(name, create_file ? (O_CREAT | O_RDWR) : O_RDWR, LOCK_EX);
}

LockPtr detail::FileLockHandler::lock_file_shared(const char* name) {
    return lock_file_with(name, O_RDONLY, LOCK_SH);
}
