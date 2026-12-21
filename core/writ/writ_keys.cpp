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

#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/datatypes/catalog.hpp>
#include <memoria/core/reflection/reflection.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/clone.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/datatype.hpp>
#include <logos/writ/document.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/stringify.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <new>
#include <optional>
#include <string_view>

namespace memoria {

namespace {

// The Writ user datatypes (UIDs, temporal types) are registered before any
// key is ordered, at the static initialisation of this file, which orders
// keys (M-R20, M-R8's open item: until InitTypeReflections() ran they were
// unknown to Writ, which ordered them by their raw words, negative times
// after positive). Writ's registry is constant-initialised, so this may run
// before any other static initialiser.
[[maybe_unused]] const bool writ_datatypes_registered = (register_writ_datatypes(), true);

}

using logos::writ::AnyVal;
using logos::writ::DocumentHeader;

AnyVal writ_key_value(WritKeyView key) noexcept
{
    if (key.size() == 0) {
        return AnyVal{};
    }
    // A copy of the root re-anchors its reference: the value stays in the
    // image.
    return reinterpret_cast<const DocumentHeader*>(key.data())->root;
}

namespace {

// An element writ_order orders as an integer: a pod of an integer code, or an
// I64 (semantics.cpp's num_of; integers of one kind order by value).
bool writ_int(logos::writ::AnyVal v, int64_t& out) noexcept
{
    namespace tc = logos::writ::tc;
    if (v.is_pod()) {
        const uint64_t c = v.pod_code();
        if (c == tc::WA_I56 || c == tc::WT_I8 || c == tc::WT_U8 || c == tc::WT_I16 || c == tc::WT_I24 ||
            c == tc::WT_U16 || c == tc::WT_U24) {
            out = v.as_i56();
            return true;
        }
        return false;
    }
    if (v.is_ref()) {
        const uint8_t* p = v.resolve();
        if (logos::writ::TypeTag::read_before(p).type_code() == tc::I64) {
            std::memcpy(&out, p, sizeof(out));
            return true;
        }
    }
    return false;
}

bool writ_str(logos::writ::AnyVal v, std::string_view& out) noexcept
{
    if (v.is_ref()) {
        const uint8_t* p = v.resolve();
        if (logos::writ::TypeTag::read_before(p).type_code() == logos::writ::tc::STRING) {
            out = reinterpret_cast<const logos::writ::ArenaString*>(p)->view();
            return true;
        }
    }
    return false;
}

bool writ_bytes(logos::writ::AnyVal v) noexcept {
    return logos::writ::is_ref_of(v, logos::writ::tc::ARRAY_U8);
}

// Two values of a key: Binary's bytewise then by length (Writ does not order
// typed arrays; Q-R18: the images' words were compared, [1] < [0,1]), the
// others Writ's order.
std::optional<int> key_value_order(logos::writ::AnyVal a, logos::writ::AnyVal b) noexcept
{
    if (writ_bytes(a) && writ_bytes(b)) {
        static const DatatypeDescr* binary = find_datatype(TypeHash<Binary>::Value);
        return dt_compare(*binary, a, b);
    }
    return logos::writ::writ_order(a, b);
}

uint64_t hash_mix(uint64_t h) noexcept
{
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

// A key value's hash, agreeing with key_value_order's equality: an Interval
// by its span (1 mon == 30 days; Q-R18: by its bytes), a tuple by its
// elements', the others Writ's.
uint64_t key_value_hash(logos::writ::AnyVal v) noexcept
{
    namespace lw = logos::writ;
    if (v.is_ref()) {
        static const uint64_t interval_code = find_datatype(TypeHash<Interval>::Value)->writ_code;
        const uint8_t* p = v.resolve();
        const uint64_t code = lw::TypeTag::read_before(p).type_code();
        if (code == interval_code) {
            const auto span = static_cast<unsigned __int128>(detail::dt_interval_span(p));
            return hash_mix(uint64_t(span) ^ hash_mix(uint64_t(span >> 64)));
        }
        if (code == lw::tc::ARRAY) {
            const auto* x = reinterpret_cast<const lw::ObjectArray*>(p);
            uint64_t h = hash_mix(x->size() + 0x9e3779b97f4a7c15ull);
            for (uint64_t i = 0; i < x->size(); i++) {
                h = hash_mix(h ^ key_value_hash(x->get(i)));
            }
            return h;
        }
    }
    return static_cast<uint64_t>(lw::writ_hash(v));
}

}

std::optional<int> writ_value_order(logos::writ::AnyVal a, logos::writ::AnyVal b) noexcept {
    return key_value_order(a, b);
}

uint64_t writ_value_hash(logos::writ::AnyVal v) noexcept {
    return key_value_hash(v);
}

namespace {

// The image's objects reachable from `v`, each counted once per path: more
// than the image's words means objects are shared (or cyclic), and walks of
// the value (the order, the hash) take time exponential in the image's size
// (M-R8: a 2 KB tuple of 60 arrays, each [next, next], hung the store's
// thread in the key check). Arrays only: a key's other values have no
// children.
bool tree_within(logos::writ::AnyVal v, size_t& budget, size_t depth) noexcept
{
    namespace lw = logos::writ;
    if (!v.is_ref()) {
        return true;
    }
    if (budget == 0 || depth > 4096) {
        return false;
    }
    budget--;
    const uint8_t* p = v.resolve();
    if (lw::TypeTag::read_before(p).type_code() == lw::tc::ARRAY) {
        const auto* x = reinterpret_cast<const lw::ObjectArray*>(p);
        for (uint64_t i = 0; i < x->size(); i++) {
            if (!tree_within(x->get(i), budget, depth + 1)) {
                return false;
            }
        }
    }
    return true;
}

}

// Element by element: integers and strings compared here, other elements by
// key_value_order (tests/unit/writ_key_test.cpp checks the two agree).
std::optional<int> writ_tuple_order(logos::writ::AnyVal a, logos::writ::AnyVal b) noexcept
{
    namespace lw = logos::writ;
    if (!a.is_ref() || !b.is_ref()) return std::nullopt;
    const uint8_t* pa = a.resolve();
    const uint8_t* pb = b.resolve();
    if (lw::TypeTag::read_before(pa).type_code() != lw::tc::ARRAY ||
        lw::TypeTag::read_before(pb).type_code() != lw::tc::ARRAY) {
        return std::nullopt;
    }
    const auto* xa = reinterpret_cast<const lw::ObjectArray*>(pa);
    const auto* xb = reinterpret_cast<const lw::ObjectArray*>(pb);
    const uint64_t la = xa->size(), lb = xb->size(), n = la < lb ? la : lb;
    for (uint64_t i = 0; i < n; i++) {
        const lw::AnyVal ea = xa->get(i), eb = xb->get(i);
        int64_t x, y;
        std::string_view sx, sy;
        if (writ_int(ea, x) && writ_int(eb, y)) {
            if (x != y) return x < y ? -1 : 1;
        }
        else if (writ_str(ea, sx) && writ_str(eb, sy)) {
            const int r = sx.compare(sy);
            if (r != 0) return r < 0 ? -1 : 1;
        }
        else if (!(ea.is_null() && eb.is_null())) {
            auto r = key_value_order(ea, eb);
            if (!r || *r != 0) return r;
        }
    }
    if (la != lb) return la < lb ? -1 : 1;
    return 0;
}

int WritKeyView::compare(const WritKeyView& other) const noexcept
{
    if (auto order = writ_tuple_order(writ_key_value(*this), writ_key_value(other))) {
        return *order;
    }
    if (auto order = key_value_order(writ_key_value(*this), writ_key_value(other))) {
        return *order;
    }
    auto words = std::lexicographical_compare_three_way(data_, data_ + size_, other.data_, other.data_ + other.size_);
    return words < 0 ? -1 : (words > 0 ? 1 : 0);
}

size_t WritKeyView::hash() const noexcept
{
    // Keys ordered as equal hash alike (key_value_hash); keys not ordered
    // are equal only with equal images, whose values are the same.
    return static_cast<size_t>(key_value_hash(writ_key_value(*this)));
}

std::ostream& operator<<(std::ostream& out, const WritKeyView& view)
{
    if (view.size() == 0) {
        return out << "WritKey()";
    }
    auto text = logos::writ::try_stringify_value(writ_key_value(view));
    if (text) {
        return out << *text;
    }
    return out << "WritKey(" << view.size() * sizeof(uint64_t) << " bytes)";
}

U8String writ_key_declaration(const WritKey& key)
{
    return format_u8("memoria::WritKey({}ull)", key.type_hash());
}

Expected<WritKey> writ_key_of_declaration(U8StringView declaration, size_t param)
{
    auto dt = logos::writ::datatype::Datatype::parse(std::string_view(declaration.data(), declaration.size()));
    if (!dt) {
        return make_error(ErrorCode::PARSE_ERROR, "not a datatype declaration: {}", dt.error());
    }
    if (param >= dt->param_count() || !dt->param_is_type(param)) {
        return make_error(ErrorCode::PARSE_ERROR, "{}: no type parameter {}", declaration, param);
    }

    auto key = dt->param_type(param);
    if (key.name() != "memoria::WritKey") {
        return make_error(ErrorCode::PARSE_ERROR, "{}: parameter {} is {}, not memoria::WritKey",
                          declaration, param, key.name());
    }
    if (!key.has_constructor() || key.constructor_size() == 0) {
        return WritKey();
    }

    // The argument as spelled: digits and a suffix (20ull).
    std::string arg = key.constructor_arg(0);
    uint64_t hash{};
    auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), hash);
    if (key.constructor_size() != 1 || ec != std::errc() || end == arg.data()) {
        return make_error(ErrorCode::PARSE_ERROR, "{}: the key type of WritKey is not a type hash: {}",
                          declaration, key.to_string());
    }
    return WritKey(hash);
}

