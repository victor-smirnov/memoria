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

// What the model-based tests share: the random source, the run parameters,
// the failure report and the stores the containers live in.
//
// Environment:
//   MEMORIA_MODEL_SEED   the seed of the first run (default: fixed per test)
//   MEMORIA_MODEL_RUNS   the number of runs, seeds SEED, SEED + 1, ... (1)
//   MEMORIA_MODEL_SCALE  a factor on the number of steps and on sizes (1)
//   MEMORIA_MODEL_VERBOSE=1  print each step as it starts
//   MEMORIA_MODEL_FULL_EVERY  a full check every N steps besides the schedule
//                        of model_driver.hpp (0: the schedule only)
//   MEMORIA_MODEL_BLOCK  the node size of containers in the memory store
//                        (the test's choice, 1 KiB mostly; 0: the store's)
//
// A failure is an exception whose message has the test, the seed, the step,
// the operation and the operations before it, so that
//   MEMORIA_MODEL_SEED=<seed> memoria_model_tests "<test>"
// repeats it. The container tests (model_driver.hpp) also print a reduced
// list of operations that fails, and the line that replays it.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/tools/checks.hpp>
#include <memoria/memoria.hpp>

#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace memoria::tests::model {

using Profile = CoreApiProfile;
using CtrID = ApiProfileCtrID<Profile>;

template <typename CtrName>
using CtrPtr = CtrSharedPtr<ICtrApi<CtrName, Profile>>;

inline uint64_t env_u64(const char* name, uint64_t dflt)
{
    const char* v = std::getenv(name);
    return v && *v ? std::strtoull(v, nullptr, 0) : dflt;
}

inline double env_double(const char* name, double dflt)
{
    const char* v = std::getenv(name);
    return v && *v ? std::strtod(v, nullptr) : dflt;
}

inline double scale() {
    return env_double("MEMORIA_MODEL_SCALE", 1.0);
}

inline size_t scaled(size_t n) {
    double v = static_cast<double>(n) * scale();
    return v < 1 ? 1 : static_cast<size_t>(v);
}

class Rng {
    std::mt19937_64 engine_;
public:
    explicit Rng(uint64_t seed): engine_(seed) {}

    // Uniform in [0, n); 0 for n == 0.
    uint64_t operator()(uint64_t n) {
        return n ? engine_() % n : 0;
    }

    // Uniform in [from, to].
    uint64_t in(uint64_t from, uint64_t to) {
        return from + (*this)(to - from + 1);
    }

    bool coin(double p = 0.5) {
        return static_cast<double>(engine_() >> 11) * (1.0 / 9007199254740992.0) < p;
    }
};

class ModelFailure: public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The run's identity and the operations done so far, for the report.
class Trace {
    std::string test_;
    uint64_t seed_;
    size_t step_{};
    std::string op_;
    std::deque<std::string> history_;
public:
    Trace(std::string test, uint64_t seed): test_(std::move(test)), seed_(seed) {}

    uint64_t seed() const {return seed_;}
    size_t step() const {return step_;}

    // Starts step `step` with the operation `op`.
    void begin(size_t step, std::string op)
    {
        if (!op_.empty()) {
            history_.push_back(std::to_string(step_) + ": " + op_);
            if (history_.size() > 12) {
                history_.pop_front();
            }
        }
        step_ = step;
        op_ = std::move(op);
        if (verbose()) {
            std::cout << test_ << ": step " << step_ << ": " << op_ << std::endl;
        }
    }

    // MEMORIA_MODEL_VERBOSE=1 prints each step as it starts, for failures
    // that abort the process (a PANIC or an assertion in the container).
    static bool verbose() {
        static bool v = env_u64("MEMORIA_MODEL_VERBOSE", 0) != 0;
        return v;
    }

    [[noreturn]] void fail(const std::string& what) const
    {
        std::ostringstream ss;
        ss << test_ << ": seed " << seed_ << ", step " << step_ << " (" << op_ << "): " << what << "\n";
        if (!history_.empty()) {
            ss << "  before it:\n";
            for (const auto& h: history_) {
                ss << "    " << h << "\n";
            }
        }
        ss << "  repeat: MEMORIA_MODEL_SEED=" << seed_ << " memoria_model_tests \"" << test_ << "\"";
        throw ModelFailure(ss.str());
    }

    template <typename A, typename B>
    void expect_eq(const A& actual, const B& expected, const std::string& what) const
    {
        if (!(actual == expected)) {
            std::ostringstream ss;
            ss << what << ": got " << actual << ", the model says " << expected;
            fail(ss.str());
        }
    }

    void expect(bool cond, const std::string& what) const
    {
        if (!cond) {
            fail(what);
        }
    }
};

// Runs `fn(trace, rng)` once per seed.
inline void run_seeds(const std::string& test, uint64_t default_seed, const std::function<void (Trace&, Rng&)>& fn)
{
    static bool init = [] {
        InitMemoriaExplicit();
        return true;
    }();
    (void)init;

    uint64_t seed0 = env_u64("MEMORIA_MODEL_SEED", default_seed);
    uint64_t runs = env_u64("MEMORIA_MODEL_RUNS", 1);
    for (uint64_t r = 0; r < runs; r++)
    {
        uint64_t seed = seed0 + r;
        std::cout << test << ": seed " << seed << ", scale " << scale() << std::endl;
        Trace trace(test, seed);
        Rng rng(seed);
        fn(trace, rng);
    }
}

