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

// Writ documents in Multimap<BigInt, UTinyInt> (multimap_writ.hpp) against a
// model of their images: documents of every size, from a few bytes to more
// than a megabyte over hundreds of leaves, read in place from a leaf or
// copied out, in every store.

#include "model_driver.hpp"
#include "tree_aim.hpp"

#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/multimap/multimap_writ.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/tools/writ_keys.hpp>

#include <logos/writ/stringify.hpp>
#include <logos/writ/type_codes.hpp>
#include <logos/writ/view.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>

namespace memoria::tests::model {
namespace {

using Image = std::vector<uint8_t>;
namespace writ = logos::writ;

template <typename T>
T ok(logos::expected<T>&& r, const char* what)
{
    if (!r) {
        panic("Writ: {}: {}", what, r.error());
    }
    return std::move(*r);
}

inline void ok(logos::expected<void>&& r, const char* what)
{
    if (!r) {
        panic("Writ: {}: {}", what, r.error());
    }
}

// A document of about `size` bytes, made from `seed`: maps (by name and tiny),
// arrays, strings, integers inline and boxed, floats, booleans, nulls and
// Memoria's UIDs, nested. Built in chunks of 4 KiB: a large one is in many
// (writ_image() compactifies it).
class DocMaker {
    writ::WritCtr doc_;
    Rng rng_;
    size_t target_;

    size_t used() const { return doc_.arena().total_used(); }

    writ::AnyVal scalar()
    {
        switch (rng_(9)) {
            case 0: return writ::AnyVal::null();
            case 1: return writ::AnyVal::pod(rng_.coin(0.5) ? 1 : 0, uint8_t(writ::tc::WA_BOOL));
            case 2: return ok(doc_.make_int(static_cast<int64_t>(rng_(1000)) - 500), "make_int");
            case 3: return ok(doc_.make_int(static_cast<int64_t>(rng_(~0ull >> 1)) * (rng_.coin(0.5) ? 1 : -1)), "make_int");
            case 4: return ok(doc_.make_f64(static_cast<double>(rng_(1000000)) / 7.0), "make_f64");
            case 5: {
                // Random, of the types a UID256 has (UID256::make_random()).
                UID256 uid;
                for (size_t c = 0; c < UID256::NUM_ATOMS; c++) {
                    uid.set_atom(c, rng_(~0ull));
                }
                uid.set_type(static_cast<UID256::Type>(1 + rng_(3)));
                return ok(writ_uid256(doc_.arena(), uid), "writ_uid256");
            }
            case 6: return ok(writ_uid64(doc_.arena(), UID64(rng_(1ull << 56), rng_(256))), "writ_uid64");
            default: return string(rng_.coin(0.9) ? rng_(40) : rng_(8000));
        }
    }

    writ::AnyVal string(size_t len)
    {
        std::string s(len, ' ');
        for (auto& c: s) {
            c = static_cast<char>('a' + rng_(26));
        }
        return ok(doc_.make_string(s), "make_string").to_anyval();
    }

    // A value with about `budget` bytes in it.
    writ::AnyVal value(size_t depth, size_t budget)
    {
        if (depth == 0 || budget < 64 || rng_.coin(0.4)) {
            return scalar();
        }
        const size_t start = used();
        auto more = [&]{ return used() - start < budget; };
        size_t children = 0;
        auto child_budget = [&]{ return budget / (2 + rng_(6)); };

        switch (rng_(3)) {
            case 0: {
                auto arr = ok(doc_.make_array(4), "make_array");
                while (more() && children++ < 4096) {
                    ok(arr.push_back(value(depth - 1, child_budget())), "push_back");
                }
                return arr.to_anyval();
            }
            case 1: {
                auto map = ok(doc_.make_object_map(8), "make_object_map");
                while (more() && children < 4096) {
                    ok(map.put("k" + std::to_string(children++), value(depth - 1, child_budget())), "put");
                }
                return map.to_anyval();
            }
            default: {
                // A tiny map holds as many fields as it is made for.
                const uint64_t cap = 1 + rng_(16);
                auto map = ok(doc_.make_tiny_map_view(cap), "make_tiny_map_view");
                while (more() && children < cap) {
                    ok(map.put(static_cast<uint8_t>(children++), value(depth - 1, child_budget())), "put");
                }
                return map.to_anyval();
            }
        }
    }

public:
    DocMaker(uint64_t seed, size_t size):
        doc_(ok(writ::WritCtr::make(4096), "make")), rng_(seed), target_(size)
    {}