Expected<const DatatypeDescr*> writ_key_type(const WritKey& key)
{
    const DatatypeDescr* dt = find_datatype(key.type_hash());
    if (!dt) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: no datatype of hash {} in the catalog", key.type_hash());
    }
    if (!dt->has(DTCap::ORDERED)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: {} is not an ordered datatype", dt->name);
    }
    return dt;
}

Expected<size_t> writ_key_append(const DatatypeDescr& type, AnyVal value, std::vector<uint64_t>& out)
{
    if (!type.has(DTCap::ORDERED)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: {} is not an ordered datatype", type.name);
    }

    // A conversion may make a value (a float of the type's width): in a
    // document of its own, copied out below.
    LOGOS_TRY(auto scratch, logos::writ::WritCtr::make(256));
    LOGOS_TRY(AnyVal key, dt_convert(type, scratch.arena(), value));

    if (!key.is_ref()) {
        // An inline value: the image is its root word.
        uint64_t word{};
        static_assert(sizeof(DocumentHeader) == sizeof(uint64_t));
        DocumentHeader* header = new (&word) DocumentHeader();
        header->root = key;
        out.push_back(word);
        return size_t{1};
    }

    LOGOS_TRY(auto image, logos::writ::compactify_root(key));
    if (image.arena().chunk_count() != 1) [[unlikely]] {
        return make_error(ErrorCode::INTERNAL, "WritKey: a compactified key is in {} chunks", image.arena().chunk_count());
    }

    size_t bytes = image.blob_size();
    size_t words = (bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t);
    size_t at = out.size();
    out.resize(at + words);
    std::memcpy(out.data() + at, image.blob_data(), bytes);
    return words;
}

