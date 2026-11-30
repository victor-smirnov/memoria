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

// golden_dump <output dir>: writes typehash.txt, ctrtf.txt, profiles.txt and
// (with reflection) layouts.txt and describe.txt. Exits 1 if the containers and blocks that
// ctr_init registers differ from the instance list in golden_dump.hpp.

#include "golden_dump.hpp"

#include <memoria/memoria_app_init.hpp>
#include <memoria/core/bignum/bigint.hpp>
#include <memoria/profiles/query.hpp>
#include <memoria/generator/enabled.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>

namespace memoria::golden {
namespace {

std::string compiler_line()
{
#if defined(__clang__)
    std::string c = std::format("clang {}.{}.{}", __clang_major__, __clang_minor__, __clang_patchlevel__);
#elif defined(__GNUC__)
    std::string c = std::format("GCC {}.{}.{}", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#else
    std::string c = "unknown compiler";
#endif
    return std::format("# Produced by {}, C++ {}{}.\n", c, __cplusplus,
        MEMORIA_GOLDEN_LAYOUTS ? ", with reflection" : ", without reflection");
}

template <typename T>
void constant(std::string& out, const char* name) {
    out += std::format("  {:<28} {}\n", name, hex(TypeHashV<T>));
}

std::string constants()
{
    std::string out = "Constants\n";
    constant<int8_t>(out, "int8_t");
    constant<uint8_t>(out, "uint8_t");
    constant<int16_t>(out, "int16_t");
    constant<uint16_t>(out, "uint16_t");
    constant<int32_t>(out, "int32_t");
    constant<uint32_t>(out, "uint32_t");
    constant<int64_t>(out, "int64_t");
    constant<uint64_t>(out, "uint64_t");
    constant<float>(out, "float");
    constant<double>(out, "double");
    constant<void>(out, "void");

    constant<TinyInt>(out, "TinyInt");
    constant<UTinyInt>(out, "UTinyInt");
    constant<SmallInt>(out, "SmallInt");
    constant<USmallInt>(out, "USmallInt");
    constant<Integer>(out, "Integer");
    constant<UInteger>(out, "UInteger");
    constant<BigInt>(out, "BigInt");
    constant<UBigInt>(out, "UBigInt");
    constant<Varchar>(out, "Varchar");
    constant<Varbinary>(out, "Varbinary");
    constant<Real>(out, "Real");
    constant<Double>(out, "Double");
    constant<Timestamp>(out, "Timestamp");
    constant<TimestampWithTZ>(out, "TimestampWithTZ");
    constant<Date>(out, "Date");
    constant<Time>(out, "Time");
    constant<TimeWithTZ>(out, "TimeWithTZ");
    constant<Boolean>(out, "Boolean");
    constant<BigDecimal>(out, "BigDecimal");
    constant<Decimal>(out, "Decimal");
    constant<Uid256>(out, "Uid256");
    constant<Uid128>(out, "Uid128");
    constant<Uid64>(out, "Uid64");

    constant<UUID>(out, "UUID");
    constant<UID64>(out, "UID64");
    constant<UID256>(out, "UID256");
    constant<CowBlockID<UID64>>(out, "CowBlockID<UID64>");
    constant<CowBlockID<UID256>>(out, "CowBlockID<UID256>");
    constant<FixedArray<16>>(out, "FixedArray<16>");
    constant<BigInteger>(out, "BigInteger");
    constant<StdString>(out, "StdString");

    constant<CoreApiProfile>(out, "CoreApiProfile");
    constant<CoreApiProfileDT>(out, "CoreApiProfileDT");
    constant<SWMRSnapshotMetadata<CoreApiProfile>>(out, "SWMRSnapshotMetadata<CoreApiProfile>");
    constant<SnapshotMetadataDT<CoreApiProfileDT>>(out, "SnapshotMetadataDT<CoreApiProfileDT>");
    out += "\n";
    return out;
}

// The registry as ctr_init left it: per container, its signature and its
// block type hashes, sorted.
template <typename Profile>
std::string registry(const ProfileDump& d, bool& ok)
{
    auto& store = ProfileMetadataStore<Profile>::global();

    std::map<uint64_t, std::set<uint64_t>> blocks;
    for (const auto& key: store.block_keys()) {
        blocks[key.first].insert(key.second);
    }

    std::map<uint64_t, std::string> signatures;
    for (const auto& [hash, ops]: store.containers()) {
        signatures[hash] = ops->data_type_decl_signature().to_std_string();
    }

    std::string out = std::format("Registry {}\n", d.profile);
    for (const auto& [hash, sig]: signatures) {
        out += std::format("  {} {}\n", hex(hash), sig);
        for (uint64_t b: blocks[hash]) {
            out += std::format("    block {}\n", hex(b));
        }
    }
    out += "\n";

    std::map<uint64_t, std::set<uint64_t>> expected;
    for (const auto& e: d.expected) {
        if (!expected.emplace(e.ctr_hash, std::set<uint64_t>(e.block_hashes.begin(), e.block_hashes.end())).second) {
            std::cerr << "golden_dump: " << d.profile << ": two instances have the container hash " << hex(e.ctr_hash) << "\n";
            ok = false;
        }
    }
    if (expected != blocks || blocks.size() != signatures.size()) {
        std::cerr << "golden_dump: " << d.profile << ": ctr_init registers other containers or blocks than "
                     "the instance list in tests/golden/golden_dump.hpp; update the list to match "
                     "the container registry, memoria/generator/registry.hpp\n";
        ok = false;
    }
    return out;
}

bool write(const std::string& dir, const char* name, const std::string& text)
{
    std::ofstream f(dir + "/" + name, std::ios::binary);
    f << text;
    if (!f) {
        std::cerr << "golden_dump: can't write " << dir << "/" << name << "\n";
        return false;
    }
    return true;
}

}
}

int main(int argc, char** argv)
{
    using namespace memoria;
    using namespace memoria::golden;

    if (argc != 2) {
        std::cerr << "usage: golden_dump <output dir>\n";
        return 2;
    }
    const std::string dir = argv[1];

    InitMemoriaExplicit();

    const std::string header = compiler_line();
    std::string typehash = header + constants();
    std::string ctrtf = header;
    std::string layouts = header;
    std::string describe = header;
    std::string reg;
    bool ok = true;

    auto add = [&]<typename Profile>(ProfileDump d) {
        typehash += d.typehash;
        ctrtf += d.ctrtf;
        layouts += d.layouts;
        describe += d.describe;
        reg += registry<Profile>(d, ok);
    };

    if constexpr (generator::profile_enabled<CowProfile>) {
        add.template operator()<CowProfile>(dump_cow_profile());
    }
    if constexpr (generator::profile_enabled<CowLiteProfile>) {
        add.template operator()<CowLiteProfile>(dump_cow_lite_profile());
    }
    if constexpr (generator::profile_enabled<NoCowProfile>) {
        add.template operator()<NoCowProfile>(dump_no_cow_profile());
    }

    typehash += reg;

    ok = write(dir, "typehash.txt", typehash) && ok;
    ok = write(dir, "ctrtf.txt", ctrtf) && ok;
    // The profile descriptions as the queries see them (memoria/profiles).
    constexpr std::string_view profiles = memoria::profiles::describe_registry();
    ok = write(dir, "profiles.txt", header + std::string(profiles)) && ok;
    if (MEMORIA_GOLDEN_LAYOUTS) {
        ok = write(dir, "layouts.txt", layouts) && ok;
        // What the container factory made of every container (bt::describe).
        ok = write(dir, "describe.txt", describe) && ok;
        // The standard rides and their lowering (bt::rides::describe).
        ok = write(dir, "rides.txt", header + dump_rides()) && ok;
    }
    return ok ? 0 : 1;
}
