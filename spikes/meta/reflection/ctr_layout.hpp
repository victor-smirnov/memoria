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

// Spike, part C: a B-tree container's data layout as a value.
//
// ContainerSpec: what the container author writes (streams, groups of leaf
// packed structs, the branch struct factory), as flat tables of
// std::meta::info. Layout: what CtrTF derives from it today with nested type
// lists (branch structs, search key types, accumulators), computed by
// consteval code as flat tables. The six CtrTF types are materialized from the
// Layout with substitute() and splices.
//
// Index ranges (the third StreamTF argument) are not modeled: validate()
// rejects them. Map, Set, Vector and Multimap use none.

#pragma once

#include "profile_meta.hpp"

#include <memoria/prototypes/bt/tools/bt_tools.hpp>

#include <meta>
#include <string>
#include <vector>

namespace memoria::spike::ctr {

using std::meta::info;

consteval std::string num(long long v) { return ::memoria::spike::detail::to_text((unsigned long long)v); }

// A table of rows kept in static storage column by column. The g++-16
// snapshot fails on define_static_array of class-type elements when an
// element value already appeared in an earlier such array (see the doc,
// "snapshot bugs"); arrays of scalars and of std::meta::info work, so each
// member gets its own array, found with reflection.
template <typename Row>
struct Table {
    const void* cols[8]{};
    std::size_t n{};

    static consteval auto members() {
        return std::define_static_array(std::meta::nonstatic_data_members_of(^^Row, std::meta::access_context::unchecked()));
    }

    static consteval Table make(const std::vector<Row>& rows) {
        Table t;
        t.n = rows.size();
        std::size_t k = 0;
        template for (constexpr auto m : members()) {
            using F = typename [: std::meta::type_of(m) :];
            std::vector<F> col;
            for (auto& r : rows) col.push_back(r.[:m:]);
            t.cols[k++] = std::define_static_array(col).data();
        }
        return t;
    }

    consteval Row operator[](std::size_t i) const {
        Row r{};
        std::size_t k = 0;
        template for (constexpr auto m : members()) {
            using F = typename [: std::meta::type_of(m) :];
            r.[:m:] = static_cast<const F*>(cols[k++])[i];
        }
        return r;
    }

    consteval std::vector<Row> rows() const {
        std::vector<Row> out;
        for (std::size_t i = 0; i < n; i++) out.push_back((*this)[i]);
        return out;
    }

    consteval std::size_t size() const { return n; }
};

struct SubstreamSpec {
    int stream;
    int group;          // leaf structs with the same group share one branch struct
    info leaf;          // a packed struct type
};

struct StreamSpec {
    int stream;
    info branch_tf;     // template <typename IdxSearchType> struct X { using Type = ...; }
};

struct ContainerSpec {
    const char* name{};
    info ctr_size{};
    Table<SubstreamSpec> subs{};
    Table<StreamSpec> streams{};

    consteval std::vector<SubstreamSpec> substreams() const { return subs.rows(); }
    consteval std::vector<StreamSpec> stream_list() const { return streams.rows(); }
    consteval std::size_t nstreams() const { return streams.size(); }
};

// Builder used by container authors; build() moves the tables to static storage.
struct SpecBuilder {
    std::string name;
    info ctr_size;
    std::vector<SubstreamSpec> subs{};
    std::vector<StreamSpec> streams{};
    int group_ = -1;

    consteval SpecBuilder& stream(info branch_tf) {
        streams.push_back({int(streams.size()), branch_tf});
        group_ = -1;
        return *this;
    }

    consteval SpecBuilder& group(std::initializer_list<info> leafs) {
        ++group_;
        for (auto l : leafs) subs.push_back({int(streams.size()) - 1, group_, l});
        return *this;
    }

    consteval ContainerSpec build() const {
        return {std::define_static_string(name), ctr_size, Table<SubstreamSpec>::make(subs), Table<StreamSpec>::make(streams)};
    }
};

// One row per group (= per branch struct): what BuildKeyMetadataList and
// BranchStructListBuilder compute today.
struct BranchRow {
    int stream;
    int group;
    PkdSearchType search;
    info key_type;          // IdxSearchType::KeyType
    int indexes;            // IdxSearchType::Indexes
    info branch_struct;     // BranchStructTF<IdxSearchType<...>>::Type
};

struct Layout {
    Table<BranchRow> rows{};
    int streams{};

