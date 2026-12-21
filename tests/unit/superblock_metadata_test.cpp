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

// SWMR superblock metadata: a Writ document image (ADR 0062 R11e).

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/swmr/common/superblock.hpp>
#include <memoria/core/tools/writ_bridge.hpp>

#include <logos/writ/document.hpp>
#include <logos/writ/view.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <memory>
#include <string>

using namespace memoria;

namespace {

using Superblock = SWMRSuperblock<CowLiteProfile>;

logos::writ::WritCtr branch_doc(const std::string& branch)
{
    auto doc = writ_ok(logos::writ::WritCtr::make(), "make");
    auto map = writ_ok(doc.make_root_tiny_map(1), "map");
    writ_ok(map.put_str(SWMR_METADATA_BRANCH_NAME, branch), "put");
    return doc;
}

std::string read_branch(const Superblock& sb)
{
    auto doc = sb.metadata_doc();
    auto root = doc.root_object();
    REQUIRE(root.is_tiny_map());
    auto name = root.get(SWMR_METADATA_BRANCH_NAME);
    REQUIRE(name);
    auto str = name->as_str();
    REQUIRE(str);
    return std::string(*str);
}

}

TEST_CASE("SWMR superblock metadata: a document survives a round trip", "[superblock]")
{
    auto sb = std::make_unique<Superblock>();
    sb->init_metadata(branch_doc("main"));
    CHECK(read_branch(*sb) == "main");

    // A copy of the raw superblock bytes reads back the same.
    auto copy = std::make_unique<Superblock>();
    std::memcpy(copy.get(), sb.get(), sizeof(Superblock));
    CHECK(read_branch(*copy) == "main");

    // Replacing the metadata leaves no trace of the old document.
    sb->set_metadata_doc(branch_doc("feature/x"));
    CHECK(read_branch(*sb) == "feature/x");
}

TEST_CASE("SWMR superblock metadata: an oversized document is refused", "[superblock]")
{
    auto sb = std::make_unique<Superblock>();
    sb->init_metadata(branch_doc("main"));

    std::string huge(Superblock::METADATA_SIZE, 'x');
    CHECK_THROWS(sb->init_metadata(branch_doc(huge)));

    // The refused document did not overwrite the stored one.
    CHECK(read_branch(*sb) == "main");
}

TEST_CASE("SWMR superblock metadata: a bad length is refused on read", "[superblock]")
{
    auto sb = std::make_unique<Superblock>();
    sb->init_metadata(branch_doc("main"));

    auto area = sb->metadata();
    uint64_t length = 0;
    std::memcpy(area.data(), &length, sizeof(length));
    CHECK_THROWS(sb->metadata_doc());

    length = Superblock::METADATA_SIZE;
    std::memcpy(area.data(), &length, sizeof(length));
    CHECK_THROWS(sb->metadata_doc());
}
