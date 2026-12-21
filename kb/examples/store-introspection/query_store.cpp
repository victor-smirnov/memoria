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

// kb/store-introspection.md: a store's structure (branches, snapshots,
// containers, the checks of every node) asked with SQL from datascope,
// which opens the store read-only.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/memoria.hpp>

#include <cstdio>
#include <format>
#include <string>

using namespace memoria;

namespace {

using Words = Map<Varchar, Varchar>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

// Runs datascope with `args`; its stdout, or nothing on a failure.
std::string datascope(const std::string& args) {
    const std::string cmd = std::format("'{}' {}", KB_DATASCOPE, args);
    std::string out;
    FILE* p = ::popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    return ::pclose(p) == 0 ? out : std::string{};
}

}

int main() {
    InitMemoriaExplicit();

    // A store with two versions of a map, the second big enough for a tree of
    // more than one level.
    const CtrID words_id = CtrID::make_random();
    auto store = create_memory_store();
    value_or_throw(store->write([&](auto& v1) {
        auto words = create(v1, Words(), words_id);
        for (int i = 0; i < 100; i++) words->upsert_key(std::format("w{:05}", i), "first");
        v1.set_as_master();
    }));

    value_or_throw(store->write([&](auto& v2) {
        auto w2 = find<Words>(v2, words_id);
        for (int i = 100; i < 20000; i++) w2->upsert_key(std::format("w{:05}", i), std::string(40, 'x'));
        v2.set_as_master();
    }));
    store->store("words.mms");

    // One query per line of output (jsonl): the store, the head's container,
    // and the findings of the checks over every node of every snapshot.
    const std::string out = datascope(
        "-f jsonl open s=words.mms"
        " -e \"SELECT kind FROM stores\""
        " -e \"SELECT c.size, c.height > 1 AS multilevel FROM snapshots s JOIN containers c"
        "      ON c.store_id = s.store_id AND c.snapshot_id = s.snapshot_id"
        "      WHERE s.is_head = 1 AND s.branch = 'master' AND c.system_kind IS NULL\""
        " -e \"SELECT count(*) AS findings FROM checks WHERE store_id = 's'\"");
    std::fputs(out.c_str(), stdout);

    const std::string expected =
        "{\"kind\":\"memory\"}\n"
        "{\"size\":20000,\"multilevel\":1}\n"
        "{\"findings\":0}\n";
    if (out != expected) {
        std::fprintf(stderr, "FAILED: datascope's answer differs; expected:\n%s", expected.c_str());
        return 1;
    }
    std::puts("store-introspection: ok");
    return 0;
}