    consteval std::vector<BranchRow> branch() const { return rows.rows(); }
    consteval std::size_t nrows() const { return rows.size(); }
};

namespace detail {

template <typename T> using nested_type_t = typename T::Type;

consteval info nested_type(info cls) {
    return std::meta::dealias(std::meta::substitute(^^nested_type_t, {cls}));
}

consteval info alias_of(info alias_template, info arg) {
    return std::meta::dealias(std::meta::substitute(alias_template, {arg}));
}

template <typename T>
consteval T var_of(info var_template, info arg) {
    return std::meta::extract<T>(std::meta::substitute(var_template, {arg}));
}

consteval std::string type_name(info t) { return std::string(std::meta::display_string_of(t)); }

consteval std::string where(const ContainerSpec&, int stream, int group) {
    return "stream " + num(stream) + ", group " + num(group);
}

} // namespace detail

// The checks CtrTF does today with static_assert inside the builders, plus
// the ones it does not do at all. Returns nullptr or a message.
consteval const char* validate(const ContainerSpec& spec) {
    using namespace detail;
    auto err = [&](std::string s) { return std::define_static_string(std::string(spec.name) + ": " + s); };

    if (spec.nstreams() == 0) return err("a container needs at least one stream");
    if (!std::meta::is_type(spec.ctr_size)) return err("ctr_size is not a type");

    for (auto& st : spec.stream_list()) {
        if (!std::meta::is_template(st.branch_tf)) {
            return err("stream " + num(st.stream) + ": branch_tf must be a class template, got " +
                       std::string(std::meta::display_string_of(st.branch_tf)));
        }
        int groups = 0;
        for (auto& s : spec.substreams()) {
            if (s.stream != st.stream) continue;
            if (!std::meta::is_type(s.leaf)) {
                return err("stream " + num(s.stream) + ": a leaf struct is not a type");
            }
            if (!std::meta::is_complete_type(std::meta::substitute(^^PackedStructTraits, {s.leaf}))) {
                return err(where(spec, s.stream, s.group) + ": " + type_name(s.leaf) +
                           " is not a packed struct (no PackedStructTraits)");
            }
            groups = std::max(groups, s.group + 1);
        }
        if (groups == 0) return err("stream " + num(st.stream) + " has no substreams");

        for (int g = 0; g < groups; g++) {
            info first{};
            for (auto& s : spec.substreams()) {
                if (s.stream != st.stream || s.group != g) continue;
                auto search = var_of<PkdSearchType>(^^PkdKeySearchType, s.leaf);
                if (first == info{}) {
                    first = s.leaf;
                    if (g == 0 && search != PkdSearchType::SUM) {
                        return err(where(spec, s.stream, g) + ": the first packed struct of a stream must have SUM search type, " +
                                   type_name(s.leaf) + " has MAX; prepend StreamSize (PackedSizedStruct)");
                    }
                    continue;
                }
                if (search != var_of<PkdSearchType>(^^PkdKeySearchType, first)) {
                    return err(where(spec, s.stream, g) + ": packed structs of one group must have the same search type: " +
                               type_name(first) + " and " + type_name(s.leaf));
                }
                if (search == PkdSearchType::MAX &&
                    alias_of(^^PkdSearchKeyDataType, s.leaf) != alias_of(^^PkdSearchKeyDataType, first)) {
                    return err(where(spec, s.stream, g) + ": MAX packed structs of one group must have the same key type: " +
                               type_name(first) + " and " + type_name(s.leaf));
                }
            }
        }
    }
    return nullptr;
}

// SelectMaxType: the larger of two types, the first on a tie.
consteval info select_max(info t1, info t2) {
    return std::meta::size_of(t1) < std::meta::size_of(t2) ? t2 : t1;
}

consteval Layout layout_of(const ContainerSpec& spec) {
    using namespace detail;
    if (auto e = validate(spec)) throw std::meta::exception(std::string_view(e), ^^ContainerSpec);

    std::vector<BranchRow> rows;
    for (auto& st : spec.stream_list()) {
        for (int g = 0; ; g++) {
            std::vector<info> leafs;
            for (auto& s : spec.substreams()) {
                if (s.stream == st.stream && s.group == g) leafs.push_back(s.leaf);
            }
            if (leafs.empty()) break;

            auto search = var_of<PkdSearchType>(^^PkdKeySearchType, leafs[0]);
            int indexes = 0;
            info key_sup = alias_of(^^PkdSearchKeyDataType, leafs[0]);
            for (auto l : leafs) {
                indexes += int(var_of<std::size_t>(^^PkdStructIndexes, l));
                key_sup = select_max(alias_of(^^PkdSearchKeyDataType, l), key_sup);
            }
            // A single struct: its own key; a group: the largest key (SUM) or the first's (MAX).
            info key = search == PkdSearchType::SUM
                ? select_max(spec.ctr_size, leafs.size() == 1 ? alias_of(^^PkdSearchKeyDataType, leafs[0]) : key_sup)
                : alias_of(^^PkdSearchKeyDataType, leafs[0]);

            info idx_type = std::meta::substitute(^^bt::IdxSearchType, {
                std::meta::reflect_constant(search), key, std::meta::reflect_constant(int32_t(indexes))});
            info branch = nested_type(std::meta::substitute(st.branch_tf, {idx_type}));

            rows.push_back({st.stream, g, search, key, indexes, branch});
        }
    }
    return {Table<BranchRow>::make(rows), int(spec.nstreams())};
}

// ---- materialization of today's CtrTF types ----

consteval info type_list(std::vector<info> items) { return std::meta::substitute(^^TypeList, items); }
consteval info tuple_of(std::vector<info> items) { return std::meta::substitute(^^std::tuple, items); }

consteval info leaf_streams_struct_list(const ContainerSpec& spec) {
    std::vector<info> streams;
    for (auto& st : spec.stream_list()) {
        std::vector<info> groups;
        for (int g = 0; ; g++) {
            std::vector<info> leafs;
            for (auto& s : spec.substreams()) {
                if (s.stream == st.stream && s.group == g) leafs.push_back(s.leaf);
            }
            if (leafs.empty()) break;
            groups.push_back(type_list(leafs));
        }
        streams.push_back(type_list(groups));
    }
    return type_list(streams);
}

consteval info branch_streams_struct_list(const Layout& l) {
    std::vector<info> streams;
    for (int s = 0; s < l.streams; s++) {
        std::vector<info> structs;
        for (auto& r : l.branch()) if (r.stream == s) structs.push_back(r.branch_struct);
        streams.push_back(type_list(structs));
    }
    return type_list(streams);
}

// No index ranges: one EmptyVector<AccumType> per branch struct.
consteval info iterator_branch_node_entry(const Layout& l) {
    std::vector<info> items;
    for (auto& r : l.branch()) {
        auto accum = detail::alias_of(^^AccumType, r.branch_struct);
        items.push_back(tuple_of({std::meta::substitute(^^bt::EmptyVector, {accum})}));
    }
    return tuple_of(items);
}

consteval info leaf_range_offset_list(const Layout& l) {
    std::vector<info> items;
    for (std::size_t i = 0; i < l.nrows(); i++) items.push_back(std::meta::substitute(^^ValueList, {^^int}));
    return type_list(items);
}

consteval info leaf_range_list(const Layout& l) {
    std::vector<info> items;
    for (std::size_t i = 0; i < l.nrows(); i++) items.push_back(type_list({}));
    return type_list(items);
}

consteval info branch_node_entry(const Layout& l) {
    std::vector<info> items;
    for (auto& r : l.branch()) {
        auto key = detail::alias_of(^^PkdSearchKeyType, r.branch_struct);
        auto n   = int32_t(detail::var_of<std::size_t>(^^PkdStructIndexes, r.branch_struct));
        items.push_back(std::meta::substitute(^^core::StaticVector, {key, std::meta::reflect_constant(n)}));
    }
    return tuple_of(items);
}

// The same entry as an aggregate with named members (s<stream>_g<group>)
// instead of a std::tuple: what define_aggregate offers over a type list.
consteval info define_branch_entry(info target, const Layout& l) {
    std::vector<info> members;
    for (auto& r : l.branch()) {
        auto key = detail::alias_of(^^PkdSearchKeyType, r.branch_struct);
        auto n   = int32_t(detail::var_of<std::size_t>(^^PkdStructIndexes, r.branch_struct));
        auto t   = std::meta::substitute(^^core::StaticVector, {key, std::meta::reflect_constant(n)});
        members.push_back(std::meta::data_member_spec(t, {.name = "s" + num(r.stream) + "_g" + num(r.group)}));
    }
    return std::meta::define_aggregate(target, members);
}

// A readable form of the layout, for diagnostics and docs.
consteval const char* describe(const ContainerSpec& spec, const Layout& l) {
    std::string out = std::string(spec.name) + "\n";
    for (auto& r : l.branch()) {
        out += "  stream " + num(r.stream) + " group " + num(r.group) + ": leaf {";
        bool first = true;
        for (auto& s : spec.substreams()) {
            if (s.stream == r.stream && s.group == r.group) {
                out += (first ? " " : ", ") + detail::type_name(s.leaf);
                first = false;
            }
        }
        out += " } -> " + std::string(r.search == PkdSearchType::SUM ? "SUM" : "MAX") + " key " +
               detail::type_name(r.key_type) + " x" + num(r.indexes) + " -> branch " +
               detail::type_name(r.branch_struct) + "\n";
    }
    return std::define_static_string(out);
}

} // namespace memoria::spike::ctr