// swmr: the CowLite SWMR store; cow: the Cow one (blocks counted by
// references, shared between snapshots); lmdb: the LMDB store (NoCowProfile:
// a node is changed in place and removed when the tree lets it go).
enum class StoreKind { memory, swmr, cow, lmdb };

inline const char* store_name(StoreKind k) {
    switch (k) {
        case StoreKind::memory: return "memory";
        case StoreKind::swmr: return "swmr";
        case StoreKind::cow: return "cow";
        case StoreKind::lmdb: return "lmdb";
    }
    return "?";
}

// The store a test's containers live in, with one writable snapshot open.
// cycle() commits it and opens the next one; containers are found again by
// their ids. The memory store keeps 1 KiB nodes for containers created with
// small_nodes, so that trees get deep with few entries; the SWMR store has
// its own block size.
class Env {
    StoreKind kind_;
    std::string path_;

    IMemoryStorePtr<Profile> mem_store_;
    SnpSharedPtr<IMemoryWritableSnapshot<Profile>> mem_snp_;

    SharedPtr<ISWMRStore<Profile>> swmr_store_;
    SharedPtr<ILMDBStore<Profile>> lmdb_store_;
    SnpSharedPtr<ISWMRStoreWritableSnapshot<Profile>> swmr_snp_;   // also the LMDB store's

public:
    using SnpPtr = SnpSharedPtr<IROStoreWritableSnapshotCtrOps<Profile>>;

    Env(StoreKind kind, const std::string& test): kind_(kind)
    {
        if (kind == StoreKind::memory) {
            mem_store_ = create_memory_store();
            mem_snp_ = ::memoria::store::internal::branch(*(mem_store_->master()));
        }
        else {
            std::string name = test;
            for (char& c: name) {
                if (c == '/' || c == ' ') c = '_';
            }
            path_ = (std::filesystem::temp_directory_path() /
                     (name + "-" + std::to_string(::getpid()) + ".mma2")).string();
            std::filesystem::remove(path_);
            uint64_t mb = env_u64("MEMORIA_MODEL_SWMR_MB", 256);
            if (kind == StoreKind::lmdb) {
                lmdb_store_ = create_lmdb_store(path_, mb);
                swmr_snp_ = ::memoria::store::internal::begin(*(lmdb_store_));
            }
            else {
                SWMRParams params(mb);
                swmr_store_ = kind == StoreKind::cow ? create_swmr_store(path_, params) : create_lite_swmr_store(path_, params);
                swmr_snp_ = ::memoria::store::internal::begin(*(swmr_store_));
            }
        }
    }

    ~Env()
    {
        try {
            if (swmr_store_) {
                if (swmr_snp_) {
                    ::memoria::store::internal::commit(swmr_snp_, ConsistencyPoint::YES);
                    swmr_snp_.reset();
                }
                swmr_store_->close();
                swmr_store_.reset();
            }
            if (lmdb_store_) {
                if (swmr_snp_) {
                    ::memoria::store::internal::commit(swmr_snp_, ConsistencyPoint::YES);
                    swmr_snp_.reset();
                }
                lmdb_store_.reset();
            }
        }
        catch (...) {}
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
            std::filesystem::remove(path_ + "-lock", ec);
        }
    }

    StoreKind kind() const {return kind_;}

    SnpPtr snapshot()
    {
        if (kind_ == StoreKind::memory) {
            return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(mem_snp_);
        }
        return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<Profile>>(swmr_snp_);
    }

    template <typename CtrName>
    CtrPtr<CtrName> create(const CtrID& id, int32_t block_size = 1024, const CtrName& name = CtrName())
    {
        auto ctr = memoria::create(snapshot(), name, id);
        block_size = static_cast<int32_t>(env_u64("MEMORIA_MODEL_BLOCK", static_cast<uint64_t>(block_size)));
        if (kind_ == StoreKind::memory && block_size > 0) {
            ctr->set_new_block_size(block_size);
        }
        return ctr;
    }

    template <typename CtrName>
    CtrPtr<CtrName> find(const CtrID& id)
    {
        auto snp = snapshot();
        auto ro = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<Profile>>(snp);
        return memoria::find<CtrName>(ro, id);
    }

    // Commits the snapshot and opens the next one. Containers obtained before
    // must be found again.
    void cycle()
    {
        if (kind_ == StoreKind::memory) {
            ::memoria::store::internal::commit(mem_snp_);
            mem_snp_->set_as_master();
            mem_snp_ = ::memoria::store::internal::branch(*(mem_store_->master()));
        }
        else {
            ::memoria::store::internal::commit(swmr_snp_, ConsistencyPoint::YES);
            swmr_snp_ = lmdb_store_ ? ::memoria::store::internal::begin(*(lmdb_store_)) : ::memoria::store::internal::begin(*(swmr_store_));
        }
    }
};

inline CtrID ctr_id(uint64_t n)
{
    UID256 id(0x6d6f64656c000000ull + n, 0x1ull, 0x2ull, 0x3ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// Runs the container's own structure check.
template <typename CtrPtrT>
void check_tree(const Trace& trace, CtrPtrT& ctr)
{
    std::string errors;
    ctr->check([&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) {
            errors += msg.to_std_string();
            errors += "; ";
        }
    });
    trace.expect(errors.empty(), "the tree check failed: " + errors);
}

}
