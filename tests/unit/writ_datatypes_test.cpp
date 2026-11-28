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

// ADR 0062 R11g: Uid256 and Uid64 as Writ user datatypes.

#include "expected_checks.hpp"
#include <memoria/memoria_core.hpp>
#include <memoria/core/reflection/reflection.hpp>
#include <memoria/core/tools/writ_datatypes.hpp>

#include <logos/writ/binary_codec.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/stringify.hpp>
#include <logos/writ/user_datatype.hpp>

#include <catch2/catch_test_macros.hpp>

using namespace memoria;
namespace lw = logos::writ;

namespace {

// [uid256, uid64, 7]
lw::WritCtr doc_of(const UID256& a, const UID64& b) {
    lw::WritCtr doc = std::move(*lw::WritCtr::make());
    lw::Arena& ar = doc.arena();
    lw::ObjectArray* arr = *lw::ObjectArray::create(ar, 4);
    (void)arr->push_back(memoria::tests::require_ok(writ_uid256(ar, a)), ar);
    (void)arr->push_back(memoria::tests::require_ok(writ_uid64(ar, b)), ar);
    (void)arr->push_back(lw::AnyVal::pod(7, lw::tc::WA_I56), ar);
    lw::AnyVal root;
    root.set_ref(arr);
    doc.set_root(root);
    return doc;
}

lw::AnyVal at(const lw::WritCtr& d, uint64_t i) {
    return reinterpret_cast<const lw::ObjectArray*>(d.root().resolve())->get(i);
}

}

TEST_CASE("UIDs travel through Writ documents", "[writ_datatypes]") {
    // Core init registers both types; a later call is a no-op.
    InitMemoriaCoreExplicit();
    REQUIRE(lw::find_user_datatype(WRIT_UID256_CODE) != nullptr);
    REQUIRE(lw::find_user_datatype(WRIT_UID64_CODE) != nullptr);
    CHECK(lw::find_user_datatype(WRIT_UID256_CODE)->size == 32);
    CHECK(lw::find_user_datatype(WRIT_UID64_CODE)->size == 8);
    register_writ_datatypes();

    const UID256 a = memoria::tests::require_ok(UID256::parse("{1|9c2266cc0913a305603a518103b7ade08a738c8aa22e708f922605f3be3857}"));
    const UID64 b = UID64::from_raw(0x7f00);
    lw::WritCtr d = doc_of(a, b);

    const std::string want = "[@memoria::Uid256 = \"" + a.to_u8().to_std_string()
                           + "\", @memoria::Uid64 = \"" + b.to_u8().to_std_string() + "\", 7]";
    CHECK(lw::stringify(d) == want);

    auto c = lw::compactify(d);
    REQUIRE(c.has_value());
    CHECK(writ_as_uid256(at(*c, 0)) == a);
    CHECK(writ_as_uid64(at(*c, 1)) == b);

    auto enc = lw::binary_encode(d);
    REQUIRE(enc.has_value());
    auto dec = lw::binary_decode(enc->data(), enc->size());
    REQUIRE(dec.has_value());
    CHECK(writ_as_uid256(at(*dec, 0)) == a);
    CHECK(lw::stringify(*dec) == want);

    // Another kind is no UID; one UID kind is not the other.
    CHECK(!writ_as_uid256(at(d, 2)));
    CHECK(!writ_as_uid256(at(d, 1)));
    CHECK(!writ_as_uid64(at(d, 0)));

    // Equality by the bytes, order by UID order.
    UID256 a2 = a;
    a2.atoms()[0] += 1;
    lw::WritCtr same = doc_of(a, b), more = doc_of(a2, b);
    CHECK(lw::writ_equal(at(d, 0), at(same, 0)));
    CHECK(!lw::writ_equal(at(d, 0), at(more, 0)));
    CHECK(lw::writ_order(at(d, 0), at(more, 0)) == (a < a2 ? -1 : 1));
}