    writ::WritCtr make()
    {
        auto root = ok(doc_.make_object_map(8), "make_object_map");
        doc_.set_root(root.to_anyval());
        size_t n = 0;
        while (used() < target_) {
            size_t left = target_ - used();
            ok(root.put("e" + std::to_string(n++), value(1 + rng_(4), std::min(left, 1 + rng_(left)))), "put");
        }
        return std::move(doc_);
    }
};

writ::WritCtr make_doc(uint64_t seed, size_t size)
{
    return DocMaker(seed, size).make();
}

Image image_of(const writ::WritCtr& doc)
{
    auto image = ok(writ_image(doc), "writ_image");
    auto bytes = writ_image_bytes(image);
    return Image(bytes.begin(), bytes.end());
}

// Operations:
//   put(key, seed, size)  writ_upsert: the document of seed, about size bytes
//   rk(key)               remove(key)
//   ra(from, to)          remove_all(from, to)
//   cyc                   commit and reopen
template <typename> struct DocsTypes;
template <typename K, typename V>
struct DocsTypes<Multimap<K, V>> {
    using Ctr = Multimap<K, V>;
    using Key = K;
    using Value = V;
    static constexpr bool IsMap = false;
    static Ctr name() { return Ctr(); }
};
template <typename K>
struct DocsTypes<Map<K, WritDoc>> {
    using Ctr = Map<K, WritDoc>;
    using Key = K;
    using Value = WritDoc;
    static constexpr bool IsMap = true;
    static Ctr name() { return Ctr(); }
};

template <typename T>
T ok_e(Expected<T>&& r, const char* what)
{
    if (!r) {
        panic("{}: {}", what, r.error());
    }
    return std::move(*r);
}

// Map<WritKey, WritDoc> of keys declared DT: the model's key k is the Writ
// value of k in DT (keyed_value()), in the same order.
template <typename DT> struct WritKeyed {};
template <typename DT>
struct DocsTypes<WritKeyed<DT>> {
    using Ctr = Map<WritKey, WritDoc>;
    using Key = WritKey;
    using Value = WritDoc;
    using KeyDT = DT;
    static constexpr bool IsMap = true;
    static Ctr name() { return Ctr(WritKey::of<DT>(), WritDoc{}); }
};

// Multimap<WritKey, UBigInt> of keys declared DT: documents of any size
// under Writ keys.
template <typename DT> struct WritKeyedMultimap {};
template <typename DT>
struct DocsTypes<WritKeyedMultimap<DT>> {
    using Ctr = Multimap<WritKey, UBigInt>;
    using Key = WritKey;
    using Value = UBigInt;
    using KeyDT = DT;
    static constexpr bool IsMap = false;
    static Ctr name() { return Ctr(WritKey::of<DT>(), UBigInt{}); }
};

// The Writ value of the model's key `k` in DT: an integer, a double, a
// string of its digits, zero-padded.
template <typename DT>
writ::AnyVal keyed_value(writ::WritCtr& doc, int64_t k)
{
    if constexpr (std::is_same_v<DT, Double>) {
        return ok_e(memoria::detail::dt_make_f64(doc.arena(), static_cast<double>(k) + 0.5), "a double");
    }
    else if constexpr (std::is_same_v<DT, Varchar>) {
        return ok_e(memoria::detail::dt_make_str(doc.arena(), fmt::format("key{:012}", k)), "a string");
    }
    else {
        return ok_e(memoria::detail::dt_make_int(doc.arena(), k), "an integer");
    }
}

template <typename DocsT>
class WritDocsHarness: public CtrHarness<typename DocsTypes<DocsT>::Ctr> {
    using Base = CtrHarness<typename DocsTypes<DocsT>::Ctr>;
    using Base::trace;
    using Base::ctr;
    using Base::refresh;
    using Base::cycle;
    using KeyT = DTTViewType<typename DocsTypes<DocsT>::Key>;
    static constexpr bool IsWritKey = std::is_same_v<typename DocsTypes<DocsT>::Key, WritKey>;
    // A Map (BTSS): a document in one leaf, larger ones refused.
    static constexpr bool IsMap = DocsTypes<DocsT>::IsMap;
    // Words: an image in one leaf is always 8-aligned there.
    static constexpr bool Words = IsMap || std::is_same_v<typename DocsTypes<DocsT>::Value, UBigInt>;

