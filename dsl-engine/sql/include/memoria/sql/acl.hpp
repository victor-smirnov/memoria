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

// Privileges (docs/sql-pg-gaps-design.md, G7, R4): PostgreSQL's ACLs. An
// object's list of items (grantee, grantor, privileges, grant options), the
// roles by RID (a rename keeps them), PUBLIC AclPublic; none: the owner's
// defaults (acldefault). A privilege is PostgreSQL's AclMode bit, shown as its
// letter of "arwdDxtXUCTcsAm".

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

namespace priv {
inline constexpr uint32_t insert = 1u << 0, select = 1u << 1, update = 1u << 2, delete_ = 1u << 3, truncate = 1u << 4,
                          references = 1u << 5, trigger = 1u << 6, execute = 1u << 7, usage = 1u << 8, create = 1u << 9,
                          temp = 1u << 10, connect = 1u << 11, set = 1u << 12, alter_system = 1u << 13, maintain = 1u << 14;
}

inline constexpr std::string_view AclLetters = "arwdDxtXUCTcsAm";
inline constexpr uint64_t AclPublic = ~uint64_t(0);

struct AclItem {
    uint64_t grantee{};   // a role's RID (0 the bootstrap superuser); AclPublic
    uint64_t grantor{};
    uint32_t privs{};
    uint32_t grants{};    // the privileges it may grant (a subset of privs)
    bool operator==(const AclItem&) const = default;
};

// An object's ACL (none: its defaults) and its columns' (by attnum; none: no
// privileges of the column's own).
struct Acl {
    std::optional<std::vector<AclItem>> obj;
    std::map<int16_t, std::vector<AclItem>> cols;
    bool empty() const noexcept { return !obj && cols.empty(); }
    bool operator==(const Acl&) const = default;
};

// An object's kind as acldefault's: 'r' a relation, 's' a sequence, 'f' a
// function or procedure, 'l' a language, 'n' a schema, 'T' a type, 'd' a
// database, 'c' a column.
uint32_t acl_all_rights(char kind) noexcept;
std::vector<AclItem> acl_default(char kind, uint64_t owner);

// A privilege's bit by its word as GRANT has it ("select", "temporary", ...; 0 none).
uint32_t priv_of_word(std::string_view word) noexcept;
// The privileges' letters, a '*' after one with its grant option.
std::string acl_mode_text(uint32_t privs, uint32_t grants);
// A privilege's word, upper case (aclexplode's privilege_type).
std::string_view priv_word(uint32_t bit) noexcept;

// An item's text: grantee=privileges/grantor, a role by `name` (PUBLIC: empty);
// a name quoted as an identifier where it needs it (putid).
std::string aclitem_text(const AclItem& a, const std::function<std::string(uint64_t)>& name);

// aclitemin's parse: the grantee's and grantor's names (PUBLIC: empty; no
// grantor: none), the privileges.
struct AclItemParts {
    std::string grantee;
    std::optional<std::string> grantor;
    uint32_t privs{};
    uint32_t grants{};
};
Expected<AclItemParts> split_aclitem(std::string_view text);
// The text checked and made canonical (aclitemin then aclitemout).
Expected<std::string> parse_aclitem_text(std::string_view text);

// aclupdate's ADD and DEL: an item of (grantee, grantor) gets or loses the
// privileges (DEL with `grant_option`: their grant options only); an item
// left with none is removed.
void acl_add(std::vector<AclItem>& acl, uint64_t grantee, uint64_t grantor, uint32_t privs, bool grant_option);
void acl_del(std::vector<AclItem>& acl, uint64_t grantee, uint64_t grantor, uint32_t privs, bool grant_option);

}
