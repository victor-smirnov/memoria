
// Copyright 2022 Victor Smirnov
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

#include "../prototype/bt/bt_test_base.hpp"

#include <memoria/core/tools/random.hpp>

#include "store_tools.hpp"

#include <vector>

namespace memoria {
namespace tests {

class SWMRStoreTest: public TestState
{
    using MyType = SWMRStoreTest;

    using Base   = TestState;

    using Base::out;
    using Base::getRandom;

    size_t size_{1000000};

public:
    SWMRStoreTest()
    {
    }

    static void init_suite(TestSuite& suite) {
        MMA_CLASS_TESTS(
            suite,
            testSWMRLite, testSWMRFull, testLMDB, testMemCoW,
            testSWMRLiteOutOfSpace, testSWMRFullOutOfSpace
        );
    }

    void testSWMRLiteOutOfSpace() {
        fill_until_out_of_space([](U8StringView file) {
            return create_lite_swmr_store(file, SWMRParams(OUT_OF_SPACE_STORE_MB).max_file_size(OUT_OF_SPACE_STORE_MB));
        });
    }

    void testSWMRFullOutOfSpace() {
        fill_until_out_of_space([](U8StringView file) {
            return create_swmr_store(file, SWMRParams(OUT_OF_SPACE_STORE_MB).max_file_size(OUT_OF_SPACE_STORE_MB));
        });
    }

    void testSWMRLite()
    {
        auto wd = Base::working_directory_;
        wd.append("file.mma2");

        U8String file = wd.string();

        auto store = std::make_shared<LiteSWMRStoreOperation>(file, 1024*4);
        store->remove_if_exists();

        using StorePtrT = AllocSharedPtr<ISWMRStore<CoreApiProfile>>;
        StoreTestBench<StorePtrT> bench(store);


        bench.set_entries(size_);
        bench.set_check_epocs(true);
        bench.set_consistency_point(ConsistencyPoint::AUTO);
        bench.set_reset_store_on_epoc(true);

        bench.run_insertions();
        bench.run_queries();
    }

    void testSWMRFull()
    {
        auto wd = Base::working_directory_;
        wd.append("file.mma2");

        U8String file = wd.string();

        auto store = std::make_shared<SWMRStoreOperation>(file, 1024*4);
        store->remove_if_exists();

        using StorePtrT = AllocSharedPtr<ISWMRStore<CoreApiProfile>>;
        StoreTestBench<StorePtrT> bench(store);

        bench.set_entries(size_);
        bench.set_check_epocs(true);
        bench.set_check_store(true);
        bench.set_consistency_point(ConsistencyPoint::AUTO);

        bench.run_insertions();
        bench.run_queries();
    }

    void testLMDB()
    {
        auto wd = Base::working_directory_;
        wd.append("file.mma2");

        U8String file = wd.string();

        auto store = std::make_shared<LMDBStoreOperation>(file, 1024*4);
        store->remove_if_exists();

        using StorePtrT = AllocSharedPtr<ILMDBStore<CoreApiProfile>>;
        StoreTestBench<StorePtrT> bench(store);

        bench.set_entries(size_);
        bench.set_check_epocs(true);
        bench.set_consistency_point(ConsistencyPoint::AUTO);
        bench.set_reset_store_on_epoc(false);

        bench.run_insertions();
        bench.run_queries();
    }

    void testMemCoW()
    {
        auto wd = Base::working_directory_;
        wd.append("file.mma2");

        U8String file = wd.string();

        auto store = std::make_shared<MemoryStoreOperation>(file);
        store->remove_if_exists();

        using StorePtrT = AllocSharedPtr<IMemoryStore<CoreApiProfile>>;
        StoreTestBench<StorePtrT> bench(store);

        bench.set_entries(size_);
        bench.set_check_epocs(false);
        bench.set_consistency_point(ConsistencyPoint::AUTO);
        bench.set_reset_store_on_epoc(false);

        bench.run_insertions();
        bench.run_queries();
    }

private:
    static constexpr uint64_t OUT_OF_SPACE_STORE_MB = 32;

    // Fills a small store until a snapshot runs out of space. That snapshot
    // must fail cleanly: the error is reported, the snapshot is rolled back
    // when it is dropped, the writer lock is released, and the committed
    // data and the store's allocation state stay consistent.
    template <typename CreateFn>
    void fill_until_out_of_space(CreateFn&& create_store)
    {
        using CtrType = Set<Varchar>;
        using CtrID   = ApiProfileCtrID<CoreApiProfile>;

        auto wd = Base::working_directory_;
        wd.append("file.mma2");
        U8String file = wd.string();
        std::filesystem::remove(file.data());

        auto store = create_store(file);
        CtrID ctr_id = CtrID::make_random();

        {
            value_or_throw(store->write([&](auto& snp) {
                snp.set_consistency_point(ConsistencyPoint::AUTO);
                create(snp, CtrType(), ctr_id);
            }));
        }

        constexpr size_t batch_size = 1000;
        uint64_t committed = 0;
        Optional<U8String> failure;

        for (size_t batch = 0; !failure; batch++)
        {
            // A failed mutation throws out of the transaction, a failed
            // commit is its error: either way it is rolled back.
            try {
                auto r = store->write([&](auto& snp) {
                    auto ctr = find<CtrType>(snp, ctr_id);
                    for (size_t c = 0; c < batch_size; c++) {
                        ctr->upsert(format_u8("Entry {:012} with some padding to fill the store", batch * batch_size + c));
                    }
                });
                if (r) {
                    committed += batch_size;
                }
                else {
                    failure = U8String(to_string(r.error()));
                }
            }
            catch (const ErrorException& ex) {
                failure = U8String(ex.what());
            }
        }

        out() << "Committed " << committed << " entries, then: " << failure.value() << std::endl;
        assert_equals(
            true,
            std::string_view(failure.value().data()).find("free space") != std::string_view::npos,
            "Unexpected failure: {}", failure.value()
        );

        // A new writer can start, so the failed snapshot released the lock.
        {
            (void)(store->write([&](auto& snp) {
                auto ctr = find<CtrType>(snp, ctr_id);
                assert_equals(committed, static_cast<uint64_t>(ctr->size()));
                snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
            }));
        }

        store->check([](CheckSeverity svr, const U8String& msg) {
            if (svr == CheckSeverity::ERROR) {
                MEMORIA_MAKE_GENERIC_ERROR("Store check error: {}", msg).do_throw();
            }
        });

        store->close();
        std::filesystem::remove(file.data());
    }
};


}}