Expected<void> writ_key_check(const DatatypeDescr& type, WritKeyView key)
{
    if (key.size() == 0) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: an empty key image");
    }

    LOGOS_TRY_VOID(writ_check_image(key.bytes()));

    size_t budget = key.size();
    if (!tree_within(writ_key_value(key), budget, 0)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: the key image shares objects (a key is a tree)");
    }

    if (!dt_holds(type, writ_key_value(key))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: the key {} is not a value of {}", key, type.name);
    }
    return {};
}

Expected<WritKeyBuilder> WritKeyBuilder::make(size_t capacity)
{
    LOGOS_TRY(auto doc, logos::writ::WritCtr::make(capacity, logos::writ::ArenaMode::GrowableSingleChunk));
    const size_t empty = doc.arena().checkpoint();
    return WritKeyBuilder(std::move(doc), empty);
}

Expected<logos::writ::Arena*> WritKeyBuilder::start(size_t bytes)
{
    doc_.set_root(AnyVal{});
    doc_.arena().rollback(empty_);
    LOGOS_TRY_VOID(doc_.arena().reserve(bytes));
    start_base_ = doc_.blob_data();
    return &doc_.arena();
}

Expected<WritKeyView> WritKeyBuilder::finish(const DatatypeDescr& type, AnyVal value)
{
    if (!type.has(DTCap::ORDERED)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey: {} is not an ordered datatype", type.name);
    }
    auto& arena = doc_.arena();
    // The value is the builder's, built since start() in a chunk that did not
    // move (M-R8: a value larger than start()'s reserve moved the chunk, and
    // `value` pointed to the freed one).
    if (value.is_ref()) {
        const uint8_t* p = value.resolve();
        const auto* base = reinterpret_cast<const uint8_t*>(doc_.blob_data());
        if (doc_.blob_data() != start_base_ || p < base || p >= base + doc_.blob_size()) {
            return make_error(ErrorCode::INVALID_ARGUMENT,
                "WritKeyBuilder: the value is not in the builder's document (it outgrew start()'s reserve, or is another's)");
        }
    }
    size_t budget = doc_.blob_size() / sizeof(uint64_t) + 1;
    if (!tree_within(value, budget, 0)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKeyBuilder: the value shares objects (a key is a tree)");
    }
    if (!dt_holds(type, value)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "WritKeyBuilder: the value is not a value of {}", type.name);
    }
    if (arena.chunk_count() != 1) [[unlikely]] {
        return make_error(ErrorCode::INTERNAL, "WritKeyBuilder: the document is in {} chunks", arena.chunk_count());
    }
    doc_.set_root(value);
    LOGOS_TRY_VOID(arena.pad_to_word());
    return WritKeyView(reinterpret_cast<const uint64_t*>(doc_.blob_data()), doc_.blob_size() / sizeof(uint64_t));
}

}
