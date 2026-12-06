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

// ADR 0062 R11g: Uid256 and Uid64 as Writ user datatypes (writ_datatypes.hpp).

#include <memoria/core/tools/writ_datatypes.hpp>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/error.hpp>

#include <logos/writ/type_tag.hpp>

#include <cstring>
#include <type_traits>

namespace memoria {

namespace {

static_assert(sizeof(UID256) == 32 && std::is_trivially_copyable_v<UID256>);
static_assert(sizeof(UID64) == 8 && std::is_trivially_copyable_v<UID64>);
static_assert(sizeof(UUID) == 16 && std::is_trivially_copyable_v<UUID>);

template <typename UID>
UID load(const uint8_t* v) { UID u; std::memcpy(&u, v, sizeof(UID)); return u; }

template <typename UID>
void uid_text(const uint8_t* v, std::string& out) { out += load<UID>(v).to_u8().to_std_string(); }

template <typename UID>
int uid_compare(const uint8_t* a, const uint8_t* b) {
    UID x = load<UID>(a), y = load<UID>(b);
    return x < y ? -1 : (y < x ? 1 : 0);
}

// A UID256 read from a document: a type it has (its text panics for
// another), and an empty one (TYPE0) all zero.
const char* uid256_check(const uint8_t* v)
{
    UID256 uid = load<UID256>(v);
    if (uid.type() > UID256::Type::TYPE3) {
        return "a UID256 of an unknown type";
    }
    if (uid.type() == UID256::Type::TYPE0 && uid != UID256{}) {
        return "an empty UID256 (TYPE0) with bits set";
    }
    return nullptr;
}

// The temporal types: an int64, ordered as integers.
void int64_text(const uint8_t* v, std::string& out) { out += std::to_string(load<int64_t>(v)); }

void interval_text(const uint8_t* v, std::string& out)
{
    int64_t us;
    int32_t days, months;
    std::memcpy(&us, v, 8);
    std::memcpy(&days, v + 8, 4);
    std::memcpy(&months, v + 12, 4);
    out += std::to_string(months) + " mons " + std::to_string(days) + " days " + std::to_string(us) + " us";
}

int interval_compare(const uint8_t* a, const uint8_t* b) {
    const __int128 x = detail::dt_interval_span(a), y = detail::dt_interval_span(b);
    return x < y ? -1 : (y < x ? 1 : 0);
}

int int64_compare(const uint8_t* a, const uint8_t* b) {
    int64_t x = load<int64_t>(a), y = load<int64_t>(b);
    return x < y ? -1 : (y < x ? 1 : 0);
}

template <typename UID>
std::optional<UID> as_uid(logos::writ::AnyVal v, uint64_t code) {
    if (!v.is_ref()) return std::nullopt;
    const uint8_t* p = v.resolve();
    if (logos::writ::TypeTag::read_before(p).type_code() != code) return std::nullopt;
    return load<UID>(p);
}

template <typename UID>
Expected<logos::writ::AnyVal> make(logos::writ::Arena& arena, uint64_t code, const UID& uid) {
    return logos::writ::new_user_value(arena, code, &uid);
}

}

// Called from InitTypeReflections; a second call finds both registered.
void register_writ_datatypes() {
    using logos::writ::UserDatatype;
    using logos::writ::find_user_datatype;
    const UserDatatype types[] = {
        {.code = WRIT_UID256_CODE, .name = "memoria::Uid256", .size = 32,
         .to_text = uid_text<UID256>, .check = uid256_check, .compare = uid_compare<UID256>},
        {.code = WRIT_UID64_CODE, .name = "memoria::Uid64", .size = 8,
         .to_text = uid_text<UID64>, .compare = uid_compare<UID64>},
        {.code = WritUserCode<UUID>, .name = "memoria::UUID", .size = 16,
         .to_text = uid_text<UUID>, .compare = uid_compare<UUID>},
        {.code = WritUserCode<Timestamp>, .name = "memoria::Timestamp", .size = 8,
         .to_text = int64_text, .compare = int64_compare},
        {.code = WritUserCode<TimestampWithTZ>, .name = "memoria::TimestampWithTZ", .size = 8,
         .to_text = int64_text, .compare = int64_compare},
        {.code = WritUserCode<Date>, .name = "memoria::Date", .size = 8,
         .to_text = int64_text, .compare = int64_compare},
        {.code = WritUserCode<Time>, .name = "memoria::Time", .size = 8,
         .to_text = int64_text, .compare = int64_compare},
        {.code = WritUserCode<TimeWithTZ>, .name = "memoria::TimeWithTZ", .size = 8,
         .to_text = int64_text, .compare = int64_compare},
        {.code = WritUserCode<Interval>, .name = "memoria::Interval", .size = 16,
         .to_text = interval_text, .compare = interval_compare},
    };
    for (const UserDatatype& dt: types) {
        if (find_user_datatype(dt.code)) continue;
        auto r = logos::writ::register_user_datatype(dt);
        // Fixed types at init: a refusal is a programming error.
        if (!r) panic("can't register Writ datatype {}: {}", dt.name, r.error());
    }
}

Expected<logos::writ::AnyVal> writ_uid256(logos::writ::Arena& arena, const UID256& uid) { return make(arena, WRIT_UID256_CODE, uid); }
Expected<logos::writ::AnyVal> writ_uid64(logos::writ::Arena& arena, const UID64& uid) { return make(arena, WRIT_UID64_CODE, uid); }

std::optional<UID256> writ_as_uid256(logos::writ::AnyVal v) { return as_uid<UID256>(v, WRIT_UID256_CODE); }
std::optional<UID64> writ_as_uid64(logos::writ::AnyVal v) { return as_uid<UID64>(v, WRIT_UID64_CODE); }

}
