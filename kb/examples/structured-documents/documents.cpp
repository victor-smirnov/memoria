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

// kb/structured-documents.md: Writ documents as values. Small ones in a
// Map<BigInt, WritDoc> (one leaf each, read in place); one larger than a
// leaf refused there, before any change; any size in a Multimap<UBigInt,
// UBigInt>, over as many leaves as it takes.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/multimap/multimap_writ.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <logos/writ/text_parser.hpp>
#include <logos/writ/view.hpp>

#include <cstdio>
#include <format>
#include <string>

using namespace memoria;
namespace writ = logos::writ;

namespace {

using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Docs = Map<BigInt, WritDoc>;
using BigDocs = Multimap<UBigInt, UBigInt>;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        failures++;
    }
}

writ::WritCtr parse(const std::string& text) {
    auto doc = writ::text_parse(text);
    if (!doc) {
        std::fprintf(stderr, "a document does not parse\n");
        std::exit(1);
    }
    return std::move(*doc);
}

// A document of `n` numbers: about 8n bytes and more.
writ::WritCtr numbers(int n) {
    std::string text = "{ kind: \"series\", values: [";
    for (int i = 0; i < n; i++) text += std::format("{}{}", i ? ", " : "", i * 3);
    return parse(text + "] }");
}

std::string field(const writ::WritCtr& doc, const char* name) {
    auto v = doc.root_object().get(name);
    auto s = v ? v->as_str() : std::nullopt;
    return s ? std::string(*s) : std::string{};
}

}

int main() {
    InitMemoriaExplicit();

    auto store = create_memory_store();
    value_or_throw(store->write([&](auto& snp) {

        // Small documents under integer keys: a Map, one leaf a value.
        auto docs = create(snp, Docs(), CtrID::make_random());
        auto order = parse(R"({ // a comment is part of Writ text
            title: "order 1", customer: "ACME", lines: [{ sku: "A-1", qty: 2 }, { sku: "B-7", qty: 1 }] })");
        expect(writ_upsert(*docs, 1, order).has_value(), "a small document goes in a Map");

        WritRead how{};
        auto found = writ_find(*docs, 1, &how);
        expect(found && *found && field(**found, "customer") == "ACME", "the document reads back");
        expect(how == WritRead::IN_PLACE, "a Map's document is read in place, no copy");

        // A document larger than a leaf: refused before any change, the
        // snapshot stays usable.
        auto big = numbers(200000);
        auto refused = writ_upsert(*docs, 2, big);
        expect(!refused, "a document larger than a leaf is refused by a Map");
        expect(docs->size() == 1, "the refusal changed nothing");

        // Any size: a Multimap, the image over as many leaves as it takes.
        auto big_docs = create(snp, BigDocs(), CtrID::make_random());
        expect(writ_upsert(*big_docs, 7, big).has_value(), "a large document goes in a Multimap");
        auto series = writ_find(*big_docs, 7, &how);
        expect(series && *series && field(**series, "kind") == "series", "the large document reads back");
        expect(how == WritRead::COPIED, "a document over several leaves is copied out to be read");
        auto values = (**series).root_object().get("values");
        expect(values && values->size() == 200000 && values->at(199999)->as_i64() == 599997, "its values are whole");

    }));
    if (failures == 0) std::puts("structured-documents: ok");
    return failures == 0 ? 0 : 1;
}
