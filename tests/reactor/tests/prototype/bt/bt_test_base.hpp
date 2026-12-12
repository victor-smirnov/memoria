
// Copyright 2015 Victor Smirnov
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

#include <memoria/store/internal/writer.hpp>
#include <memoria/tests/tests.hpp>
#include <memoria/tests/assertions.hpp>
#include <memoria/tests/yaml.hpp>
#include <memoria/tests/tools.hpp>

#include <memoria/profiles/core_api/core_api_profile.hpp>
#include <memoria/api/store/memory_store_api.hpp>

#include <memoria/core/tools/time.hpp>

#include <functional>
#include <memory>

namespace memoria {
namespace tests {

template <typename T>
struct AlwaysCommitHandler {
    T& test_;

    ~AlwaysCommitHandler() {
        test_.commit();
    }
};


template <
    typename ContainerTypeName,
    typename Profile,
    typename StoreType
>
class BTTestBase: public TestState {

    using MyType = BTTestBase;

    using Base = TestState;

protected:
    using CtrName = ContainerTypeName;
    using CtrApi  = ICtrApi<ContainerTypeName, Profile>;


    using Store = typename StoreType::element_type;
    using StorePtr = StoreType;
    using SnapshotPtr = typename Store::WritableSnapshotPtr;

    using SnapshotID    = ApiProfileSnapshotID<Profile>;
    using CtrID         = ApiProfileCtrID<Profile>;

    StorePtr store_;
    SnapshotPtr snapshot_;

    int64_t size_{};
    SnapshotID snapshot_id_{};

    RngInt int_generator_{};
    RngInt64 bigint_generator_{};

public:
    MMA_STATE_FILEDS(size_, snapshot_id_)
    MMA_INDIRECT_STATE_FILEDS(store_)

    // The fixture holds a committed snapshot or a writer in one variable;
    // a committed one is only read (the writer's type refuses a mutation of
    // it at run time).
    template <typename Ptr>
    static SnapshotPtr as_writer_type(Ptr&& ptr) {
        return memoria_dynamic_pointer_cast<typename SnapshotPtr::element_type>(std::forward<Ptr>(ptr));
    }

    BTTestBase()
    {
        store_ = create_memory_store();
        snapshot_  = as_writer_type(store_->master());
    }

    auto& store() {
        return store_;
    }

    const auto& store() const {
        return store_;
    }

    auto& snapshot() {
        return snapshot_;
    }

    const auto& snapshot() const {
        return snapshot_;
    }

    auto& branch()
    {
        if (snapshot_) {
            if (snapshot_->is_active()) {
                ::memoria::store::internal::commit(snapshot_);
            }
            snapshot_ = ::memoria::store::internal::branch(*(snapshot_));
        }
        else {
            snapshot_ = ::memoria::store::internal::branch(*(store_->master()));
        }

        snapshot_id_ = snapshot_->uuid();

        return snapshot_;
    }

    void commit()
    {
        ::memoria::store::internal::commit(snapshot_);
        snapshot_->set_as_master();

        if (snapshot_->has_parent())
        {
            auto parent = snapshot_->parent();

            if (parent->has_parent())
            {
                parent->drop();
                store_->pack();
            }
        }
    }

    void drop()
    {
        auto parent = snapshot_->parent();

        snapshot_->drop();
        snapshot_->reset();

        parent->set_as_master();

        snapshot_ = as_writer_type(parent);

        store_->pack();
    }


    void check(SnapshotPtr& snapshot, const char* source)
    {
        tests::check(snapshot, "Snapshot check failed", source);
    }

    void check(const char* source)
    {
        tests::check(snapshot_, "Snapshot check failed", source);
    }

    void check(SnapshotPtr& snapshot, const char* msg, const char* source)
    {
        tests::check(snapshot, msg, source);
    }

    void check(const char* msg, const char* source)
    {
        tests::check(snapshot_, msg, source);
    }

    virtual void set_up() noexcept
    {
        if (is_replay())
        {
            snapshot_ = as_writer_type(store_->find(snapshot_id_));
        }
    }

    virtual void tear_down() noexcept
    {}

    virtual void on_test_failure() noexcept
    {
        try {
            if (snapshot_->is_active())
            {
                snapshot_id_ = snapshot_->parent()->uuid();
                ::memoria::store::internal::commit(snapshot_);

                store_->pack();
            }
        }
        catch (...) {
            out() << "Exception is thrown in BTTestBase::on_test_failure()";
        }
    }

    virtual void storeAllocator(U8String file_name)
    {   
        store_->store(file_name.to_u8());
    }


    virtual void loadAllocator(U8String file_name)
    {
        store_ = load_memory_store(file_name.to_u8());
    }


    virtual void checkAllocator(const char* msg, const char* source)
    {
        tests::check(store_, msg, source);
    }

    bool checkSoftMemLimit()
    {
        return true;
    }

    bool isReplayMode() const noexcept {
        return this->is_replay();
    }

    U8String getResourcePath(const U8String& resource)
    {
        std::filesystem::path path = this->working_directory_;
        path.append(resource.to_std_string());

        return path.string();
    }

    template <typename... Args>
    void coutln(const char* format, Args&&... args) {
        println(format, std::forward<Args>(args)...);
    }
};

}}
