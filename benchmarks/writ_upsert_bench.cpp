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

// writ_upsert of documents into a Map<BigInt, WritDoc> (review M-R16, the
// arena's dead content): a document as it is (its image the arena, dead
// content included) against one compactified first. An order document, read
// from text and then edited (its status and lines overwritten: dead content).
//
//   writ_upsert_bench [n] [as-is|compact]
//
// With a mode, that mode once inside `q_run` (callgrind
// --toggle-collect=*q_run*), for instructions per document; without, both,
// with the image sizes.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <logos/writ/clone.hpp>
#include <logos/writ/view.hpp>

#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

using namespace memoria;
namespace writ = logos::writ;

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Docs = Map<BigInt, WritDoc>;

template <typename T>
T ok(logos::expected<T>&& r)
{
    if (!r) {
        std::fprintf(stderr, "Writ: an error\n");
        std::exit(1);
    }
    return std::move(*r);
}

// {id, customer, status, lines: [{sku, qty}, {sku, qty}]}, edited: the
// status and the customer overwritten twice (the old strings stay in the
// arena: dead content).
writ::WritCtr order(int i)
{
    auto doc = ok(writ::WritCtr::make(4096));   // one chunk: its image is the arena
    auto root = ok(doc.make_object_map(8));
    auto str = [&](std::string_view s) { return ok(doc.make_string(s)).to_anyval(); };
    (void)root.put("id", ok(doc.make_int(i)));
    (void)root.put("customer", str(std::format("customer {}", i % 97)));
    (void)root.put("status", str("new"));
    auto lines = ok(doc.make_array(2));
    for (int l = 0; l < 2; l++) {
        auto line = ok(doc.make_object_map(2));
        (void)line.put("sku", str(std::format("A-{}", (i + l) % 13)));
        (void)line.put("qty", ok(doc.make_int(l + 1)));
        (void)lines.push_back(line.to_anyval());
    }
    (void)root.put("lines", lines.to_anyval());
    doc.set_root(root.to_anyval());

    (void)root.put("status", str("paid"));
    (void)root.put("status", str("shipped"));
    (void)root.put("customer", str(std::format("customer {} (renamed)", i % 97)));
    (void)root.put("customer", str(std::format("customer {} (renamed again)", i % 97)));
    return doc;
}

__attribute__((noinline)) void q_run(std::vector<writ::WritCtr>& docs, bool compact)
{
    auto store = create_memory_store();
    value_or_throw(store->write([&](auto& snp) {
        auto map = create(snp, Docs(), CtrID::make_random());
        for (size_t i = 0; i < docs.size(); i++) {
            value_or_throw(writ_upsert(*map, static_cast<int64_t>(i), docs[i],
                                       compact ? WritImageMode::COMPACT : WritImageMode::AS_IS));
        }
    }));
}

}

int main(int argc, char** argv)
{
    InitMemoriaExplicit();
    const int n = argc > 1 ? std::atoi(argv[1]) : 10000;
    std::vector<writ::WritCtr> docs;
    for (int i = 0; i < n; i++) docs.push_back(order(i));

    if (argc > 2) {
        q_run(docs, std::string(argv[2]) == "compact");
        return 0;
    }
    size_t raw = 0, live = 0;
    for (auto& d: docs) {
        raw += value_or_throw(writ_image(d)).blob_size();
        live += value_or_throw(writ::compactify(d)).blob_size();
    }
    std::printf("documents %d: image as written %zu bytes per document, compactified %zu\n", n, raw / n, live / n);
    q_run(docs, false);
    q_run(docs, true);
    return 0;
}
