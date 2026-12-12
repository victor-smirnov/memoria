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

// The fixture of TestFL's white-box tests: a container in the memory store,
// a model of its content (its elements in the order of the structure
// stream), the prototype's operations mirrored on the model, and the checks:
// every leaf against the model, the stream sizes, the container's check().

#include <memoria/store/internal/writer.hpp>
#include "test_fl.hpp"

#include <optional>

#include <memoria/api/store/memory_store_api.hpp>

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace memoria::proto::test {

using Ctr = TestFLWrite<CowProfile>;
using Chunk = TestFLChunk<TestFLCtx<CowProfile>, 3>;
template <size_t S>
using StreamChunk = TestFLChunk<TestFLCtx<CowProfile>, S>;
using ChunkPtr = IterSharedPtr<Chunk>;
using Model = std::vector<Elem>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

inline constexpr uint8_t K = 0;   // a key
inline constexpr uint8_t N = 1;   // a number
inline constexpr uint8_t S = 2;   // a string

inline Elem key(uint64_t v) { return Elem{K, v, {}}; }
inline Elem num(uint64_t v) { return Elem{N, v, {}}; }
inline Elem str(std::string v) { return Elem{S, 0, std::move(v)}; }

// The thrown error of a failing producer.
struct ProducerFailure: std::runtime_error {
    ProducerFailure(): std::runtime_error("the producer fails") {}
};

// `n` elements: `pattern` repeated (its letters: k a key, n a number, s a
// string), keys and numbers counted from `base`, strings of `str_len`
// letters (0: of 1 to 12, by the element).
inline Model make_elems(size_t n, std::string_view pattern = "kns", uint64_t base = 0, size_t str_len = 0)
{
    Model out;
    for (size_t c = 0; c < n; c++) {
        const uint64_t v = base + c;
        switch (pattern[c % pattern.size()]) {
            case 'k': out.push_back(key(v)); break;
            case 'n': out.push_back(num(v)); break;
            default: {
                const size_t len = str_len ? str_len : 1 + v % 12;
                out.push_back(str(std::string(len, static_cast<char>('a' + v % 26))));
            }
        }
    }
    return out;
}

// How a batch is given to the container.
struct BatchPlan {
    size_t per_call{1000};          // elements per producer call
    long fail_at_call{-1};          // the call (from 1) that throws; -1: none
    bool empty_last_call{false};    // one more call that adds nothing
};

inline std::string describe(const Elem& e)
{
    switch (e.stream) {
        case K: return fmt::format("k{}", e.num);
        case N: return fmt::format("n{}", e.num);
        default: return fmt::format("s'{}'", e.str);
    }
}

// The fixture for TestFL (Fl) and TestFLV (FlV).
template <typename Name>
class FlT {
public:
    using Ctr = TestFLWrite<CowProfile, Name>;
    using Chunk = TestFLChunk<TestFLCtx<CowProfile, Name>, 3>;
    using ChunkPtr = IterSharedPtr<Chunk>;
    using Input = TestFLInputOf<Name>;

    using StorePtr = decltype(create_memory_store());
    using SnpPtr = decltype(::memoria::store::internal::branch(*std::declval<StorePtr&>()->master()));
    using RefPtr = decltype(std::declval<SnpPtr&>()->find(std::declval<CtrID>()));

private:
    StorePtr store_;
    SnpPtr snp_;
    RefPtr ref_;
    Ctr* ctr_{};
    Model model_;
    uint64_t next_id_{1};

public:
    // A new container with nodes of `block_size` bytes (0: the store's).
    explicit FlT(int32_t block_size = 1024)
    {
        init_test_fl();
        store_ = create_memory_store();
        // The fixture's writer lives as long as the fixture: the internal
        // writer handle (docs/write-transactions.md).
        snp_ = ::memoria::store::internal::branch(*store_->master());
        create(block_size);
    }

    Ctr& ctr() { return *ctr_; }
    // The container through its API (CtrReferenceable): the virtual calls.
    auto& api() { return *ref_; }
    const Model& model() const { return model_; }
    Model& model() { return model_; }
    auto& snapshot() { return snp_; }
    auto& store() { return store_; }

    size_t size() const { return model_.size(); }

    void create(int32_t block_size)
    {
        CtrID id(next_id_, next_id_, next_id_, next_id_);
        id.set_type(UID256::Type::TYPE1);
        next_id_++;

        ref_ = snp_->create(make_datatype_signature<Name>(), id);
        ctr_ = dynamic_cast<Ctr*>(ref_.get());
        REQUIRE(ctr_ != nullptr);
        if (block_size > 0) {
            ctr_->set_new_block_size(block_size);
        }
        model_.clear();
    }

    // Commits the snapshot and opens a branch of it with the container.
    void commit_and_branch()
    {
        auto id = ref_->name();
        ref_.reset();
        ctr_ = nullptr;
        ::memoria::store::internal::commit(snp_);
        snp_ = ::memoria::store::internal::branch(*snp_);
        ref_ = snp_->find(id);
        ctr_ = dynamic_cast<Ctr*>(ref_.get());
        REQUIRE(ctr_ != nullptr);
    }

    // The producer that writes `elems` by `plan`.
    static auto producer(const Model& elems, const BatchPlan& plan, size_t& calls, size_t& done)
    {
        return [&elems, plan, &calls, &done](Input& input) -> bool {
            calls++;
            if (plan.fail_at_call > 0 && static_cast<long>(calls) == plan.fail_at_call) {
                throw ProducerFailure();
            }
            const size_t end = std::min(elems.size(), done + plan.per_call);
            for (; done < end; done++) {
                const Elem& e = elems[done];
                input.symbols().append_run(e.stream, 1);
                if (e.stream == K) {
                    if constexpr (Name::var_keys) {
                        input.keys().append(key_text(e.num));
                    }
                    else {
                        input.keys().append(e.num);
                    }
                }
                else if (e.stream == N) {
                    input.numbers().append(e.num);
                }
                else {
                    input.strings().append(e.str);
                }
            }
            if (done < elems.size()) {
                return false;
            }
            return !plan.empty_last_call || calls > 1 + (elems.size() ? (elems.size() - 1) / plan.per_call : 0);
        };
    }

    // Inserts `elems` at structure position `pos`; the position of the
    // iterator the insert returns. A failing producer is expected to leave the
    // container and the model as they were (ProducerFailure is caught here).
    size_t insert(size_t pos, const Model& elems_in, const BatchPlan& plan = {})
    {
        // The keys' stream is ordered: the keys get values between the keys
        // around `pos`.
        Model elems = elems_in;
        assign_keys(pos, elems);

        size_t calls = 0, done = 0;
        size_t end_pos = 0;
        try {
            ctr_->ctr_mutate([&]() -> Expected<void> {
                LOGOS_TRY(auto ii, ctr_->ctr_insert_ss(static_cast<uint64_t>(pos), producer(elems, plan, calls, done)));
                end_pos = static_cast<size_t>(ii->iter_global_position(3));
                return {};
            });
        }
        catch (const ProducerFailure&) {
            REQUIRE(plan.fail_at_call > 0);
            return pos;
        }

        REQUIRE(plan.fail_at_call < 0);
        model_.insert(model_.begin() + static_cast<ptrdiff_t>(pos), elems.begin(), elems.end());
        return end_pos;
    }

    // Gaps between the keys of appended elements, the room for inserts.
    static constexpr uint64_t KeyStep = uint64_t{1} << 40;

    void assign_keys(size_t pos, Model& elems) const
    {
        size_t n = 0;
        for (auto& e: elems) {
            n += e.stream == K;
        }
        if (!n) {
            return;
        }
        uint64_t lo = 0;
        for (size_t c = pos; c > 0; c--) {
            if (model_[c - 1].stream == K) {
                lo = model_[c - 1].num;
                break;
            }
        }
        std::optional<uint64_t> hi;
        for (size_t c = pos; c < model_.size(); c++) {
            if (model_[c].stream == K) {
                hi = model_[c].num;
                break;
            }
        }
        const uint64_t step = hi ? (*hi - lo) / (n + 1) : KeyStep;
        REQUIRE(step > 0);
        size_t i = 0;
        for (auto& e: elems) {
            if (e.stream == K) {
                e.num = lo + step * ++i;
            }
        }
    }

    size_t append(const Model& elems, const BatchPlan& plan = {}) {
        return insert(model_.size(), elems, plan);
    }

    // Removes the elements [from, to) of the structure stream, through
    // ctr_remove_ss_positions().
    void remove(size_t from, size_t to)
    {
        ctr_->ctr_mutate([&]() -> Expected<void> {
            return ctr_->ctr_remove_ss_positions(static_cast<uint64_t>(from), static_cast<uint64_t>(to - from));
        });
        model_erase(from, to);
    }

    // The same through ctr_remove_range(): the structure position of the
    // iterator it returns.
    size_t remove_range(size_t from, size_t to)
    {
        size_t end_pos = 0;
        ctr_->ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(auto ii, ctr_->ctr_remove_ss(static_cast<uint64_t>(from), static_cast<uint64_t>(to)));
            end_pos = static_cast<size_t>(ii->iter_global_position(3));
            return {};
        });
        model_erase(from, to);
        return end_pos;
    }

    // ctr_remove(from, to), ctr_remove_from(from), ctr_remove_up_to(to).
    void remove_entries(size_t from, size_t to)
    {
        ctr_->ctr_mutate([&]() -> Expected<void> {
            return ctr_->ctr_remove(static_cast<uint64_t>(from), static_cast<uint64_t>(to));
        });
        model_erase(from, to);
    }

    void remove_from(size_t from)
    {
        ctr_->ctr_mutate([&]() -> Expected<void> {
            return ctr_->ctr_remove_from(static_cast<uint64_t>(from));
        });
        model_erase(from, model_.size());
    }

    void remove_up_to(size_t to)
    {
        ctr_->ctr_mutate([&]() -> Expected<void> {
            return ctr_->ctr_remove_up_to(static_cast<uint64_t>(to));
        });
        model_erase(0, to);
    }

    void model_erase(size_t from, size_t to) {
        model_.erase(model_.begin() + static_cast<ptrdiff_t>(from), model_.begin() + static_cast<ptrdiff_t>(to));
    }

    // Grows the container by appends of `pattern` until its tree has
    // `levels` levels (and at least `min_size` elements).
    void grow(size_t levels, std::string_view pattern = "kns", size_t min_size = 0, size_t step = 500)
    {
        uint64_t base = model_.size();
        while (height() < levels || model_.size() < min_size) {
            append(make_elems(step, pattern, base));
            base += step;
        }
    }

    ChunkPtr seek(size_t pos) const {
        return value_or_throw(ctr_->ctr_seek_ss(static_cast<uint64_t>(pos)));
    }

    // The leaves, first to last: the elements of each.
    std::vector<Model> leaves() const
    {
        std::vector<Model> out;
        ChunkPtr ii = seek(0);
        while (ii) {
            out.push_back(ii->leaf_elements());
            ii = value_or_throw(ctr_->ctr_next_leaf(ii.get()));
        }
        return out;
    }

    // All elements of a container (of this or another snapshot), leaf by
    // leaf, and the container's check.
    template <typename CtrT>
    static Model contents(CtrT& c)
    {
        Model out;
        auto ii = value_or_throw(c.ctr_seek_ss(0));
        while (ii) {
            auto l = ii->leaf_elements();
            out.insert(out.end(), l.begin(), l.end());
            ii = value_or_throw(c.ctr_next_leaf(ii.get()));
        }
        size_t problems = 0;
        c.check([&](CheckSeverity, const U8String&) { problems++; });
        REQUIRE(problems == 0);
        return out;
    }

    // The container in snapshot `snp`.
    Ctr& ctr_in(auto& snp, std::vector<RefPtr>& keep)
    {
        keep.push_back(snp->find(ref_->name()));
        auto* c = dynamic_cast<Ctr*>(keep.back().get());
        REQUIRE(c != nullptr);
        return *c;
    }

    // The structure positions where each leaf starts, and the size at the end.
    std::vector<size_t> leaf_starts() const
    {
        std::vector<size_t> out{0};
        for (auto& l: leaves()) {
            out.push_back(out.back() + l.size());
        }
        return out;
    }

    size_t height() const { return ctr_->tree_height(); }

    // The model's count of each stream.
    std::vector<size_t> model_sizes() const
    {
        std::vector<size_t> out(4);
        for (auto& e: model_) {
            out[e.stream]++;
        }
        out[3] = model_.size();
        return out;
    }

    std::vector<std::string> problems()
    {
        std::vector<std::string> out;
        ctr_->check([&](CheckSeverity, const U8String& msg) {
            out.push_back(msg.to_std_string());
        });
        return out;
    }

    // Everything against the model.
    void verify()
    {
        auto sizes = value_or_throw(ctr_->ctr_sizes());
        auto ms = model_sizes();
        for (size_t s = 0; s < 4; s++) {
            INFO("stream " << s);
            REQUIRE(static_cast<size_t>(sizes[s]) == ms[s]);
        }

        Model all;
        for (auto& l: leaves()) {
            if (model_.size()) {
                REQUIRE(l.size() > 0);  // no empty leaf in a non-empty container
            }
            all.insert(all.end(), l.begin(), l.end());
        }
        REQUIRE(all.size() == model_.size());
        for (size_t c = 0; c < all.size(); c++) {
            if (!(all[c] == model_[c])) {
                INFO("element " << c << ": " << describe(all[c]) << ", the model has " << describe(model_[c]));
                REQUIRE(all[c] == model_[c]);
            }
        }

        auto p = problems();
        std::string text;
        for (auto& s: p) {
            text += s + "\n";
        }
        INFO(text);
        REQUIRE(p.empty());
    }

    // The positions of every stream before structure position `pos`, by the
    // model.
    std::vector<size_t> model_positions(size_t pos) const
    {
        std::vector<size_t> out(4);
        for (size_t c = 0; c < pos && c < model_.size(); c++) {
            out[model_[c].stream]++;
        }
        out[3] = pos;
        return out;
    }

    // An iterator's positions in every stream against the model.
    void check_positions(const Chunk& ii, size_t pos) const
    {
        auto mp = model_positions(pos);
        for (size_t s = 0; s < 4; s++) {
            INFO("position " << pos << ", stream " << s);
            REQUIRE(static_cast<size_t>(ii.iter_global_position(s)) == mp[s]);
        }
    }
};

using Fl  = FlT<TestFL>;
using FlV = FlT<TestFLV>;

}