    std::map<int64_t, Image> m;
    size_t in_place_{};
    size_t copied_{};
    size_t refused_{};

public:
    WritDocsHarness(Trace& t, StoreKind k, const std::string& test, int32_t block):
        Base(t, k, test, 31, block, 0, DocsTypes<DocsT>::name())
    {
        refresh(0);
    }

    // The container's key of the model's key `k`.
    auto key_of(int64_t k)
    {
        if constexpr (IsWritKey) {
            using DT = typename DocsTypes<DocsT>::KeyDT;
            auto doc = ok(writ::WritCtr::make(256), "a document");
            auto image = writ_key_image(datatype_of<DT>(), keyed_value<DT>(doc, k));
            if (!image) {
                panic("writ_key_image: {}", image.error());
            }
            return std::move(*image);
        }
        else {
            return KeyT(k);
        }
    }

    ~WritDocsHarness() override
    {
        if (env_u64("MEMORIA_MODEL_VERBOSE", 0)) {
            std::cout << "documents read in place: " << in_place_ << ", copied: " << copied_
                      << ", refused: " << refused_ << std::endl;
        }
    }

    size_t size() override { return m.size(); }

    int count_arg(const std::string& kind) const override {
        return kind == "put" ? 2 : -1;
    }

    // The size of the container's leaves (Map: a larger document is
    // refused).
    size_t leaf_size() const {
        return static_cast<size_t>(std::max<int32_t>(ctr->get_new_block_size(), 512));
    }

    // Sizes: most below a leaf, some over a few leaves, a few over hundreds.
    // A Map: most below a leaf, some about it, a few well over it.
    uint64_t doc_size(Rng& rng)
    {
        uint64_t r = rng(100);
        if constexpr (IsMap) {
            uint64_t leaf = leaf_size();
            if (r < 70) return rng.in(1, leaf / 8);
            if (r < 92) return rng.in(leaf / 8, 2 * leaf);
            return rng.in(2 * leaf, 16 * leaf);
        }
        if (r < 55) return rng.in(8, 400);
        if (r < 85) return rng.in(400, 16 * 1024);
        if (r < 97) return rng.in(16 * 1024, 200 * 1024);
        return rng.in(200 * 1024, 1500 * 1024);
    }

    int64_t some_key(Rng& rng)
    {
        if (m.empty() || rng.coin(0.3)) {
            return static_cast<int64_t>(rng(4 * (m.size() + 8)));
        }
        auto ii = m.begin();
        std::advance(ii, static_cast<ptrdiff_t>(rng(m.size())));
        return ii->first;
    }

    Op generate(Rng& rng, Phase phase) override
    {
        uint64_t r = rng(100);
        auto put = [&]{ return Op("put", {static_cast<uint64_t>(some_key(rng)), rng(1ull << 32), doc_size(rng)}); };
        switch (phase) {
            case Phase::grow:
                // A Map: a leaf holds a few documents, a root leaf (of the
                // store's default size) more; new keys grow the tree.
                if (IsMap && r < 50) {
                    int64_t key = m.empty() ? 0 : m.rbegin()->first + 1 + static_cast<int64_t>(rng(4));
                    return Op("put", {static_cast<uint64_t>(key), rng(1ull << 32), doc_size(rng)});
                }
                if (r < 90) return put();
                if (r < 95) return Op("rk", {static_cast<uint64_t>(some_key(rng))});
                return Op("cyc");
            case Phase::churn:
            case Phase::tail:
                if (r < 50) return put();
                if (r < 80) return Op("rk", {static_cast<uint64_t>(some_key(rng))});
                if (r < 88) {
                    uint64_t k1 = some_key(rng), k2 = some_key(rng);
                    return Op("ra", {std::min(k1, k2), std::max(k1, k2) + rng(3)});
                }
                return Op("cyc");
            case Phase::drain:
                if (r < 30) {
                    uint64_t k1 = some_key(rng);
                    return Op("ra", {k1, k1 + rng(4 * (m.size() + 1))});
                }
                if (r < 90) return Op("rk", {static_cast<uint64_t>(some_key(rng))});
                if (r < 95) return put();
                return Op("cyc");
            case Phase::clear:
                return Op("ra", {0, m.empty() ? 1 : static_cast<uint64_t>(m.rbegin()->first) + 1});
        }
        return Op("cyc");
    }

