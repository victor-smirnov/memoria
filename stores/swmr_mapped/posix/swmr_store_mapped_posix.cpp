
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
#include <memoria/store/swmr/mapped/swmr_mapped_store.hpp>

#include <mutex>
#include <unordered_map>
#include <sys/file.h>
#include <fcntl.h>

using namespace memoria;

using boost::interprocess::file_handle_t;

memoria::detail::FileLockHandler::~FileLockHandler() noexcept {}

namespace {

using GuardT = std::lock_guard<std::mutex>;

struct LockStatus {
    bool locked;
};

class FileHandleThreadLocks {
    std::mutex mtx_;
    std::unordered_map<file_handle_t, LockStatus> locks_;

public:
    std::mutex& mtx() noexcept {
        return mtx_;
    }

    bool try_lock_for(file_handle_t handle) {
        auto ii = locks_.find(handle);
        if (ii == locks_.end()) {
            locks_[handle] = LockStatus{true};
            return true;
        }
        else {
            return false;
        }
    }

    void remove_lock(file_handle_t handle) {
        locks_.erase(handle);
    }
};

class PosixFileLockImpl: public detail::FileLockHandler {
    std::string name_;
    file_handle_t handle_;
    FileHandleThreadLocks& locks_;
public:
    PosixFileLockImpl(const char* name, file_handle_t handle, FileHandleThreadLocks& locks):
        name_(name),
        handle_(handle), locks_(locks) {}

    ~PosixFileLockImpl() noexcept {
        if (handle_ >= 0)
        {
            
            flock(handle_, LOCK_UN);
            close(handle_);
        }
    }

    void unlock() {
        GuardT guard(locks_.mtx());
        locks_.remove_lock(handle_);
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

    if (locks.try_lock_for(handle)) {
        int res = flock(handle, lock_kind | LOCK_NB);

        if (res == 0) {
            return std::make_unique<PosixFileLockImpl>(name, handle, locks);
        }
        else if (errno == EWOULDBLOCK) {
            close(handle);
            return LockPtr{};
        }
        else {
            close(handle);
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
