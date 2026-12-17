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

#include <memoria/sql/acl.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql {

Unexpected sql_error(std::string_view state, std::string message);

uint32_t acl_all_rights(char kind) noexcept
{
    using namespace priv;
    switch (kind) {
        case 'r': return insert | select | update | delete_ | truncate | references | trigger | maintain;
        case 's': return usage | select | update;
        case 'f': return execute;
        case 'l': return usage;
        case 'n': return usage | create;
        case 'T': return usage;
        case 'd': return create | temp | connect;
        case 'c': return insert | select | update | references;
        default: return 0;
    }
}

std::vector<AclItem> acl_default(char kind, uint64_t owner)
{
    std::vector<AclItem> r;
    // PUBLIC's: EXECUTE of functions, USAGE of languages and types, TEMP and CONNECT of databases.
    uint32_t pub = 0;
    switch (kind) {
        case 'f': pub = priv::execute; break;
        case 'l': case 'T': pub = priv::usage; break;
        case 'd': pub = priv::temp | priv::connect; break;
        default: break;
    }
    if (kind == 'c') return r;
    if (pub) r.push_back({AclPublic, owner, pub, 0});
    r.push_back({owner, owner, acl_all_rights(kind), 0});
    return r;
}

uint32_t priv_of_word(std::string_view w) noexcept
{
    using namespace priv;
    static constexpr std::pair<std::string_view, uint32_t> words[] = {
        {"insert", insert},   {"select", select},       {"update", update},   {"delete", delete_},
        {"truncate", truncate}, {"references", references}, {"trigger", trigger}, {"execute", execute},
        {"usage", usage},     {"create", create},       {"temporary", temp},  {"temp", temp},
        {"connect", connect}, {"set", set},             {"alter system", alter_system}, {"maintain", maintain}};
    for (const auto& [n, b]: words) {
        if (n == w) return b;
    }
    return 0;
}

std::string_view priv_word(uint32_t bit) noexcept
{
    static constexpr std::string_view words[] = {"INSERT", "SELECT", "UPDATE", "DELETE", "TRUNCATE", "REFERENCES",
                                                 "TRIGGER", "EXECUTE", "USAGE", "CREATE", "TEMPORARY", "CONNECT",
                                                 "SET", "ALTER SYSTEM", "MAINTAIN"};
    for (size_t i = 0; i < std::size(words); i++) {
        if (bit == 1u << i) return words[i];
    }
    return "UNKNOWN";
}

std::string acl_mode_text(uint32_t privs, uint32_t grants)
{
    std::string r;
    for (size_t i = 0; i < AclLetters.size(); i++) {
        if (!(privs >> i & 1)) continue;
        r += AclLetters[i];
        if (grants >> i & 1) r += '*';
    }
    return r;
}

namespace {

// putid: a name quoted when it has other than lower-case letters, digits, '_'.
void put_id(std::string& out, std::string_view n)
{
    bool safe = !n.empty();
    for (char c: n) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || (unsigned char)c >= 0x80)) safe = false;
    }
    if (safe) {
        out += n;
        return;
    }
    out += '"';
    for (char c: n) {
        if (c == '"') out += '"';
        out += c;
    }
    out += '"';
}

// getid: a name, plain or quoted; `at` past it.
std::string get_id(std::string_view s, size_t& at)
{
    std::string r;
    bool quoted = false;
    for (; at < s.size(); at++) {
        const char c = s[at];
        if (c == '"') {
            if (quoted && at + 1 < s.size() && s[at + 1] == '"') {
                r += '"';
                at++;
                continue;
            }
            quoted = !quoted;
            continue;
        }
        if (!quoted && !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'
                         || (unsigned char)c >= 0x80)) {
            break;
        }
        r += c;
    }
    return r;
}

}

std::string aclitem_text(const AclItem& a, const std::function<std::string(uint64_t)>& name)
{
    std::string r;
    if (a.grantee != AclPublic) put_id(r, name(a.grantee));
    r += '=';
    r += acl_mode_text(a.privs, a.grants);
    r += '/';
    put_id(r, name(a.grantor));
    return r;
}

Expected<AclItemParts> split_aclitem(std::string_view s)
{
    AclItemParts p;
    size_t at = 0;
    auto skip = [&] {
        while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n')) at++;
    };
    skip();
    p.grantee = get_id(s, at);
    skip();
    if (at >= s.size() || s[at] != '=') {
        if (p.grantee == "group" || p.grantee == "user") {
            return sql_error("22P02", std::format("unrecognized key word: \"{}\"", p.grantee));
        }
        return sql_error("22P02", "missing \"=\" sign");
    }
    at++;
    for (; at < s.size(); at++) {
        const char c = s[at];
        const auto k = AclLetters.find(c);
        if (k == std::string_view::npos) break;
        p.privs |= 1u << k;
        if (at + 1 < s.size() && s[at + 1] == '*') {
            p.grants |= 1u << k;
            at++;
        }
    }
    if (at < s.size() && s[at] != '/' && s[at] != ' ' && s[at] != '\t' && s[at] != '\n') {
        return sql_error("22P02", std::format("invalid mode character: must be one of \"{}\"", AclLetters));
    }
    if (at < s.size() && s[at] == '/') {
        at++;
        skip();
        auto g = get_id(s, at);
        if (g.empty()) return sql_error("22P02", "a name must follow the \"/\" sign");
        p.grantor = std::move(g);
    }
    skip();
    if (at != s.size()) return sql_error("22P02", "extra garbage at the end of the ACL specification");
    return p;
}

Expected<std::string> parse_aclitem_text(std::string_view text)
{
    LOGOS_TRY(auto p, split_aclitem(text));
    std::string r;
    if (!p.grantee.empty()) put_id(r, p.grantee);
    r += '=';
    r += acl_mode_text(p.privs, p.grants);
    r += '/';
    put_id(r, p.grantor ? *p.grantor : std::string("postgres"));
    return r;
}

void acl_add(std::vector<AclItem>& acl, uint64_t grantee, uint64_t grantor, uint32_t privs, bool grant_option)
{
    if (!privs) return;
    for (auto& a: acl) {
        if (a.grantee == grantee && a.grantor == grantor) {
            a.privs |= privs;
            if (grant_option) a.grants |= privs;
            return;
        }
    }
    acl.push_back({grantee, grantor, privs, grant_option ? privs : 0});
}

void acl_del(std::vector<AclItem>& acl, uint64_t grantee, uint64_t grantor, uint32_t privs, bool grant_option)
{
    for (auto it = acl.begin(); it != acl.end(); ++it) {
        if (it->grantee != grantee || it->grantor != grantor) continue;
        it->grants &= ~privs;
        if (!grant_option) it->privs &= ~privs;
        if (!it->privs) acl.erase(it);
        return;
    }
}

}