    void apply(const Op& op) override
    {
        if (op.kind == "put") {
            int64_t key = static_cast<int64_t>(op.arg(0));
            auto doc = make_doc(op.arg(1), op.arg(2));
            Image image = image_of(doc);
            auto updated = writ_upsert(*ctr, key_of(key), doc);
            if constexpr (IsMap) {
                // A document over a leaf is refused, one of a quarter of a
                // leaf is not; between, the leaf's structures decide.
                // Refused, nothing changes, the snapshot stays usable.
                size_t leaf = leaf_size();
                if (!updated) {
                    std::string error = fmt::format("{}", updated.error());
                    trace.expect(error.find("does not fit a leaf") != std::string::npos,
                                 "writ_upsert: " + error);
                    trace.expect(image.size() + 64 > leaf / 4,
                                 "a document of " + std::to_string(image.size()) + " bytes refused, leaves of "
                                 + std::to_string(leaf));
                    refused_++;
                    check_doc(key, "a document refused");
                    refresh(m.size());
                    return;
                }
                trace.expect(image.size() <= leaf,
                             "a document of " + std::to_string(image.size()) + " bytes in a leaf of "
                             + std::to_string(leaf));
            }
            if (!updated) {
                trace.fail("writ_upsert: " + fmt::format("{}", updated.error()));
            }
            trace.expect_eq(*updated, m.count(key) > 0, "writ_upsert's result");
            m[key] = std::move(image);
            check_doc(key, "the document put");
        }
        else if (op.kind == "rk") {
            int64_t key = static_cast<int64_t>(op.arg(0));
            bool removed;
            if constexpr (IsMap) {
                removed = ctr->remove_key(key_of(key));
            }
            else {
                removed = ctr->remove(key_of(key));
            }
            trace.expect_eq(removed, m.erase(key) > 0, "remove's result");
            check_doc(key, "the key removed");
        }
        else if (op.kind == "ra") {
            int64_t from = static_cast<int64_t>(op.arg(0));
            int64_t to = static_cast<int64_t>(std::max(op.arg(0), op.arg(1)));
            if constexpr (IsMap) {
                // A Map removes by positions: the keys' range is theirs.
                auto ii = ctr->find(key_of(from));
                auto start = ii->entry_offset();
                auto end = start + static_cast<decltype(start)>(std::distance(m.lower_bound(from), m.lower_bound(to)));
                ctr->remove(start, end);
            }
            else {
                ctr->remove_all(key_of(from), key_of(to));
            }
            m.erase(m.lower_bound(from), m.lower_bound(to));
        }
        else if (op.kind == "cyc") {
            cycle();
        }
        refresh(m.size());
    }

    // The document under `key` against the model: the same image, and
    // loaded it reads as the model's.
    void check_doc(int64_t key, const std::string& w, bool text = false)
    {
        std::string wk = w + ": key " + std::to_string(key);
        WritRead how;
        auto doc = writ_find(*ctr, key_of(key), &how);
        if (!doc) {
            trace.fail(wk + ": writ_find: " + fmt::format("{}", doc.error()));
            return;
        }

        auto ii = m.find(key);
        if (ii == m.end()) {
            trace.expect(!doc->has_value(), wk + ": a document of a key not in the model");
            return;
        }
        if (!doc->has_value()) {
            trace.fail(wk + ": no document, the model has " + std::to_string(ii->second.size()) + " bytes");
            return;
        }

        const writ::WritCtr& d = **doc;
        (how == WritRead::IN_PLACE ? in_place_ : copied_)++;
        if constexpr (IsMap) {
            trace.expect(how == WritRead::IN_PLACE, wk + ": a document in a Map is copied");
        }
        else if (Words && how == WritRead::COPIED) {
            auto vv = ctr->find_key(key_of(key))->values_chunk();
            trace.expect(vv->values().size() < vv->size(), wk + ": a document in one leaf of words is copied");
        }

        std::span<const uint8_t> bytes = writ_image_bytes(d);
        trace.expect_eq(bytes.size(), ii->second.size(), wk + ": the image's size");
        trace.expect(std::equal(bytes.begin(), bytes.end(), ii->second.begin(), ii->second.end()),
                     wk + ": the image differs");

        if (text) {
            auto expected = ok(writ_load_image(ii->second), "writ_load_image");
            trace.expect(writ::stringify(d) == writ::stringify(expected), wk + ": the document reads differently");
        }
    }

