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


#include <memoria/tables/introspect_relation.hpp>
#include <memoria/tables/detail/writ_util.hpp>

#include <logos/writ/typed_array.hpp>

namespace memoria::tables {

namespace {

ColType type_of(introspect::ValueType t)
{
    using VT = introspect::ValueType;
    switch (t) {
        case VT::integer:    return ColType::of<BigInt>();
        case VT::real:       return ColType::of<Double>();
        case VT::text:
        case VT::identifier: return ColType::of<Varchar>();
        default:             return ColType::any();
    }
}

lw::AnyVal checked(Expected<lw::AnyVal> v)
{
    if (!v) {
        panic("a datascope value: {}", v.error());
    }
    return *v;
}

class IntrospectRelation final: public Relation {
public:
    explicit IntrospectRelation(introspect::RelationPtr r): r_(std::move(r))
    {
        for (const auto& c: r_->columns()) {
            schema_.columns.push_back(Column{c.name, type_of(c.type), true});
        }
        for (const auto& p: r_->access_patterns()) {
            AccessPattern ap;
            ap.eq = ColumnSet::from_bits(p.bound.bits());
            ap.cost = p.cost;
            ap.rows = p.rows;
            patterns_.push_back(ap);
        }
    }

    const Schema& schema() const noexcept override { return schema_; }
    std::span<const AccessPattern> patterns() const noexcept override { return patterns_; }
    std::string name() const override { return "datascope." + r_->name(); }

    std::unique_ptr<Cursor> open(uint32_t pattern, const Bindings& b) const override
    {
        check_bindings(pattern, b);
        introspect::Bindings ib;
        for (auto c: b.eq_columns().indices()) {
            ib.bind(c, to_introspect(b.eq_value(c), r_->columns()[c].type));
        }
        return std::make_unique<Rows>(r_->open(ib), schema_.arity());
    }

private:
    class Rows final: public Cursor {
    public:
        Rows(std::unique_ptr<introspect::Cursor> c, uint32_t arity): c_(std::move(c)), arity_(arity) {}

        bool next(RowBatch& out) override
        {
            out.clear();
            while (!done_ && !out.full()) {
                if (!c_->next()) {
                    done_ = true;
                    break;
                }
                auto cells = out.append();
                for (uint32_t i = 0; i < arity_; i++) {
                    cells[i] = from_introspect(c_->column(i), out.arena());
                }
            }
            return !out.empty();
        }

    private:
        std::unique_ptr<introspect::Cursor> c_;
        uint32_t arity_;
        bool done_{};
    };

    introspect::RelationPtr r_;
    Schema schema_;
    std::vector<AccessPattern> patterns_;
};

}

lw::AnyVal from_introspect(const introspect::Value& v, lw::Arena& arena)
{
    if (auto i = v.if_integer()) {
        return checked(memoria::detail::dt_make_int(arena, *i));
    }
    if (auto d = v.if_real()) {
        return checked(memoria::detail::dt_make_f64(arena, *d));
    }
    if (auto t = v.as_text()) {
        return checked(memoria::detail::dt_make_str(arena, *t));
    }
    if (auto b = v.if_bytes()) {
        auto a = lw::ArrayU8::create(arena, b->size() + 1);
        if (!a) {
            panic("a datascope value: {}", a.error());
        }
        for (auto x: *b) {
            if (!(*a)->push_back(x, arena)) {
                panic("a datascope value: out of memory");
            }
        }
        return detail::ref_to(*a);
    }
    return lw::AnyVal{};
}

introspect::Value to_introspect(lw::AnyVal v, introspect::ValueType type)
{
    using VT = introspect::ValueType;
    if (v.is_null()) {
        return {};
    }
    switch (type) {
        case VT::integer:
            if (auto i = detail::i64_of(v)) {
                return *i;
            }
            break;
        case VT::real:
            if (auto d = lw::Object(v, nullptr).as_f64()) {
                return *d;
            }
            break;
        case VT::text:
            if (auto s = detail::str_of(v)) {
                return std::string(*s);
            }
            break;
        case VT::identifier:
            if (auto s = detail::str_of(v)) {
                return introspect::Value::identifier(*s);
            }
            break;
        case VT::bytes:
            if (lw::is_ref_of(v, lw::tc::ARRAY_U8)) {
                const auto* a = reinterpret_cast<const lw::ArrayU8*>(v.resolve());
                introspect::Bytes b;
                for (uint64_t i = 0; i < a->size(); i++) {
                    b.push_back(a->get(i));
                }
                return introspect::Value(std::move(b));
            }
            break;
        default:
            break;
    }
    panic("{} is not a datascope {}", value_text(v), introspect::to_string(type));
}

RelationPtr introspect_relation(introspect::RelationPtr r)
{
    return std::make_shared<IntrospectRelation>(std::move(r));
}

std::vector<RelationPtr> introspect_relations(const introspect::Catalog& catalog)
{
    std::vector<RelationPtr> r;
    for (const auto& rel: catalog.relations()) {
        r.push_back(introspect_relation(rel));
    }
    return r;
}

}
