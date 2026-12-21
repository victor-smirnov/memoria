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

// A branch node's reference to a child (docs/merkle-design.md 2.3, HashRef):
// the child's ID and its hash, the child's seal when its snapshot committed.
//
// Laws:
// - R1 a reference made from an ID (a new child: an insert, a CoW clone's
//   SetChildID, a split's new node) has the hash zero, "not yet known";
//   copying a reference (a clone of the parent, a split, a merge) keeps it.
// - R2 after the commit no reference in a block of the snapshot is zero.
// - R3 a nonzero hash is the seal of the child the reference names.
//
// A reference converts to its ID: the code that reads a child's ID is the
// same as before; an assignment of an ID is R1's.

#include <memoria/core/tools/block_hash.hpp>
#include <memoria/core/tools/cow.hpp>
#include <memoria/core/reflection/typehash.hpp>
#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/strings/format.hpp>
#include <memoria/core/tools/reflection.hpp>

#include <functional>
#include <ostream>
#include <sstream>
#include <type_traits>

namespace memoria {

template <typename ID>
class ChildRef {
    ID id_;
    Hash128 hash_;

public:
    using IDType = ID;

    ChildRef() = default;

    // R1: a reference to a new child; its hash is not yet known.
    ChildRef(const ID& id) noexcept: id_(id), hash_{} {}

    ChildRef(const ID& id, const Hash128& hash) noexcept: id_(id), hash_(hash) {}

    ChildRef& operator=(const ID& id) noexcept {
        id_ = id;
        hash_ = Hash128{};
        return *this;
    }

    operator const ID&() const noexcept { return id_; }

    const ID& id() const noexcept { return id_; }
    const Hash128& hash() const noexcept { return hash_; }

    // The same child under another form of its ID (the memory store's
    // pointers and their resolved IDs): the hash stays.
    void set_id_keep_hash(const ID& id) noexcept { id_ = id; }
    void set_hash(const Hash128& hash) noexcept { hash_ = hash; }

    // Equal IDs and hashes. An ID converts to a reference with the hash
    // zero: to find a child by its ID, compare with an ID, not with a
    // reference made of one.
    friend bool operator==(const ChildRef& a, const ChildRef& b) noexcept { return a.id_ == b.id_ && a.hash_ == b.hash_; }
    friend bool operator==(const ChildRef& a, const ID& b) noexcept { return a.id_ == b; }
    friend bool operator==(const ID& a, const ChildRef& b) noexcept { return a == b.id_; }
};


template <typename ID>
std::ostream& operator<<(std::ostream& out, const ChildRef<ID>& ref) {
    out << ref.id() << "#" << ref.hash().to_string();
    return out;
}

// The values of a leaf that are references to blocks (the directory's roots):
// a CoW block ID, or a ChildRef to one. block_id_of() is the block's ID;
// with_block_id() the same reference under another form of the ID (the
// memory store's resolution), its hash kept.
template <typename T> struct IsCowBlockRefH: std::false_type {};
template <typename VH> struct IsCowBlockRefH<CowBlockID<VH>>: std::true_type {};
template <typename VH> struct IsCowBlockRefH<ChildRef<CowBlockID<VH>>>: std::true_type {};

template <typename T>
concept CowBlockRefValue = IsCowBlockRefH<T>::value;

template <typename ID>
const ID& block_id_of(const ID& id) noexcept { return id; }

template <typename ID>
const ID& block_id_of(const ChildRef<ID>& ref) noexcept { return ref.id(); }

template <typename ID>
ID with_block_id(const ID&, const ID& id) noexcept { return id; }

template <typename ID>
ChildRef<ID> with_block_id(const ChildRef<ID>& ref, const ID& id) noexcept { return ChildRef<ID>(id, ref.hash()); }

// The field-wise form: the ID, then the hash's low and high halves.
template <typename ID>
struct FieldFactory<ChildRef<ID>> {
    using Type = ChildRef<ID>;

    template <typename SerializationData>
    static void serialize(SerializationData& data, const Type& field)
    {
        FieldFactory<ID>::serialize(data, field.id());
        FieldFactory<uint64_t>::serialize(data, field.hash().lo);
        FieldFactory<uint64_t>::serialize(data, field.hash().hi);
    }

    template <typename DeserializationData>
    static void deserialize(DeserializationData& data, Type& field)
    {
        ID id{};
        Hash128 hash{};
        FieldFactory<ID>::deserialize(data, id);
        FieldFactory<uint64_t>::deserialize(data, hash.lo);
        FieldFactory<uint64_t>::deserialize(data, hash.hi);
        field = Type(id, hash);
    }

    template <typename SerializationData>
    static void serialize(SerializationData& data, const Type* field, int32_t size)
    {
        for (int32_t c = 0; c < size; c++) {
            serialize(data, field[c]);
        }
    }

    template <typename DeserializationData>
    static void deserialize(DeserializationData& data, Type* field, int32_t size)
    {
        for (int32_t c = 0; c < size; c++) {
            deserialize(data, field[c]);
        }
    }
};

template <typename ID>
struct TypeHash<ChildRef<ID>>: UInt64Value<
    HashHelper<5831029478165003, TypeHashV<ID>>
> {};

// The directory's value (docs/merkle-design.md 2.3): a container's root and
// its hash, a fixed-size datatype of its own.
template <typename ValueHolder>
struct DataTypeTraits<ChildRef<CowBlockID<ValueHolder>>>:
    FixedSizeDataTypeTraits<ChildRef<CowBlockID<ValueHolder>>, ChildRef<CowBlockID<ValueHolder>>>
{};

}

namespace std {

template <typename ID>
struct hash<memoria::ChildRef<ID>> {
    size_t operator()(const memoria::ChildRef<ID>& ref) const noexcept {
        return std::hash<ID>()(ref.id()) ^ static_cast<size_t>(ref.hash().lo);
    }
};

}

namespace fmt {

template <typename ID>
struct formatter<memoria::ChildRef<ID>> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template <typename FormatContext>
    auto format(const memoria::ChildRef<ID>& ref, FormatContext& ctx) const
    {
        std::stringstream ss;
        ss << ref;
        return fmt::format_to(ctx.out(), "{}", ss.str());
    }
};

}