    void queries(Rng& rng, size_t n) override
    {
        for (size_t c = 0; c < n; c++) {
            check_doc(some_key(rng), "query", rng.coin(0.1));
        }
    }

    void full() override
    {
        trace.expect_eq(static_cast<size_t>(ctr->size()), m.size(), "the keys");
        for (const auto& [key, image]: m) {
            check_doc(key, "full check");
        }
        check_tree(trace, ctr);
    }
};

template <typename DocsT>
void writ_docs_test(StoreKind kind, const std::string& test, uint64_t seed0)
{
    Plan plan;
    // A Map's leaves hold a few documents each, its keys are a few hundred.
    plan.height = DocsTypes<DocsT>::IsMap ? 2 : 3;
    plan.grow_limit = 300;
    plan.churn = 300;
    plan.cycles = 2;
    plan.tail = 100;
    plan.drain_limit = 60;
    plan.queries = 2;
    model_test(test, seed0, plan, [=](Trace& trace) {
        return std::make_unique<WritDocsHarness<DocsT>>(trace, kind, test, 2048);
    });
}

// Images as 64-bit words.
using WordDocs = Multimap<UBigInt, UBigInt>;
// As bytes: an image in one leaf may be out of alignment there, and copied.
using ByteDocs = Multimap<BigInt, UTinyInt>;
// A Map (BTSS): a document in one leaf.
using MapDocs = Map<BigInt, WritDoc>;

}

TEST_CASE("model.writ.multimap.memory") {
    writ_docs_test<WordDocs>(StoreKind::memory, "model.writ.multimap.memory", 7001);
}

TEST_CASE("model.writ.multimap.swmr") {
    writ_docs_test<WordDocs>(StoreKind::swmr, "model.writ.multimap.swmr", 7002);
}

TEST_CASE("model.writ.multimap.cow") {
    writ_docs_test<WordDocs>(StoreKind::cow, "model.writ.multimap.cow", 7003);
}

TEST_CASE("model.writ.multimap.lmdb") {
    writ_docs_test<WordDocs>(StoreKind::lmdb, "model.writ.multimap.lmdb", 7004);
}

TEST_CASE("model.writ.multimap_bytes.memory") {
    writ_docs_test<ByteDocs>(StoreKind::memory, "model.writ.multimap_bytes.memory", 7005);
}

// Writ keys: Map<WritKey, WritDoc> of integer, double and string keys.
TEST_CASE("model.writ.keys.memory") {
    writ_docs_test<WritKeyed<BigInt>>(StoreKind::memory, "model.writ.keys.memory", 7021);
    writ_docs_test<WritKeyed<Varchar>>(StoreKind::memory, "model.writ.keys.memory", 7022);
    writ_docs_test<WritKeyed<Double>>(StoreKind::memory, "model.writ.keys.memory", 7023);
}

TEST_CASE("model.writ.keys.swmr") {
    writ_docs_test<WritKeyed<Varchar>>(StoreKind::swmr, "model.writ.keys.swmr", 7024);
}

TEST_CASE("model.writ.keys.cow") {
    writ_docs_test<WritKeyed<BigInt>>(StoreKind::cow, "model.writ.keys.cow", 7025);
}

// Writ keys in a Multimap (BTFL): Multimap<WritKey, UBigInt>.
TEST_CASE("model.writ.keys.multimap.memory") {
    writ_docs_test<WritKeyedMultimap<Varchar>>(StoreKind::memory, "model.writ.keys.multimap.memory", 7026);
    writ_docs_test<WritKeyedMultimap<Double>>(StoreKind::memory, "model.writ.keys.multimap.memory", 7027);
}

TEST_CASE("model.writ.keys.multimap.swmr") {
    writ_docs_test<WritKeyedMultimap<BigInt>>(StoreKind::swmr, "model.writ.keys.multimap.swmr", 7028);
}

TEST_CASE("model.writ.map.memory") {
    writ_docs_test<MapDocs>(StoreKind::memory, "model.writ.map.memory", 7011);
}

TEST_CASE("model.writ.map.swmr") {
    writ_docs_test<MapDocs>(StoreKind::swmr, "model.writ.map.swmr", 7012);
}

TEST_CASE("model.writ.map.cow") {
    writ_docs_test<MapDocs>(StoreKind::cow, "model.writ.map.cow", 7013);
}

TEST_CASE("model.writ.map.lmdb") {
    writ_docs_test<MapDocs>(StoreKind::lmdb, "model.writ.map.lmdb", 7014);
}

// A document replaced by one of another size: a variable-size value of
// 64-bit words was resized by its words, not bytes (PDTDimension::
// resize_row(), resize_block()): the leaf's data was cut short.
TEST_CASE("model.regress.writ_map_resize") {
    run_seeds("model.regress.writ_map_resize", 7011, [&](Trace& trace, Rng&) {
        Plan plan;
        WritDocsHarness<MapDocs> h(trace, StoreKind::memory, "model.regress.writ_map_resize", 2048);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops("put(20,16392097,1);put(20,1953385161,328)"));
        h.cleanup();
    });
}

