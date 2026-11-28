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

// Spike, part C: selecting container parts with reflection, and parts
// written with deducing this instead of self().
//
// Parts are plain classes in one namespace, annotated with a part_info. The
// set for a container is computed by consteval code from the annotations and
// the profile (here just the CoW flag). members_of over the selected parts
// finds two parts defining the same member, which today silently resolves by
// list order. The container is an aggregate of the parts as bases; a part
// calls its siblings through `this auto& self`, so no CtrPart<Name, Base,
// Types> chain, no `using typename Base::X`, no M_TYPE/M_PARAMS.
//
// Error demo: -DSPIKE_ERROR=1 adds a part that also defines find().

#include <meta>
#include <cstdio>
#include <string>
#include <vector>
#include <algorithm>
#include <optional>
#include <span>

namespace toy {

enum class Access { RO, RW };

// No name member: in the g++-16 snapshot, extracting an annotation that
// holds a const char* breaks a later define_static_array in the same
// evaluation ("reflect_constant failed"); the class name is the part name.
struct part_info {
    Access access;
    bool cow_only;
    bool nocow_only;
};

// Container state lives in the base; parts are stateless.
struct CtrState {
    std::vector<int> keys;
    long version = 0;
};

namespace parts {

struct [[=part_info{Access::RO, false, false}]] FindPart {
    bool contains(this const auto& self, int k) {
        auto it = self.lower_bound(k);
        return it != self.keys.end() && *it == k;
    }
    auto lower_bound(this const auto& self, int k) {
        return std::lower_bound(self.keys.begin(), self.keys.end(), k);
    }
};

struct [[=part_info{Access::RO, false, false}]] ChecksPart {
    bool check(this const auto& self) {
        return std::is_sorted(self.keys.begin(), self.keys.end());
    }
};

struct [[=part_info{Access::RW, false, false}]] InsertPart {
    void insert(this auto& self, int k) {
        if (!self.contains(k)) {
            self.before_update();
            self.keys.insert(self.lower_bound(k), k);
        }
    }
};

struct [[=part_info{Access::RW, true, false}]] CowOpsPart {
    void before_update(this auto& self) { self.version++; }   // copy-on-write would clone here
};

struct [[=part_info{Access::RW, false, true}]] NoCowOpsPart {
    void before_update(this auto&) {}
};

#if SPIKE_ERROR == 1
struct [[=part_info{Access::RO, false, false}]] FastFindPart {
    bool contains(this const auto& self, int k) { return std::binary_search(self.keys.begin(), self.keys.end(), k); }
};
#endif

} // namespace parts

constexpr auto uctx = std::meta::access_context::unchecked();

consteval std::optional<part_info> part_of(std::meta::info r) {
    for (auto a : std::meta::annotations_of(r)) {
        if (std::meta::type_of(a) == ^^const part_info) return std::meta::extract<part_info>(a);
    }
    return std::nullopt;
}

// The part list: every annotated class in toy::parts that fits the access
// level and the profile, in declaration order.
consteval std::vector<std::meta::info> select_parts(Access access, bool cow) {
    std::vector<std::meta::info> out;
    for (auto m : std::meta::members_of(^^parts, uctx)) {
        if (!std::meta::is_class_type(m)) continue;
        auto p = part_of(m);
        if (!p) continue;
        if (access == Access::RO && p->access == Access::RW) continue;
        if (p->cow_only && !cow) continue;
        if (p->nocow_only && cow) continue;
        out.push_back(m);
    }
    return out;
}

// Two parts defining the same member function name: an error that names both.
consteval const char* duplicate_members(const std::vector<std::meta::info>& ps) {
    std::vector<std::pair<std::string, std::string>> seen;   // member, part
    for (auto p : ps) {
        for (auto m : std::meta::members_of(p, uctx)) {
            if (!std::meta::is_function(m) && !std::meta::is_function_template(m)) continue;
            if (!std::meta::has_identifier(m)) continue;
            std::string name(std::meta::identifier_of(m));
            for (auto& [n, owner] : seen) {
                if (n == name && owner != std::meta::identifier_of(p)) {
                    return std::define_static_string("member '" + name + "' is defined by two parts: " + owner +
                                                     " and " + std::string(std::meta::identifier_of(p)));
                }
            }
            seen.push_back({name, std::string(std::meta::identifier_of(p))});
        }
    }
    return nullptr;
}

template <typename... Parts>
struct Compose: CtrState, Parts... {};

template <Access A, bool Cow>
struct CtrSpec {
    static constexpr auto parts = std::define_static_array(select_parts(A, Cow));
    static constexpr const char* dup = duplicate_members(std::vector<std::meta::info>(parts.begin(), parts.end()));
    static_assert(dup == nullptr, std::string_view(dup ? dup : ""));
    using type = [: std::meta::substitute(^^Compose, std::vector<std::meta::info>(parts.begin(), parts.end())) :];
};

template <Access A, bool Cow>
using Ctr = typename CtrSpec<A, Cow>::type;

consteval std::string names(std::span<const std::meta::info> ps) {
    std::string s;
    for (auto p : ps) s += (s.empty() ? "" : ", ") + std::string(std::meta::identifier_of(p));
    return s;
}

} // namespace toy

int main() {
    using namespace toy;

    Ctr<Access::RW, true> cow;
    cow.insert(3);
    cow.insert(1);
    cow.insert(3);

    Ctr<Access::RW, false> nocow;
    nocow.insert(5);

    Ctr<Access::RO, true> ro;
    ro.keys = {1, 2};
    // ro.insert(4);   // no member 'insert': the RO container has only RO parts

    std::printf("RW CoW parts:   %s\n", std::define_static_string(names(CtrSpec<Access::RW, true>::parts)));
    std::printf("RW NoCoW parts: %s\n", std::define_static_string(names(CtrSpec<Access::RW, false>::parts)));
    std::printf("RO parts:       %s\n", std::define_static_string(names(CtrSpec<Access::RO, true>::parts)));
    std::printf("cow: size %zu version %ld check %d; nocow: size %zu version %ld; ro contains(2) %d\n",
                cow.keys.size(), cow.version, cow.check(), nocow.keys.size(), nocow.version, ro.contains(2));
    return cow.keys.size() == 2 && cow.version == 2 && nocow.version == 0 && ro.contains(2) ? 0 : 1;
}