// Large entries: a leaf of one entry split in a half left an empty leaf in
// the tree, and the entry went next to the large one, where it did not
// fit; a root leaf has less room than a leaf for the first entry
// (ctr_make_room_for_entry()).
TEST_CASE("model.regress.writ_map_large_entries") {
    run_seeds("model.regress.writ_map_large_entries", 7013, [&](Trace& trace, Rng&) {
        Plan plan;
        WritDocsHarness<MapDocs> h(trace, StoreKind::cow, "model.regress.writ_map_large_entries", 2048);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops("put(30,1312307971,3729);put(7,2301296910,415);put(38,2444495797,775);"
                           "put(1,653188400,3001);put(25,2273185319,437)"));
        h.cleanup();
    });
    run_seeds("model.regress.writ_map_large_entries", 7012, [&](Trace& trace, Rng&) {
        Plan plan;
        WritDocsHarness<MapDocs> h(trace, StoreKind::swmr, "model.regress.writ_map_large_entries", 2048);
        Runner r(trace, h, trace.seed(), plan);
        r.replay(parse_ops("put(10,1997568104,443);put(18,1076986540,1);put(22,1737420669,1023);put(37,823797695,1)"));
        h.cleanup();
    });
}

// An image that is not a document's is refused: cut short, with a Ref out
// of it, with a datatype that is not registered.
TEST_CASE("model.writ.images") {
    run_seeds("model.writ.images", 1, [&](Trace& trace, Rng&) {
        auto doc = make_doc(5, 3000);
        Image image = image_of(doc);
        trace.expect(bool(writ_check_image(image)), "a document's image is refused");

        Image cut(image.begin(), image.begin() + static_cast<ptrdiff_t>(image.size() / 2));
        trace.expect(!writ_check_image(cut), "half an image is taken");

        Image odd = image;
        odd.pop_back();
        trace.expect(!writ_check_image(odd), "an image of a size not whole words is taken");

        Image wild = image;
        for (size_t c = 8; c + 8 <= wild.size(); c += 64) {
            uint64_t w;
            std::memcpy(&w, wild.data() + c, 8);
            w ^= 0x7fff0000ull;
            std::memcpy(wild.data() + c, &w, 8);
        }
        trace.expect(!writ_check_image(wild), "an image with words changed is taken");

        // A UID256 of a type it does not have: its text would panic.
        {
            auto bad = ok(writ::WritCtr::make(256), "make");
            UID256 uid;
            uid.set_atom(0, 1);
            uid.set_type(static_cast<UID256::Type>(36));
            bad.set_root(ok(writ_uid256(bad.arena(), uid), "writ_uid256"));
            // Refused when its image is made (Q-R18: writ_image() checks it).
            trace.expect(!writ_image(bad), "a UID256 of an unknown type is taken");
        }
    });
}

}
